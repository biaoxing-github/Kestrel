//! 分支选择器持有一次读取的快照；输入变化只重排索引，不再调用 Git。
use super::*;

#[cfg(test)]
mod tests;

/// 分组标题仅占绘制行，不参与键盘选择。
pub(crate) enum BranchLine {
    Heading(String),
    Branch(usize),
}

#[derive(Default)]
pub(crate) struct BranchPicker {
    /// 最新列表请求号，关闭和写操作使旧结果失效。
    pub generation: u64,
    pub loading: bool,
    pub items: Vec<Value>,
    /// 选择序号对应的（快照索引、绘制行号）。
    pub visible: Vec<(usize, usize)>,
    pub lines: Vec<BranchLine>,
    pub error: String,
    pub refresh_at: Option<Instant>,
    pub reveal: bool,
}

impl BranchPicker {
    /// 可见行号不能跨快照复用。
    pub fn row(&self, index: usize) -> Option<&Value> {
        self.visible.get(index).map(|&(i, _)| &self.items[i])
    }

    /// 远程行只能复用上游相同的本地分支，禁止覆盖或改绑同名分支。
    pub fn target<'a>(&'a self, row: &'a Value) -> Result<(&'a str, Option<&'a str>)> {
        let name = strv(&row["name"]);
        let (local, track) = if row["remote"] == true {
            let (_, short) = name.split_once('/').context("远程引用缺少分支名")?;
            match self
                .items
                .iter()
                .find(|b| b["remote"] == false && b["name"] == short)
            {
                Some(local) => {
                    ensure!(
                        local["upstream"] == row["fullName"],
                        "本地 {short} 未跟踪 {name}，请直接选择本地分支"
                    );
                    (local, None)
                }
                None => return Ok((short, Some(strv(&row["fullName"])))),
            }
        } else {
            (row, None)
        };
        ensure!(local["current"] != true, "已在当前分支");
        Ok((strv(&local["name"]), track))
    }
}

impl Workbench {
    /// 命令面板也能在没有打开项目时执行，提示由同一入口产生。
    fn git_available(&mut self) -> bool {
        let message = match strv(&self.git_status["state"]) {
            "ready" if self.git_op.is_some() => "Git 操作尚未结束",
            "ready" => return true,
            "error" => strv(&self.git_status["message"]),
            "notRepository" => "当前项目不是 Git 仓库",
            _ if self.root.is_none() => "请先打开文件夹",
            _ => "正在读取 Git 状态…",
        };
        self.message(message.to_owned());
        false
    }

    /// 首次打开和可见期间的失效共用请求，不在启动阶段读取。
    pub fn list_branches(&mut self) -> Option<u64> {
        if !self.git_available() {
            return None;
        }
        if self.overlay != Overlay::Branches {
            self.show_overlay(Overlay::Branches);
        }
        let id = self.id();
        self.branches.generation = id;
        self.branches.loading = true;
        self.branches.refresh_at = None;
        self.service().git.list_branches(self.epoch, id);
        Some(id)
    }

    /// 只在查询或快照变化时做一次名称过滤。
    pub fn filter_branches(&mut self) {
        let query = self.palette_query.to_lowercase();
        let picker = &mut self.branches;
        picker.visible.clear();
        picker.lines.clear();
        let mut previous = None;
        for (i, row) in picker.items.iter().enumerate() {
            let name = strv(&row["name"]);
            if !query.is_empty() && !name.to_lowercase().contains(&query) {
                continue;
            }
            let remote = (row["remote"] == true).then(|| name.split('/').next().expect("首段"));
            if previous != Some(remote) {
                picker.lines.push(BranchLine::Heading(match remote {
                    Some(name) => format!("远程分支 · {name}"),
                    None => "本地分支".into(),
                }));
                previous = Some(remote);
            }
            picker.visible.push((i, picker.lines.len()));
            picker
                .lines
                .push(BranchLine::Branch(picker.visible.len() - 1));
        }
        self.picker_index = 0;
        picker.reveal = true;
    }

    /// 抓取即使部分失败也要显示已更新的引用，并保留失败原因。
    pub(super) fn receive_branches(&mut self, mut value: Value) {
        let selected = self
            .branches
            .row(self.picker_index)
            .map(|r| r["fullName"].clone());
        self.branches.loading = false;
        if value["state"] == "error" {
            self.branches.error = strv(&value["message"]).to_owned();
        }
        self.branches.items = std::mem::take(value["branches"].as_array_mut().expect("分支列表"));
        self.filter_branches();
        if let Some(name) = selected
            && let Some(index) = self
                .branches
                .visible
                .iter()
                .position(|&(i, _)| self.branches.items[i]["fullName"] == name)
        {
            self.picker_index = index;
        }
    }

    /// 保留可搜索快照，但写后列表返回前不能提交旧选择。
    fn begin_branch_operation(&mut self, kind: &'static str) -> u64 {
        let op = self.id();
        self.git_op = Some(op);
        self.branch_operation = Some(kind);
        self.branches.error.clear();
        self.branches.generation = 0;
        self.branches.refresh_at = None;
        self.message(kind);
        op
    }

    pub fn fetch_branches(&mut self) -> Option<u64> {
        if !self.git_available() {
            return None;
        }
        // 从快捷键或命令面板直接进入时，等抓取结束再读一次引用。
        if self.overlay != Overlay::Branches {
            self.show_overlay(Overlay::Branches);
        }
        let op = self.begin_branch_operation("正在抓取远程分支…");
        self.service().git.fetch_branches(self.epoch, op);
        Some(op)
    }

    /// 只接受当前快照的完整引用；用户搜索词永远不作为参数。
    pub fn switch_branch(&mut self, generation: u64, full_name: &str) -> Option<u64> {
        if !self.git_available()
            || generation == 0
            || generation != self.branches.generation
            || self.branches.loading
        {
            return None;
        }
        let row = self
            .branches
            .items
            .iter()
            .find(|r| r["fullName"] == full_name)?;
        let (name, track) = match self.branches.target(row) {
            Ok((name, track)) => (name.to_owned(), track.map(str::to_owned)),
            Err(e) => {
                self.branches.error = e.to_string();
                return None;
            }
        };
        let root = Path::new(strv(&self.git_status["root"]));
        if let Some(tab) = self
            .tabs
            .iter()
            .find(|t| t.edited() && within(&t.path, root))
        {
            self.branches.error = format!("请先保存或放弃修改：{}", tab.path.display());
            return None;
        }
        let op = self.begin_branch_operation("正在切换分支…");
        self.service()
            .git
            .switch_branch(self.epoch, op, &name, track.as_deref());
        Some(op)
    }

    /// 状态和引用分别失效：当前 HEAD 指纹不能反映其他分支的新增和删除。
    pub(super) fn git_files_changed(&mut self, changes: &[Value], rescan: bool) {
        if self.git_status["state"] != "ready" {
            return;
        }
        let git = Path::new(strv(&self.git_status["gitDir"]));
        let common = Path::new(strv(&self.git_status["gitCommonDir"]));
        let mut files = rescan;
        let mut refs = rescan;
        for change in changes {
            for path in ["path", "oldPath"]
                .into_iter()
                .filter_map(|k| change[k].as_str())
                .filter(|p| !p.is_empty())
                .map(Path::new)
            {
                if within(path, git) || within(path, common) {
                    refs |= path.file_name().is_none_or(|n| n != "index");
                } else if change["ignored"] != true && !within(path, &self.prefs.directory) {
                    files = true;
                }
            }
        }
        if self.git_op.is_none() && !self.git_after_write {
            if refs && self.overlay == Overlay::Branches {
                self.branches.refresh_at = Some(Instant::now() + Duration::from_millis(200));
            }
            self.request_status(!files && !refs);
        } else if files && self.git_op.is_none() {
            self.refresh_git();
        }
    }

    /// 当前仓库的写后读取先入队，再释放互斥；失败也要复核磁盘实况。
    pub(super) fn finish_git_operation(&mut self, value: &Value) {
        let kind = strv(&value["op"]);
        if value["ok"] == true {
            if kind == "commit" {
                self.git_message.clear();
            }
            if kind == "switch" {
                if self.overlay == Overlay::Branches {
                    self.close_overlay();
                }
                self.git_selection = None;
                self.diff_gen = self.id();
                if let Some(view) = self.active().and_then(|t| t.editor.as_ref()) {
                    view.mark_git(&[]);
                }
            }
            self.message(match kind {
                "fetch" => "远程分支已更新",
                "switch" => "已切换分支",
                _ => "Git 操作完成",
            });
        } else {
            let error = strv(&value["message"]);
            if self.overlay == Overlay::Branches {
                self.branches.error = error.to_owned();
            }
            self.message(error);
        }
        self.git_after_write = true;
        self.refresh_git();
        self.git_op = None;
        self.branch_operation = None;
    }
}
