//! 定义、实现、引用与调用层级共享导航历史。缓存只保存定位信息。
use super::*;

pub(super) fn is_navigation(kind: &str) -> bool {
    matches!(
        kind,
        "definition" | "implementation" | "references" | "prepareCallHierarchy"
    )
}

#[derive(Clone)]
struct Place {
    path: PathBuf,
    line: usize,
    column: usize,
    first_line: usize,
}

#[derive(Clone)]
pub(crate) struct Travel {
    from: Option<Place>,
    /// 新跳转没有方向；回看、前进直到目标真正打开才移动栈顶。
    forward: Option<bool>,
}

#[derive(Default)]
pub(super) struct History {
    pub origin: usize,
    pub cache: VecDeque<CacheEntry>,
    back: VecDeque<Place>,
    forward: VecDeque<Place>,
}

/// 仅缓存单个确定的定义或实现，不持有文件正文、引用列表或服务响应。
pub(super) struct CacheEntry {
    doc: u64,
    point: usize,
    implementation: bool,
    path: PathBuf,
    jump: Jump,
}

impl History {
    pub fn lookup(
        &self,
        doc: u64,
        view: &Editor,
        at: usize,
        kind: &str,
    ) -> Option<(PathBuf, Jump)> {
        let point = view.word_before(at).start;
        self.cache
            .iter()
            .rev()
            .find(|e| {
                e.doc == doc && e.point == point && e.implementation == (kind == "implementation")
            })
            .map(|e| (e.path.clone(), e.jump.clone()))
    }
    pub fn finish(&mut self, travel: Travel, view: &mut Editor) {
        match travel.forward {
            None => self.forward.clear(),
            Some(forward) => {
                let stack = if forward {
                    &mut self.forward
                } else {
                    &mut self.back
                };
                let place = stack.pop_back().expect("导航来自历史栈顶");
                view.restore_first_line(place.first_line);
            }
        }
        if let Some(from) = travel.from {
            let stack = if travel.forward == Some(false) {
                &mut self.forward
            } else {
                &mut self.back
            };
            if stack.len() == 100 {
                stack.pop_front();
            }
            stack.push_back(from);
        }
    }
}

impl Workbench {
    /// 切走后即使马上又返回原标签，也不让之前的响应抢走光标。
    pub(super) fn cancel_navigation(&mut self) {
        if let Some(req) = self
            .requests
            .iter()
            .find_map(|(&id, r)| is_navigation(&r.kind).then_some(id))
        {
            self.requests.remove(&req);
            self.service().lsp.send(Lsp::Cancel(self.epoch, req));
        }
    }

    pub(super) fn show_targets(&mut self, kind: &str, at: usize, result: &Value) {
        let (prompt, empty) = match kind {
            "references" => ("选择引用", "未找到引用"),
            "prepareCallHierarchy" => ("调用层级", "未找到调用关系"),
            "implementation" => ("选择实现", "未找到实现"),
            "definition" => ("选择定义", "未找到定义"),
            _ => unreachable!("已识别的导航请求"),
        };
        self.target_prompt = prompt;
        self.history.origin = at;
        let mut targets = Vec::new();
        let mut seen = HashSet::new();
        for item in rows(result.get("items").unwrap_or(result)) {
            let range = item["selectionRange"]
                .get("start")
                .unwrap_or(&item["range"]["start"]);
            let line = num(&range["line"]);
            let column = num(&range["character"]);
            let path = Path::new(item["path"].as_str().expect("后台已转换本地路径"));
            let direction = item["incoming"].as_bool();
            if !seen.insert((path, line, column, direction)) {
                continue;
            }
            let relative = self
                .root
                .as_ref()
                .and_then(|r| path.strip_prefix(r).ok())
                .unwrap_or(path);
            let title = match direction {
                Some(up) => format!(
                    "{}  {}  ·  {}:{}:{}  {}",
                    if up { "↑ 上层" } else { "↓ 下层" },
                    strv(&item["name"]),
                    label(relative),
                    line + 1,
                    column + 1,
                    relative.parent().map(path_text).unwrap_or_default()
                ),
                None if kind == "references" => {
                    format!(
                        "{}:{}:{}  {}",
                        label(relative),
                        line + 1,
                        column + 1,
                        relative.parent().map(path_text).unwrap_or_default()
                    )
                }
                None => format!("{}:{}", path_text(relative), line + 1),
            };
            targets.push(Definition {
                title,
                path: path.to_owned(),
                jump: Jump {
                    line,
                    column,
                    length: 0,
                    utf8: false,
                    travel: None,
                },
            });
        }
        let external = result.get("external").map_or(0, num);
        if external > 0 {
            self.message(format!("{external} 个外部目标没有可打开的本地源码"));
        }
        match targets.len() {
            0 if external == 0 => self.message(empty),
            0 => (),
            1 => {
                let target = targets.pop().expect("唯一目标");
                if matches!(kind, "definition" | "implementation") {
                    let tab = self.active().expect("已核对活动标签");
                    let entry = CacheEntry {
                        doc: tab.id,
                        point: tab.editor.as_ref().unwrap().word_before(at).start,
                        implementation: kind == "implementation",
                        path: target.path.clone(),
                        jump: target.jump.clone(),
                    };
                    if self.history.cache.len() == 64 {
                        self.history.cache.pop_front();
                    }
                    self.history.cache.push_back(entry);
                }
                self.follow_symbol(target.path, target.jump);
            }
            _ => {
                self.definitions = targets;
                self.show_overlay(Overlay::Definitions);
            }
        }
    }
    /// 点击时返回鼠标所在的符号，不采用点击前可能离它很远的插入点。
    fn place(&self, point: Option<usize>) -> Option<Place> {
        let tab = self.active()?;
        let view = tab.editor.as_ref()?;
        let pos = view.position(point.unwrap_or_else(|| view.caret()));
        Some(Place {
            path: tab.path.clone(),
            line: num(&pos["line"]),
            column: num(&pos["character"]),
            first_line: view.first_line(),
        })
    }

    pub fn follow_symbol(&mut self, path: PathBuf, mut jump: Jump) {
        let from = self.place(Some(self.history.origin));
        if from
            .as_ref()
            .is_some_and(|p| p.path == path && p.line == jump.line && p.column == jump.column)
        {
            self.message("已在目标位置");
            return;
        }
        jump.travel = Some(Travel {
            from,
            forward: None,
        });
        self.open_file(path, Some(jump));
    }

    pub fn navigate_history(&mut self, forward: bool) {
        self.cancel_navigation();
        let stack = if forward {
            &self.history.forward
        } else {
            &self.history.back
        };
        let Some(place) = stack.back() else {
            self.message(if forward {
                "没有下一位置"
            } else {
                "没有上一位置"
            });
            return;
        };
        let jump = Jump {
            line: place.line,
            column: place.column,
            length: 0,
            utf8: false,
            travel: Some(Travel {
                from: self.place(None),
                forward: Some(forward),
            }),
        };
        self.open_file(place.path.clone(), Some(jump));
    }
}
