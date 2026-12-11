//! 文件、Git、搜索和诊断列表。
use super::scrollbar;
use super::{action_hit, action_region, chip, icon_button, muted};
use crate::{
    document::{label, path_text},
    icons,
    preferences::Palette,
    workbench::{Jump, Side, Workbench, num, rows, strv},
};
use cpui::{IconName as Icon, Key, Sizing, Style, Ui};
use std::path::{Path, PathBuf};

impl Workbench {
    pub(super) fn sidebar(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        ui.container(Style::column().fill().bg(pal.c("bg-chrome")))
            .children(|ui| {
                ui.container(Style::row().w_fill().px(10).pt(8).pb(6))
                    .children(|ui| {
                        ui.container(
                            Style::row()
                                .w_fill()
                                .p(2)
                                .gap(2)
                                .border(1, pal.c("border-default"))
                                .rounded(5)
                                .bg(pal.c("bg-canvas")),
                        )
                        .children(|ui| {
                            for (side, label, icon) in [
                                (Side::Files, "文件", "folder"),
                                (Side::Git, "Git", "git-branch"),
                                (Side::Search, "搜索", "search"),
                            ] {
                                let selected = side == self.side;
                                let button = ui.container(
                                    Style::stack()
                                        .w_fill()
                                        .h(24)
                                        .rounded(4)
                                        .when(selected, |s| s.bg(pal.c("ghost-active"))),
                                );
                                let clicked = button.children(|ui| {
                                    let hit = action_hit(ui, label, label);
                                    let fg = pal.c(if selected || hit.hovered() {
                                        "fg-primary"
                                    } else {
                                        "fg-secondary"
                                    });
                                    ui.container(
                                        Style::row().fill().items_center().justify_center().gap(5),
                                    )
                                    .children(|ui| {
                                        icons::draw(ui, icon, fg, 12);
                                        ui.text(label).font_medium().text_size(11.5).text_color(fg);
                                    });
                                    hit.clicked()
                                        || ui.key_pressed_on(&hit, Key::Enter)
                                        || ui.key_pressed_on(&hit, Key::Space)
                                });
                                if clicked {
                                    self.side = side;
                                    if side == Side::Search {
                                        self.search.focus = true;
                                    }
                                    if side == Side::Git {
                                        self.refresh_git();
                                    }
                                }
                            }
                        });
                    });
                match self.side {
                    Side::Files => self.files(ui, pal),
                    Side::Git => self.git_panel(ui, pal),
                    Side::Search => self.search_panel(ui, pal),
                }
            });
    }

    fn files(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let Some(root) = self.root.as_ref() else {
            ui.container(
                Style::column()
                    .w_fill()
                    .px(16)
                    .pt(36)
                    .gap(10)
                    .items_center(),
            )
            .children(|ui| {
                muted(ui, "尚未打开文件夹", pal);
                if ui.button("打开文件夹").small().primary().w(132).clicked() {
                    self.execute(ui, crate::commands::Cmd::Folder);
                }
            });
            return;
        };
        let active = self.active().map(|t| t.path.clone());
        let badges = &self.git_badges;
        let mut open = None;
        let mut toggle = None;
        let mut restore_scroll = false;
        ui.container(Style::row().w_fill().h(29).px(12).pt(1).items_center())
            .children(|ui| {
                ui.text(label(root).to_uppercase())
                    .text_size(11)
                    .font_semibold()
                    .text_color(pal.c("fg-muted"))
                    .truncate();
            });
        let inset = if self.tree_scroll_visible {
            scrollbar::WIDTH
        } else {
            0.0
        };
        ui.container(Style::stack().fill()).children(|ui| {
            let response = ui.key("tree", |ui| {
                ui.list(self.tree.rows.len())
                    .row_height(26)
                    .fill()
                    .scrollbar(cpui::Scrollbar::Never)
                    .show(|ui, index| {
                        let row = &self.tree.rows[index];
                        let expanded = row.directory && self.tree.expanded.contains(&row.path);
                        let marked = active.as_ref() == Some(&row.path);
                        let path = path_text(&row.path);
                        let badge = (!badges.is_empty())
                            .then(|| badges.get(&path.to_lowercase()))
                            .flatten();
                        let group = ui.container(Style::stack().h(26).w_fill());
                        let clicked = group.children(|ui| {
                            let hit = action_hit(ui, &row.title, &path);
                            let hovered = hit.hovered();
                            ui.container(
                                Style::row()
                                    .absolute()
                                    .left(6)
                                    .right(6.0 + inset)
                                    .top(1)
                                    .h(24)
                                    .rounded(4)
                                    .bg(pal.c(if marked {
                                        "bg-active-file"
                                    } else if hovered {
                                        "ghost-hover"
                                    } else {
                                        "bg-chrome"
                                    })),
                            )
                            .children(|_| {});
                            // Qt 以 14px 对齐目录箭头中心。竖线只在文件树里画，不进入编辑区。
                            for d in 0..row.depth {
                                ui.container(
                                    Style::row()
                                        .absolute()
                                        .left(19.0 + d as f32 * 14.0)
                                        .top(0)
                                        .w(1)
                                        .h_fill()
                                        .bg(pal.c("border-subtle")),
                                )
                                .children(|_| {});
                            }
                            ui.container(
                                Style::row()
                                    .fill()
                                    .items_center()
                                    .pl(14.0 + row.depth as f32 * 14.0)
                                    .pr(14.0 + inset)
                                    .gap(4),
                            )
                            .children(|ui| {
                                if row.directory {
                                    icons::draw(
                                        ui,
                                        if expanded {
                                            "chevron-down"
                                        } else {
                                            "chevron-right"
                                        },
                                        pal.c("fg-muted"),
                                        11,
                                    );
                                } else {
                                    ui.container(Style::row().w(11)).children(|_| {});
                                }
                                let (icon, tone) = if row.directory {
                                    (
                                        if expanded { "folder-open" } else { "folder" },
                                        "fg-secondary",
                                    )
                                } else {
                                    icons::file(&row.path)
                                };
                                icons::draw(ui, icon, pal.c(tone), 14);
                                ui.container(Style::row().w(2)).children(|_| {});
                                ui.text(&row.title)
                                    .text_size(12)
                                    .when(marked, |t| t.font_medium())
                                    .text_color(pal.c(badge.filter(|_| !row.directory).map_or(
                                        if marked || hovered {
                                            "fg-primary"
                                        } else {
                                            "fg-secondary"
                                        },
                                        |badge| badge.tone,
                                    )))
                                    .w_fill()
                                    .truncate();
                                if let Some(badge) = badge {
                                    if row.directory {
                                        ui.container(
                                            Style::row().w(6).h(6).rounded(3).bg(pal.c(badge.tone)),
                                        )
                                        .children(|_| {});
                                    } else {
                                        ui.text(badge.letter)
                                            .mono()
                                            .font_semibold()
                                            .text_size(11)
                                            .text_color(pal.c(badge.tone));
                                    }
                                }
                            });
                            hit.clicked()
                                || ui.key_pressed_on(&hit, Key::Enter)
                                || ui.key_pressed_on(&hit, Key::Space)
                        });
                        if clicked {
                            if row.directory {
                                toggle = Some(row.path.clone());
                            } else {
                                open = Some(row.path.clone());
                            }
                        }
                    })
            });
            if self.reveal_tree
                && let Some(index) = self
                    .tree
                    .rows
                    .iter()
                    .position(|r| active.as_ref() == Some(&r.path))
            {
                ui.scroll_to_row(&response, index);
                restore_scroll = true;
            }
            if restore_scroll {
                self.reveal_tree = false;
            }
            let metrics = ui.scroll_metrics(&response);
            let range = metrics
                .filter(|m| m.max_offset() > 0.0)
                .map(|m| scrollbar::Range {
                    offset: m.offset,
                    page: m.viewport,
                    max: m.max_offset(),
                });
            if self.tree_scroll_visible != range.is_some() {
                self.tree_scroll_visible = range.is_some();
                ui.request_repaint();
            }
            if let Some(offset) = self
                .tree_scroll
                .draw(ui, pal, false, response.rect().h, range)
            {
                ui.set_scroll_offset(&response, offset);
            }
        });
        if let Some(path) = toggle {
            self.toggle_path(path);
        }
        if let Some(path) = open {
            self.open_file(path, None);
        }
    }

    fn git_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut clicked = None;
        let mut stage = None;
        let mut commit = false;
        if self.git_status["state"] != "ready" {
            let text = match strv(&self.git_status["state"]) {
                "notRepository" => "当前项目不是 Git 仓库",
                "error" => strv(&self.git_status["message"]),
                _ if self.root.is_none() => "打开文件夹后显示 Git 状态",
                _ => "正在读取 Git 状态…",
            };
            ui.container(Style::column().p(13)).children(|ui| {
                ui.text(text).text_size(12).muted();
            });
            return;
        }
        ui.container(Style::column().fill().px(10).gap(6))
            .children(|ui| {
                ui.container(Style::row().w_fill().items_center().gap(5))
                    .children(|ui| {
                        ui.icon(Icon::GitBranch).size(14);
                        ui.text(strv(&self.git_status["branch"]))
                            .w_fill()
                            .truncate();
                        if icon_button(ui, Icon::Refresh, "刷新 Git 状态").clicked() {
                            self.refresh_git();
                        }
                    });
                ui.key("git-message", |ui| {
                    ui.text_input(&mut self.git_message)
                        .small()
                        .w_fill()
                        .placeholder("提交信息");
                });
                commit = ui
                    .button("提交")
                    .small()
                    .w_fill()
                    .primary()
                    .disabled(self.git_op.is_some())
                    .clicked();
                for staged in [true, false] {
                    let items: Vec<_> = rows(&self.git_status["files"])
                        .iter()
                        .filter(|v| {
                            if staged {
                                !matches!(strv(&v["x"]), "." | "?" | "")
                            } else {
                                !matches!(strv(&v["y"]), "." | "")
                            }
                        })
                        .collect();
                    ui.key(staged, |ui| {
                        ui.container(Style::row().w_fill().h(23).items_center().gap(5))
                            .children(|ui| {
                                muted(
                                    ui,
                                    if staged {
                                        "已暂存的更改"
                                    } else {
                                        "更改"
                                    },
                                    pal,
                                );
                                ui.text(items.len()).text_size(11).muted();
                            });
                        if items.is_empty() {
                            return;
                        }
                        ui.list(items.len())
                            .row_height(25)
                            .w(Sizing::FILL)
                            .h(items.len().min(7) as f32 * 25.0)
                            .show(|ui, i| {
                                let val = items[i];
                                let path = strv(&val["path"]);
                                let display = Path::new(path);
                                let code = if staged {
                                    strv(&val["x"])
                                } else {
                                    strv(&val["y"])
                                };
                                let selected = self
                                    .git_selection
                                    .as_ref()
                                    .is_some_and(|(p, s)| p == path && *s == staged);
                                ui.key(path, |ui| {
                                    ui.container(
                                        Style::row()
                                            .items_center()
                                            .w_fill()
                                            .gap(5)
                                            .pr(2)
                                            .rounded(3)
                                            .bg(pal.c(if selected {
                                                "bg-active-file"
                                            } else {
                                                "bg-chrome"
                                            })),
                                    )
                                    .children(|ui| {
                                        let (icon, tone) = icons::file(display);
                                        let hit = ui
                                            .button(label(display))
                                            .small()
                                            .ghost()
                                            .w_fill()
                                            .icon(&icons::bitmap(icon, pal.c(tone), 14))
                                            .tooltip(path)
                                            .response();
                                        if hit.clicked() {
                                            clicked = Some((path.to_owned(), staged));
                                        }
                                        ui.text(code)
                                            .text_color(pal.c(git_role(code)))
                                            .text_size(11);
                                        if ui
                                            .button(if staged { "−" } else { "+" })
                                            .small()
                                            .ghost()
                                            .w(23)
                                            .tooltip(if staged { "取消暂存" } else { "暂存" })
                                            .disabled(self.git_op.is_some())
                                            .clicked()
                                        {
                                            stage = Some((path.to_owned(), !staged));
                                        }
                                    })
                                });
                            });
                    });
                }
            });
        if let Some((path, staged)) = clicked {
            self.git_selection = Some((path.clone(), staged));
            let file = Path::new(strv(&self.git_status["root"])).join(path);
            if file.is_file() {
                self.open_file(file, None);
            }
        }
        if let Some((path, stage_)) = stage {
            self.git_stage(&path, stage_);
        }
        if commit {
            self.git_commit();
        }
    }

    fn search_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut submit = false;
        let mut jump = None;
        let mut collapse = None;
        ui.container(Style::column().fill().px(10).gap(5))
            .children(|ui| {
                ui.container(Style::row().w_fill().items_center().gap(5))
                    .children(|ui| {
                        let field = ui.key("workspace-search", |ui| {
                            ui.text_input(&mut self.search.query)
                                .small()
                                .w_fill()
                                .icon(Icon::Search)
                                .placeholder("搜索")
                                .aria_label("项目搜索内容")
                                .response()
                        });
                        if std::mem::take(&mut self.search.focus) {
                            ui.focus(&field);
                        }
                        submit = field.changed() || field.submitted();
                        if ui
                            .button("…")
                            .small()
                            .ghost()
                            .tooltip("包括/排除文件")
                            .w(23)
                            .clicked()
                        {
                            self.search.filters = !self.search.filters;
                        }
                    });
                ui.container(Style::row().w_fill().items_center().gap(2))
                    .children(|ui| {
                        for (button, flag) in [
                            ("Aa", &mut self.search.case),
                            ("Ab", &mut self.search.word),
                            (".*", &mut self.search.regex),
                        ] {
                            if chip(ui, button, *flag) {
                                *flag = !*flag;
                                submit = true;
                            }
                        }
                        ui.spacer();
                        if icon_button(ui, Icon::Refresh, "重新搜索").clicked() {
                            submit = true;
                        }
                    });
                if self.search.filters {
                    ui.key("include", |ui| {
                        submit |= ui
                            .text_input(&mut self.search.include)
                            .small()
                            .w_fill()
                            .placeholder("要包括的文件")
                            .changed();
                    });
                    ui.key("exclude", |ui| {
                        submit |= ui
                            .text_input(&mut self.search.exclude)
                            .small()
                            .w_fill()
                            .placeholder("要排除的文件")
                            .changed();
                    });
                }
                if !self.search.error.is_empty() {
                    ui.text(&self.search.error)
                        .text_color(pal.c("status-error"))
                        .text_size(11);
                } else if self.root.is_none() {
                    muted(ui, "先打开文件夹", pal);
                } else if self.search.busy {
                    muted(ui, "正在搜索…", pal);
                } else if let Some(stats) = &self.search.stats {
                    muted(
                        ui,
                        format!(
                            "{} 个结果 · {} 个文件{}",
                            stats.hits,
                            stats.files,
                            if stats.truncated {
                                "（达到上限）"
                            } else {
                                ""
                            }
                        ),
                        pal,
                    );
                }
                ui.key("search-results", |ui| {
                    ui.list(self.search.visible.len())
                        .row_height(27)
                        .fill()
                        .show(|ui, i| {
                            let (file, hit) = self.search.visible[i];
                            let info = &self.search.files[file];
                            if let Some(hit) = hit {
                                let val = &info.hits[hit];
                                let title =
                                    format!("{}:{} · {}", info.path, val.line, val.text.trim());
                                let clicked = ui
                                    .container(Style::stack().w_fill().h(26).rounded(4))
                                    .hover(|s| s.bg(pal.c("bg-hover")))
                                    .children(|ui| {
                                        ui.container(
                                            Style::row().fill().px(8).gap(6).items_center(),
                                        )
                                        .children(|ui| {
                                            ui.text(val.line)
                                                .text_size(11)
                                                .text_color(pal.c("fg-muted"));
                                            ui.text(&val.text)
                                                .mono()
                                                .text_size(12)
                                                .truncate()
                                                .w_fill();
                                        });
                                        action_region(ui, &title, "")
                                    });
                                if clicked {
                                    jump = Some(self.search.jump(file, hit));
                                }
                            } else {
                                let path = Path::new(&info.path);
                                let (_, r) = ui
                                    .container(
                                        Style::row()
                                            .w_fill()
                                            .h(26)
                                            .px(5)
                                            .gap(6)
                                            .items_center()
                                            .rounded(4),
                                    )
                                    .hover(|s| s.bg(pal.c("bg-hover")))
                                    .children_with_response(|ui| {
                                        ui.icon(if self.search.collapsed.contains(&info.path) {
                                            Icon::ChevronRight
                                        } else {
                                            Icon::ChevronDown
                                        })
                                        .size(11);
                                        let (icon, tone) = icons::file(path);
                                        icons::draw(ui, icon, pal.c(tone), 14);
                                        ui.text(label(path)).text_size(12).w_fill().truncate();
                                        ui.badge(info.hits.len());
                                    });
                                ui.tooltip(&r, &info.path);
                                if r.clicked() {
                                    collapse = Some(info.path.clone());
                                }
                            }
                        })
                });
            });
        if submit && self.root.is_some() {
            self.search();
        }
        if let Some(path) = collapse {
            if !self.search.collapsed.remove(&path) {
                self.search.collapsed.insert(path);
            }
            self.search.reindex();
        }
        if let Some((path, jump)) = jump
            && let Some(root) = self.root.as_ref()
        {
            self.open_file(root.join(path), Some(jump));
        }
    }

    pub(super) fn problems(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut open = None;
        let items: Vec<_> = self
            .diagnostics
            .iter()
            .flat_map(|(path, issues)| issues.iter().map(move |issue| (path, issue)))
            .collect();
        if items.is_empty() {
            ui.container(Style::row().px(16).py(12)).children(|ui| {
                muted(ui, "工作区没有诊断", pal);
            });
        } else {
            ui.list(items.len()).row_height(24).fill().show(|ui, i| {
                let (path, issue) = items[i];
                let file = Path::new(path);
                let line = num(&issue["range"]["start"]["line"]);
                let col = num(&issue["range"]["start"]["character"]);
                let (_, hit) = ui
                    .container(
                        Style::row()
                            .h(24)
                            .w_fill()
                            .px(10)
                            .gap(8)
                            .items_center()
                            .rounded(3),
                    )
                    .hover(|s| s.bg(pal.c("bg-hover")))
                    .children_with_response(|ui| {
                        ui.icon(Icon::Warning).size(13).text_color(pal.c(
                            if issue["severity"] == 1 {
                                "status-error"
                            } else {
                                "status-modified"
                            },
                        ));
                        ui.text(strv(&issue["message"]))
                            .text_size(12)
                            .w_fill()
                            .truncate();
                        muted(ui, format!("{}:{}:{}", label(file), line + 1, col + 1), pal);
                    });
                ui.tooltip(&hit, format!("{} · {}", path, strv(&issue["message"])));
                if hit.clicked() {
                    open = Some((
                        PathBuf::from(path),
                        Jump {
                            line,
                            column: col,
                            length: 0,
                            utf8: false,
                        },
                    ));
                }
            });
        }
        if let Some((path, jump)) = open {
            self.open_file(path, Some(jump));
        }
    }
}

pub(crate) fn git_role(code: &str) -> &'static str {
    match code {
        "A" | "?" => "status-added",
        "D" | "U" => "status-error",
        "M" | "R" | "C" | "T" => "status-modified",
        _ => "fg-secondary",
    }
}
