//! 文件树和会话数据。树只读已展开的目录；最近打开记录不覆盖 Qt 的实例状态。
use crate::document::label;
use anyhow::Result;
use kestrel_core::exclude::Excludes;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::{
    collections::{BTreeMap, BTreeSet, HashSet},
    fs,
    path::{Path, PathBuf},
};

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
pub(crate) struct Session {
    pub recent: Vec<PathBuf>,
    pub theme: String,
    /// 明暗切换分别恢复上一次使用的主题；旧会话没有这两个键时用默认主题。
    pub last_dark_theme: String,
    pub last_light_theme: String,
    pub sidebar: f32,
    pub drawer: f32,
    /// “不再提示”按语言或共享服务组跨窗口保存。
    pub lsp_dismissed: HashSet<String>,
    pub projects: BTreeMap<String, Project>,
}

#[derive(Clone, Default, Deserialize, Serialize)]
#[serde(default)]
pub(crate) struct Project {
    pub tabs: Vec<Tab>,
    pub active: Option<PathBuf>,
    pub expanded: Vec<PathBuf>,
    pub last_task: String,
}

#[derive(Clone, Deserialize, Serialize)]
pub(crate) struct Tab {
    pub path: PathBuf,
    pub caret: usize,
    #[serde(default)]
    pub first_line: usize,
}

/// 自动保存只同步当前项目和用户实际改变的共享项，不回写别的窗口的旧快照。
#[derive(Default)]
pub(crate) struct SessionChanges {
    pub recent: Vec<(PathBuf, bool)>,
    pub dark_theme: bool,
    pub light_theme: bool,
    pub sidebar: bool,
    pub drawer: bool,
    pub dismissed: BTreeSet<String>,
}

impl Session {
    pub fn open(directory: &Path) -> Result<Self> {
        let path = directory.join("state.json");
        match fs::read(&path) {
            Ok(bytes) => Ok(serde_json::from_slice(&bytes)?),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(Self::default()),
            Err(e) => Err(e.into()),
        }
    }

    pub fn visit(&mut self, root: &Path) {
        self.recent.retain(|p| p != root);
        self.recent.insert(0, root.to_owned());
        self.recent.truncate(20);
    }

    /// 和 Qt 状态写入一样，在锁内读取磁盘版本，再只改这次的键。
    pub fn commit(
        &mut self,
        directory: &Path,
        key: String,
        changes: &mut SessionChanges,
    ) -> Result<()> {
        let _lock = crate::instance::lock_profile(directory)?;
        let mut state = Self::open(directory)?;
        state
            .projects
            .insert(key.clone(), self.projects[&key].clone());
        for (path, visit) in &changes.recent {
            if *visit {
                state.visit(path);
            } else {
                state.recent.retain(|p| p != path);
            }
        }
        if changes.dark_theme || changes.light_theme {
            state.theme.clone_from(&self.theme);
        }
        if changes.dark_theme {
            state.last_dark_theme.clone_from(&self.last_dark_theme);
        }
        if changes.light_theme {
            state.last_light_theme.clone_from(&self.last_light_theme);
        }
        if changes.sidebar {
            state.sidebar = self.sidebar;
        }
        if changes.drawer {
            state.drawer = self.drawer;
        }
        state
            .lsp_dismissed
            .extend(changes.dismissed.iter().cloned());
        // 首次写入也在同目录完整落盘再替换，读者不接触半份 JSON。
        let temp = directory.join("state.json.tmp");
        fs::write(&temp, serde_json::to_vec_pretty(&state)?)?;
        fs::rename(temp, directory.join("state.json"))?;
        *self = state;
        *changes = SessionChanges::default();
        Ok(())
    }
}

pub(crate) struct TreeRow {
    pub path: PathBuf,
    pub title: String,
    pub directory: bool,
    pub depth: usize,
}

#[derive(Default)]
pub(crate) struct Tree {
    pub expanded: HashSet<PathBuf>,
    pub rows: Vec<TreeRow>,
}

impl Tree {
    pub fn rebuild(&mut self, root: &Path, patterns: &Value) -> Result<()> {
        let patterns = patterns
            .as_array()
            .expect("已校验排除数组")
            .iter()
            .map(|pattern| pattern.as_str().expect("已校验排除规则"));
        let ignores = Excludes::new(root, patterns)?;
        let mut rows = Vec::new();
        self.read(root, 0, &ignores, &mut rows)?;
        self.rows = rows;
        Ok(())
    }

    fn read(
        &self,
        directory: &Path,
        depth: usize,
        excludes: &Excludes,
        out: &mut Vec<TreeRow>,
    ) -> Result<()> {
        let mut entries = Vec::new();
        for item in fs::read_dir(directory)? {
            let item = item?;
            if item.file_name().eq_ignore_ascii_case(".git") {
                continue;
            }
            let path = item.path();
            let dir = item.file_type()?.is_dir();
            if !excludes.is_excluded(&path, dir) {
                entries.push((!dir, label(&path), path));
            }
        }
        entries.sort_by_cached_key(|(file, name, _)| (*file, name.to_lowercase()));
        for (file, title, path) in entries {
            let expanded = !file && self.expanded.contains(&path);
            out.push(TreeRow {
                path: path.clone(),
                title,
                directory: !file,
                depth,
            });
            if expanded {
                match self.read(&path, depth + 1, excludes, out) {
                    Err(e)
                        if e.downcast_ref::<std::io::Error>()
                            .is_some_and(|e| e.kind() == std::io::ErrorKind::NotFound) => {}
                    result => result?,
                }
            }
        }
        Ok(())
    }

    /// 返回是否需要重读新展开的目录。
    pub fn reveal(&mut self, root: &Path, path: &Path) -> bool {
        let mut expanded = false;
        for dir in path
            .ancestors()
            .skip(1)
            .take_while(|p| *p != root && p.starts_with(root))
        {
            expanded |= self.expanded.insert(dir.to_owned());
        }
        expanded
    }
}
