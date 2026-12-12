//! 命令面板、设置、主题、任务及语言服务浮层。
use super::{
    action_hit, action_region, icon_button, key_chip, language_label, muted, rule, scrollbar,
    theme_dot,
};
use crate::{
    commands::{self, Cmd},
    document::{label, path_text},
    icons,
    preferences::Palette,
    workbench::{BranchLine, Overlay, Prompt, Switch, Workbench, rows, strv, toast_languages},
};
use cpui::{Color, FileDialog, Font, IconName as Icon, Key, Rect, Response, Sizing, Style, Ui};
use kestrel_core::fuzzy::result::{Kind, Row};
use serde_json::{Value, json};
use std::path::PathBuf;

const SETTINGS: &[(&str, &[Setting])] = &[
    (
        "外观",
        &[
            Setting(
                "ui.theme",
                "主题",
                "即时生效 · 保存在会话状态中",
                Control::Theme,
            ),
            Setting(
                "ui.scale",
                "界面缩放",
                "默认：110% · 重启后生效",
                Control::Scale,
            ),
        ],
    ),
    (
        "编辑器",
        &[
            Setting("editor.fontFamily", "字体", "默认：NSimSun", Control::Font),
            Setting(
                "editor.fontSize",
                "字号",
                "默认：14 px",
                Control::Number(" px"),
            ),
            Setting("editor.tabSize", "Tab 宽度", "默认：4", Control::Number("")),
            Setting(
                "editor.insertSpaces",
                "用空格缩进",
                "默认：开启",
                Control::Toggle,
            ),
            Setting("editor.wordWrap", "自动换行", "默认：关闭", Control::Toggle),
            Setting(
                "editor.formatOnSave",
                "保存时格式化",
                "默认：关闭",
                Control::Toggle,
            ),
        ],
    ),
    (
        "终端",
        &[Setting(
            "terminal.shell",
            "Shell",
            "默认：pwsh.exe · 新建终端生效",
            Control::Shell,
        )],
    ),
    (
        "文件",
        &[Setting(
            "files.largeFileMB",
            "大文件阈值",
            "默认：50 MB",
            Control::Number(" MB"),
        )],
    ),
];

struct Setting(&'static str, &'static str, &'static str, Control);
enum Control {
    Theme,
    Scale,
    Font,
    Number(&'static str),
    Toggle,
    Shell,
}

impl Workbench {
    pub(super) fn draw_overlays(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        if self.prompt.is_some() {
            self.confirmation(ui, pal);
            return;
        }
        let mode = self.overlay;
        if mode == Overlay::None {
            return;
        }
        let (width, height) = ui.window_size();
        let (_, shade) = ui.key("modal-shade", |ui| {
            // Qt 弹层只投射局部阴影，页面其余部分不加蒙版。
            ui.container(Style::row().absolute().inset(0))
                .children_with_response(|_| {})
        });
        if shade.clicked() || ui.take_key(Key::Escape) {
            self.close_overlay();
            return;
        }
        if mode == Overlay::Settings {
            let w = (width - 48.0).clamp(320.0, 680.0);
            let h = (height - 72.0).clamp(240.0, 620.0);
            self.settings_panel(
                ui,
                pal,
                w,
                h,
                ((width - w) * 0.5).max(8.0),
                ((height - h) * 0.5).clamp(44.0, (height - h - 16.0).max(44.0)),
            );
        } else if mode == Overlay::Branches {
            // 搜索缩短列表时下沿仍贴住状态栏，避免浮层跳到窗口中央。
            ui.key("branch-picker", |ui| {
                ui.container(
                    panel_surface(pal, (width - 16.0).min(460.0), 8.0)
                        .bottom(28)
                        .gap(0)
                        .p(1)
                        .border(1, pal.c("border-strong")),
                )
                .children(|ui| self.branch_panel(ui, pal));
            });
        } else {
            let (w, top, left) = match mode {
                Overlay::Theme => {
                    let anchor = self.theme_anchor;
                    (
                        306.0,
                        anchor.y + anchor.h + 4.0,
                        (anchor.x + anchor.w - 306.0).max(8.0),
                    )
                }
                _ => {
                    let w = (width - 32.0).min(560.0);
                    (w, 36.0, (width + 4.0 - w) * 0.5)
                }
            };
            let sty = panel_style(pal, w, left, top);
            ui.key(("overlay", mode as u8), |ui| {
                let sty = if mode == Overlay::Commands {
                    sty.rounded(10)
                        .border(1, pal.c("border-strong"))
                        .p(1)
                        .gap(0)
                } else if mode == Overlay::Theme {
                    sty.border(1, pal.c("border-strong")).p(1).gap(0)
                } else {
                    sty.p(6)
                };
                ui.container(sty).children(|ui| match mode {
                    Overlay::Commands => self.command_panel(ui, pal),
                    Overlay::Theme => self.theme_panel(ui, pal, (height - top - 47.0).min(430.0)),
                    Overlay::Recent => self.recent_panel(ui, pal),
                    Overlay::Tasks => self.tasks_panel(ui, pal),
                    Overlay::Servers => self.servers_panel(ui, pal),
                    Overlay::Completion => self.completion_panel(ui, pal),
                    Overlay::Definitions => self.definitions_panel(ui, pal),
                    _ => {}
                })
            });
        }
    }

    fn confirmation(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let Some(prompt) = self.prompt.as_ref() else {
            return;
        };
        let (width, height) = ui.window_size();
        ui.container(
            Style::row()
                .absolute()
                .inset(0)
                .bg(Color::hex(0).alpha(0.38)),
        )
        .children_with_response(|_| {});
        let mut choice = 0;
        let mut details = Vec::new();
        let (title, description, cancel, ok) = match prompt {
            Prompt::Unsaved(Switch::Workspace(_) | Switch::Exit) => {
                details = self
                    .modified_paths()
                    .into_iter()
                    .map(|path| path.display().to_string())
                    .collect();
                (
                    "未保存的修改",
                    "保存以下文件的修改？".into(),
                    "取消",
                    "全部保存",
                )
            }
            Prompt::Unsaved(_) => (
                "保存修改？",
                "仍有未保存的修改。请选择保存、丢弃或返回。".to_owned(),
                "取消",
                "保存",
            ),
            Prompt::PendingOpen(intent) => {
                details = self
                    .pending_opens()
                    .into_iter()
                    .map(|file| {
                        file.map_or_else(
                            || "（仅唤起窗口）".into(),
                            |path| path.display().to_string(),
                        )
                    })
                    .collect();
                let (action, ok) = if matches!(intent, Switch::Exit) {
                    ("退出", "仍然退出")
                } else {
                    ("切换项目", "仍然切换")
                };
                (
                    "还有外部打开请求尚未处理",
                    format!("还有 {} 条请求。是否仍然{action}？", details.len()),
                    "继续打开",
                    ok,
                )
            }
            Prompt::Large { path, bytes, .. } => (
                "以只读方式打开大文件？",
                format!(
                    "{} · {:.1} MB。大文件不进行语法着色或语言服务分析。",
                    label(path),
                    *bytes as f64 / 1048576.0
                ),
                "取消",
                "只读打开",
            ),
            Prompt::Terminal(_) => (
                "关闭终端？",
                "关闭后会结束这个终端正在运行的进程。".to_owned(),
                "取消",
                "关闭终端",
            ),
        };
        let list_height = (details.len().min(4) * 46) as f32;
        let w = if details.is_empty() {
            440.0
        } else {
            width.min(604.0) - 24.0
        };
        ui.container(
            panel_style(
                pal,
                w,
                (width - w) * 0.5,
                (height - 151.0 - list_height) * 0.5,
            )
            .p(18)
            .gap(12),
        )
        .children(|ui| {
            ui.text(title).font_semibold().text_size(16);
            ui.text(description).text_size(13).w_fill();
            if !details.is_empty() {
                ui.scroll()
                    .style(
                        Style::column()
                            .w_fill()
                            .h(list_height)
                            .gap(8)
                            .overflow_hidden(),
                    )
                    .children(|ui| {
                        for path in details {
                            ui.text(path)
                                .text_size(12)
                                .line_height(18)
                                .text_color(pal.c("fg-secondary"))
                                .w_fill()
                                .selectable();
                        }
                    });
            }
            ui.container(Style::row().w_fill().justify_end().gap(8))
                .children(|ui| {
                    let back = ui.button(cancel).small();
                    let back = if matches!(prompt, Prompt::PendingOpen(_)) {
                        back.primary()
                    } else {
                        back.outline()
                    };
                    if back.clicked() {
                        choice = 1;
                    }
                    if matches!(prompt, Prompt::Unsaved(_))
                        && ui.button("不保存").small().ghost().clicked()
                    {
                        choice = 2;
                    }
                    let action = ui.button(ok).small();
                    let action = if matches!(prompt, Prompt::PendingOpen(_)) {
                        action.outline()
                    } else {
                        action.primary()
                    };
                    if action.clicked() {
                        choice = 3;
                    }
                });
        });
        if ui.take_key(Key::Escape) {
            choice = 1;
        }
        if choice == 0 {
            return;
        }
        let prompt = self.prompt.take().expect("仅在已有确认卡片时执行操作");
        ui.request_repaint();
        if choice == 1 {
            self.focus_editor = true;
            return;
        }
        match prompt {
            Prompt::Unsaved(intent) => {
                let result = self.apply_switch(&intent, choice == 3);
                if self.result(result).is_some() {
                    self.finish_switch(intent);
                } else {
                    self.prompt = Some(Prompt::Unsaved(intent));
                }
            }
            Prompt::PendingOpen(intent) => self.complete_switch(intent),
            Prompt::Large { path, action, .. } => self.confirm_large_file(path, action),
            Prompt::Terminal(id) => {
                if self.service().terminals.close_interactive(id) {
                    self.terminals.remove(id);
                } else {
                    self.message("终端已退出，或无法关闭");
                }
            }
        }
    }

    fn overlay_header(&mut self, ui: &mut Ui<'_>, pal: &Palette, name: &str) {
        ui.container(Style::row().w_fill().h(30).px(6).gap(8).items_center())
            .children(|ui| {
                ui.text(name).text_size(13).font_semibold().w_fill();
                if icon_button(ui, Icon::Close, "关闭").clicked() {
                    self.close_overlay();
                }
            });
        rule(ui, pal.c("border-subtle"), false);
    }

    fn picker_input(&mut self, ui: &mut Ui<'_>, placeholder: &str) -> cpui::Response {
        let response = ui.key("picker-input", |ui| {
            ui.text_input(&mut self.palette_query)
                .w_fill()
                .icon(Icon::Search)
                .placeholder(placeholder)
                .aria_label(placeholder)
                .response()
        });
        if std::mem::take(&mut self.overlay_focus) {
            ui.focus(&response);
        }
        response
    }

    /// 每次仅绘制可见行。点击和回车都提交当前快照的完整引用。
    fn branch_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let busy = self.git_op.is_some();
        ui.container(
            Style::row()
                .w_fill()
                .h(36)
                .items_center()
                .gap(7)
                .pl(12)
                .pr(4),
        )
        .children(|ui| {
            icons::draw(ui, "git-branch", pal.c("icon-secondary"), 15);
            ui.text("Git 分支").font_semibold().text_size(14);
            if self.git_status["detached"] == true {
                ui.text("HEAD 已分离").text_size(12).muted();
            } else if self.git_status["unborn"] == true {
                ui.text("尚无提交").text_size(12).muted();
            }
            ui.spacer();
            let key = commands::entry(Cmd::GitFetch).binding(&self.prefs.values);
            if ui
                .button("Fetch")
                .icon(Icon::Refresh)
                .aria_label("抓取远程分支")
                .tooltip(format!("抓取远程分支  {key}"))
                .small()
                .ghost()
                .disabled(busy)
                .clicked()
            {
                self.fetch_branches();
            }
            if icon_button(ui, Icon::Close, "关闭").clicked() {
                self.close_overlay();
            }
        });
        if self.overlay != Overlay::Branches {
            return;
        }
        let delta = isize::from(ui.take_key(Key::Down)) - isize::from(ui.take_key(Key::Up));
        rule(ui, pal.c("border-subtle"), false);
        let field = ui
            .container(Style::row().w_fill().h(36).px(12).gap(8).items_center())
            .children(|ui| {
                icons::draw(ui, "search", pal.c("icon-secondary"), 14);
                let field = ui
                    .text_input(&mut self.palette_query)
                    .w_fill()
                    .unframed()
                    .placeholder("搜索分支名称")
                    .aria_label("搜索分支名称")
                    .response();
                key_chip(ui, pal, "Esc");
                field
            });
        if std::mem::take(&mut self.overlay_focus) {
            ui.focus(&field);
        }
        rule(ui, pal.c("border-subtle"), false);
        if field.changed() {
            self.filter_branches();
        }
        let total = self.branches.visible.len();
        if delta != 0 && total > 0 {
            self.picker_index = self
                .picker_index
                .saturating_add_signed(delta)
                .min(total - 1);
            self.branches.reveal = true;
        }
        let mut chosen = field.submitted().then_some(self.picker_index);
        if total == 0 {
            let message = if self.branches.loading || self.branches.generation == 0 {
                "正在读取分支…"
            } else if self.branches.items.is_empty() {
                "暂无分支"
            } else {
                "没有匹配的分支"
            };
            if self.branches.error.is_empty() && !busy {
                ui.container(Style::row().w_fill().h(44).px(12).items_center())
                    .children(|ui| {
                        ui.text(message).muted().text_size(13);
                    });
            }
        } else {
            let lines = self.branches.lines.len();
            let height = (lines as f32 * 32.0)
                .min(352.0)
                .min((ui.window_size().1 - 205.0).max(32.0));
            let list = ui
                .list(lines)
                .style(Style::column().w_fill().h(height))
                .row_height(32.0)
                .show(|ui, line| {
                    let i = match &self.branches.lines[line] {
                        BranchLine::Heading(title) => {
                            ui.container(Style::row().w_fill().h(32).px(12).items_center())
                                .children(|ui| {
                                    ui.text(title)
                                        .font_semibold()
                                        .text_size(12)
                                        .text_color(pal.c("fg-secondary"))
                                        .w_fill()
                                        .truncate();
                                });
                            return;
                        }
                        BranchLine::Branch(i) => *i,
                    };
                    let row = self.branches.row(i).expect("可见分支");
                    let group = if row["current"] == true {
                        "当前"
                    } else if row["remote"] == true {
                        "远程"
                    } else {
                        "本地"
                    };
                    let name = strv(&row["name"]);
                    let oid = strv(&row["shortOid"]);
                    let subject = strv(&row["subject"]);
                    ui.key(strv(&row["fullName"]), |ui| {
                        ui.container(Style::stack().w_fill().h(32)).children(|ui| {
                            let hit = action_hit(
                                ui,
                                &format!("{group} · {name}"),
                                &format!("{name} · {oid} {subject}"),
                            );
                            if hit.clicked() || ui.key_pressed_on(&hit, Key::Enter) {
                                chosen = Some(i);
                            }
                            let selected = self.picker_index == i;
                            ui.container(
                                Style::row()
                                    .absolute()
                                    .inset(1)
                                    .px(8)
                                    .gap(8)
                                    .rounded(5)
                                    .items_center()
                                    .when(selected || hit.hovered(), |s| {
                                        s.bg(pal.c(if selected {
                                            "bg-active-file"
                                        } else {
                                            "ghost-hover"
                                        }))
                                    }),
                            )
                            .children(|ui| {
                                let current = row["current"] == true;
                                if current {
                                    icons::draw(ui, "check", pal.c("status-added"), 14);
                                } else {
                                    icons::draw(ui, "git-branch", pal.c("icon-secondary"), 14);
                                }
                                ui.text(name).text_size(13).w_fill().truncate();
                                if current {
                                    ui.text("当前分支")
                                        .text_size(11)
                                        .text_color(pal.c("status-added"));
                                }
                                ui.text(subject).text_size(12).w_fill().truncate().muted();
                                ui.text(oid).mono().text_size(11).muted();
                            });
                        });
                    });
                });
            if std::mem::take(&mut self.branches.reveal) {
                ui.scroll_to_row(
                    &list,
                    if self.picker_index == 0 {
                        0
                    } else {
                        self.branches.visible[self.picker_index].1
                    },
                );
            }
        }
        if !busy
            && let Some(i) = chosen
            && let Some(row) = self.branches.row(i)
            && row["current"] != true
        {
            let name = strv(&row["fullName"]).to_owned();
            self.picker_index = i;
            self.switch_branch(self.branches.generation, &name);
        }
        if !self.branches.error.is_empty() {
            rule(ui, pal.c("border-subtle"), false);
            ui.scroll()
                .style(Style::column().w_fill().h(76).px(12).py(6))
                .children(|ui| {
                    ui.text(&self.branches.error)
                        .w_fill()
                        .text_size(12)
                        .text_color(pal.c("status-error"))
                        .selectable();
                });
        } else {
            let hint = if let Some(progress) = self.branch_operation {
                progress.to_owned()
            } else if let Some(row) = self.branches.row(self.picker_index) {
                match self.branches.target(row) {
                    Ok((name, Some(_))) => {
                        format!("创建并切换到 {name}，跟踪 {}", strv(&row["name"]))
                    }
                    Ok((name, None)) => format!("切换到 {name}"),
                    Err(_) if row["current"] == true => "↑ ↓ 选择分支    Enter 切换".into(),
                    Err(e) => e.to_string(),
                }
            } else {
                return;
            };
            rule(ui, pal.c("border-subtle"), false);
            ui.container(Style::row().w_fill().h(30).px(12).items_center())
                .children(|ui| {
                    ui.text(hint).text_size(12).muted().w_fill().truncate();
                });
        }
    }

    /// Qt 的 32px 虚拟列表：滚到哪里取哪里的页，不增加翻页控件。
    fn command_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        const ROW: f32 = 32.0;
        let total = self.palette_total();
        let height =
            ((total.min(12) as f32 * ROW + 2.0).clamp(36.0, 310.0)).min(ui.window_size().1 - 120.0);
        let stride = (height / ROW).floor().max(1.0) as isize;
        let delta = [
            (Key::Down, 1),
            (Key::Up, -1),
            (Key::PageDown, stride),
            (Key::PageUp, -stride),
        ]
        .into_iter()
        .filter_map(|(key, by)| ui.take_key(key).then_some(by))
        .sum::<isize>();
        let field = ui
            .container(Style::row().w_fill().h(37).px(12).gap(8).items_center())
            .children(|ui| {
                icons::draw(ui, "search", pal.c("icon-secondary"), 14);
                let field = ui.key("picker-input", |ui| {
                    ui.text_input(&mut self.palette_query)
                        .w_fill()
                        .unframed()
                        .placeholder("输入文件名、命令或主题名…")
                        .aria_label("输入文件名或命令")
                        .response()
                });
                key_chip(ui, pal, "Esc");
                field
            });
        if std::mem::take(&mut self.overlay_focus) {
            ui.focus(&field);
        }
        rule(ui, pal.c("border-subtle"), false);
        if field.changed() {
            self.query_palette();
        } else {
            if delta != 0 {
                self.move_palette(delta);
            }
            self.palette_activate |= field.submitted();
        }
        let mut chosen = None;
        let total = self.palette_total();
        let overflow = total as f32 * ROW > height;
        if total == 0 {
            ui.container(Style::row().h(44)).children(|_| {});
        } else {
            let mut first = total;
            let mut last = 0;
            let reveal = std::mem::take(&mut self.palette_reveal);
            ui.container(Style::column().w_fill().p(4)).children(|ui| {
                ui.container(Style::stack().w_fill().h(height))
                    .children(|ui| {
                        let list = ui.key(("command-results", self.picker_gen), |ui| {
                            ui.list(total)
                                .style(Style::column().fill().pr(if overflow {
                                    scrollbar::WIDTH
                                } else {
                                    0.0
                                }))
                                .row_height(ROW)
                                .scrollbar(cpui::Scrollbar::Never)
                                .show(|ui, i| {
                                    first = first.min(i);
                                    last = last.max(i + 1);
                                    let selected = self.picker_index == i;
                                    if let Some(row) = self.palette_row(i) {
                                        let entry = &row.entry;
                                        let spec = commands::ALL.iter().find(|c| c.id == entry.id);
                                        let (group, decoration) = match entry.kind {
                                            Kind::File => {
                                                let path = std::path::Path::new(
                                                    entry.path.as_deref().expect("文件结果有路径"),
                                                );
                                                ("文件", Some(icons::file(path)))
                                            }
                                            Kind::Theme => ("主题", None),
                                            Kind::Command => (spec.map_or("", |c| c.group), None),
                                        };
                                        ui.key(&entry.id, |ui| {
                                            ui.container(Style::stack().w_fill().h(ROW)).children(
                                                |ui| {
                                                    let hit = action_hit(ui, &entry.title, group);
                                                    ui.container(
                                                        Style::row()
                                                            .absolute()
                                                            .top(1)
                                                            .bottom(1)
                                                            .left(0)
                                                            .right(0)
                                                            .rounded(6)
                                                            .px(9)
                                                            .gap(6)
                                                            .items_center()
                                                            .when(selected || hit.hovered(), |s| {
                                                                s.bg(pal.c(if selected {
                                                                    "bg-active-file"
                                                                } else {
                                                                    "ghost-hover"
                                                                }))
                                                            }),
                                                    )
                                                    .children(|ui| {
                                                        ui.text(group)
                                                            .w(42)
                                                            .text_size(11)
                                                            .truncate()
                                                            .text_color(pal.c(if selected {
                                                                "fg-secondary"
                                                            } else {
                                                                "fg-muted"
                                                            }));
                                                        if let Some((icon, tone)) = decoration {
                                                            icons::draw(ui, icon, pal.c(tone), 14);
                                                        } else if entry.kind == Kind::Theme
                                                            && let Some(theme) = self
                                                                .prefs
                                                                .palettes
                                                                .iter()
                                                                .find(|p| {
                                                                    entry.id.strip_prefix("theme:")
                                                                        == Some(p.id.as_str())
                                                                })
                                                        {
                                                            theme_dot(ui, theme);
                                                        }
                                                        command_title(ui, pal, row, selected);
                                                        if let Some(shortcut) = spec
                                                            .map(|c| c.binding(&self.prefs.values))
                                                            .filter(|s| !s.is_empty())
                                                        {
                                                            key_chip(ui, pal, shortcut);
                                                        }
                                                    });
                                                    if hit.clicked()
                                                        || ui.key_pressed_on(&hit, Key::Enter)
                                                        || ui.key_pressed_on(&hit, Key::Space)
                                                    {
                                                        chosen = Some(entry.clone());
                                                    }
                                                },
                                            );
                                        });
                                    } else {
                                        // 核心返回的是有限页；等待时使用 Qt 的弱色加载条。
                                        ui.container(
                                            Style::row()
                                                .w_fill()
                                                .h(ROW)
                                                .px(9)
                                                .gap(18)
                                                .items_center(),
                                        )
                                        .children(|ui| {
                                            for width in [30, 160] {
                                                ui.container(
                                                    Style::row()
                                                        .w(width)
                                                        .h(10)
                                                        .rounded(3)
                                                        .bg(pal.c("bg-subtle")),
                                                )
                                                .children(|_| {});
                                            }
                                        });
                                    }
                                })
                        });
                        if reveal {
                            ui.scroll_to_row(&list, self.picker_index);
                        }
                        let mut bar = ui.local_mut(
                            "command-scroll",
                            scrollbar::Scrollbar::default,
                            std::mem::take,
                        );
                        let range = ui
                            .scroll_metrics(&list)
                            .filter(|m| m.max_offset() > 0.0)
                            .map(|m| scrollbar::Range {
                                offset: m.offset,
                                page: m.viewport,
                                max: m.max_offset(),
                            });
                        if let Some(offset) = bar.draw(ui, pal, false, height, range) {
                            ui.set_scroll_offset(&list, offset);
                        }
                        ui.local_mut("command-scroll", scrollbar::Scrollbar::default, |slot| {
                            *slot = bar
                        });
                    });
            });
            self.request_palette_pages(first.min(last)..last);
        }
        rule(ui, pal.c("border-subtle"), false);
        ui.container(
            Style::row()
                .w_fill()
                .items_center()
                .px(12)
                .h(28)
                .gap(5)
                .rounded_b(9)
                .bg(pal.c("bg-chrome")),
        )
        .children(|ui| {
            ui.text("↑↓ 选择 · Enter 执行 · Esc 关闭")
                .text_size(11)
                .text_color(pal.c("fg-muted"))
                .truncate();
            ui.spacer();
            ui.text("Kestrel Command")
                .mono()
                .text_size(11)
                .text_color(pal.c("fg-muted"));
        });
        let chosen = chosen.or_else(|| {
            if self.palette_activate {
                self.palette_selection().map(|row| row.entry.clone())
            } else {
                None
            }
        });
        if let Some(item) = chosen {
            self.close_overlay();
            match item.kind {
                Kind::File => {
                    let path = PathBuf::from(item.path.expect("文件结果有路径"));
                    let path = self
                        .root
                        .as_ref()
                        .map_or_else(|| path.clone(), |base| base.join(&path));
                    self.open_file(path, None);
                }
                Kind::Command => {
                    if let Some(cmd) = commands::ALL.iter().find(|c| c.id == item.id) {
                        self.execute(ui, cmd.cmd);
                    }
                }
                Kind::Theme => {
                    if let Some(index) =
                        self.prefs.palettes.iter().position(|theme| {
                            item.id.strip_prefix("theme:") == Some(theme.id.as_str())
                        })
                    {
                        self.choose_theme(index);
                    }
                }
            }
        }
    }

    /// 主题卡片复用 Qt 的分组、语法色样和固定底栏；滚动只作用于主题选项。
    fn theme_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette, max_height: f32) {
        const GROUPS: &[(&str, &str)] = &[
            ("已导入 · VS CODE JSON", "用户导入主题"),
            ("亮色主题 · LIGHT", "VS Code 兼容 · 亮色"),
            ("深色主题 · DARK", "VS Code 兼容 · 深色"),
        ];
        let mut counts = [0; 3];
        for theme in &self.prefs.palettes {
            counts[usize::from(theme.group())] += 1;
        }
        let groups = counts.iter().filter(|&&n| n > 0).count() as f32;
        let content_height = 41.0 * self.prefs.palettes.len() as f32 + 31.0 * groups - 1.0;
        let height = content_height.min(max_height);
        let overflow = content_height > height;
        let mut select = None;
        ui.container(Style::stack().w_fill().h(height))
            .children(|ui| {
                let (_, body) = ui
                    .scroll()
                    .style(Style::column().fill().pr(if overflow { 7 } else { 0 }))
                    .scrollbar(cpui::Scrollbar::Never)
                    .children_with_response(|ui| {
                        let mut section = false;
                        for (group, &(heading, desc)) in GROUPS.iter().enumerate() {
                            let count = counts[group];
                            if count == 0 {
                                continue;
                            }
                            if section {
                                rule(ui, pal.c("border-subtle"), false);
                            }
                            section = true;
                            ui.container(Style::column().w_fill().px(6).py(5).gap(1))
                                .children(|ui| {
                                    ui.container(Style::row().w_fill().h(21).px(8).items_center())
                                        .children(|ui| {
                                            ui.text(heading)
                                                .text_size(10.5)
                                                .font_semibold()
                                                .text_color(pal.c("fg-muted"))
                                                .w_fill();
                                            ui.text(count)
                                                .mono()
                                                .text_size(10.5)
                                                .text_color(pal.c("fg-muted"));
                                        });
                                    for (i, theme) in self.prefs.palettes.iter().enumerate() {
                                        if usize::from(theme.group()) == group {
                                            ui.key(&theme.id, |ui| {
                                                if theme_option(
                                                    ui,
                                                    pal,
                                                    theme,
                                                    desc,
                                                    i == self.prefs.theme,
                                                ) {
                                                    select = Some(i);
                                                }
                                            });
                                        }
                                    }
                                });
                        }
                    });
                let mut bar = ui.local_mut(
                    "theme-scroll",
                    scrollbar::Scrollbar::default,
                    std::mem::take,
                );
                if let Some(metrics) = ui.scroll_metrics(&body) {
                    let range = (metrics.max_offset() > 0.0).then(|| scrollbar::Range {
                        offset: metrics.offset,
                        page: metrics.viewport,
                        max: metrics.max_offset(),
                    });
                    if let Some(offset) = bar.draw(ui, pal, false, height, range) {
                        ui.set_scroll_offset(&body, offset);
                    }
                }
                ui.local_mut("theme-scroll", scrollbar::Scrollbar::default, |slot| {
                    *slot = bar
                });
            });
        rule(ui, pal.c("border-subtle"), false);
        let (import, cycle) = ui
            .container(
                Style::row()
                    .w_fill()
                    .h(35)
                    .px(10)
                    .items_center()
                    .rounded_b(7)
                    .bg(pal.c("bg-chrome")),
            )
            .children(|ui| {
                let import = ui
                    .container(Style::stack().w(178).h(24).rounded(4))
                    .hover(|s| s.bg(pal.c("ghost-hover")))
                    .children(|ui| {
                        ui.container(Style::row().fill().px(8).gap(4).items_center())
                            .children(|ui| {
                                icons::draw(ui, "upload", pal.c("fg-primary"), 11);
                                ui.text("导入 VS Code .json 主题")
                                    .text_size(11.5)
                                    .font_medium()
                                    .truncate();
                            });
                        action_region(ui, "导入 VS Code .json 主题", "")
                    });
                ui.spacer();
                let binding = commands::entry(Cmd::ThemeNext).binding(&self.prefs.values);
                let keys = if binding.is_empty() {
                    "Alt T".into()
                } else {
                    binding.replace('+', " ")
                };
                let cycle = ui
                    .container(
                        Style::stack()
                            .h(18)
                            .w(21.0 + 5.5 * keys.chars().count() as f32),
                    )
                    .children(|ui| {
                        ui.container(Style::row().fill().justify_end())
                            .children(|ui| key_chip(ui, pal, &keys));
                        action_region(ui, &keys, "顺序轮换主题")
                    });
                (import, cycle)
            });
        if import || cycle {
            self.close_overlay();
            self.execute(
                ui,
                if import {
                    Cmd::ThemeImport
                } else {
                    Cmd::ThemeNext
                },
            );
        } else if let Some(index) = select {
            self.choose_theme(index);
            self.close_overlay();
        }
    }

    fn recent_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let field = self.picker_input(ui, "打开最近项目");
        let search = self.palette_query.to_lowercase();
        let candidates: Vec<_> = self
            .session
            .recent
            .iter()
            .filter(|path| path_text(path).to_lowercase().contains(&search))
            .collect();
        if field.changed() {
            self.picker_index = 0;
        }
        picker_navigation(ui, &mut self.picker_index, candidates.len());
        let mut open = None;
        let mut forget = None;
        if field.submitted() {
            open = candidates.get(self.picker_index).map(|p| (*p).clone());
        }
        if candidates.is_empty() {
            muted(ui, "没有匹配的最近项目", pal);
        }
        ui.list(candidates.len())
            .row_height(31)
            .w(Sizing::FILL)
            .h(candidates.len().clamp(1, 10) as f32 * 31.0)
            .show(|ui, i| {
                let path = candidates[i];
                ui.container(Style::row().items_center().h(30).w_fill().gap(5))
                    .children(|ui| {
                        if picker_row(
                            ui,
                            pal,
                            Icon::Folder,
                            &label(path),
                            &path_text(path),
                            self.picker_index == i,
                        ) {
                            open = Some(path.clone());
                        }
                        if !self.recent_dirs.contains(path)
                            && icon_button(ui, Icon::Close, "移除失效项目").clicked()
                        {
                            forget = Some(path.clone());
                        }
                    });
            });
        if let Some(path) = open {
            self.close_overlay();
            self.open_project(path);
        }
        if let Some(path) = forget {
            self.forget_recent(path);
        }
    }

    fn tasks_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let field = self.picker_input(ui, "选择任务");
        if ui
            .button("重新识别任务")
            .small()
            .ghost()
            .icon(Icon::Refresh)
            .clicked()
        {
            self.list_tasks(None);
        }
        if self.root.is_none() {
            muted(ui, "请先打开项目文件夹", pal);
            return;
        }
        if self.tasks_loading {
            muted(ui, "正在识别任务…", pal);
            return;
        }
        if field.changed() {
            self.picker_index = 0;
        }
        let query = self.palette_query.to_lowercase();
        let items: Vec<_> = self
            .tasks
            .iter()
            .filter(|v| !self.tasks_build_only || v["group"] == "build")
            .filter(|v| strv(&v["label"]).to_lowercase().contains(&query))
            .collect();
        picker_navigation(ui, &mut self.picker_index, items.len());
        let mut chosen = if field.submitted() {
            items.get(self.picker_index).map(|v| (*v).clone())
        } else {
            None
        };
        if items.is_empty() {
            muted(ui, "没有匹配的任务", pal);
        }
        ui.list(items.len())
            .row_height(31)
            .w(Sizing::FILL)
            .h(items.len().clamp(1, 10) as f32 * 31.0)
            .show(|ui, i| {
                let v = items[i];
                let detail = rows(&v["command"])
                    .iter()
                    .map(strv)
                    .collect::<Vec<_>>()
                    .join(" ");
                if picker_row(
                    ui,
                    pal,
                    Icon::Terminal,
                    strv(&v["label"]),
                    &detail,
                    self.picker_index == i,
                ) {
                    chosen = Some(v.clone());
                }
            });
        for err in self.task_errors.iter().take(3) {
            ui.text(strv(&err["message"]))
                .text_size(12)
                .text_color(pal.c("status-error"))
                .w_fill();
        }
        if let Some(item) = chosen {
            self.run_task(&item);
        }
    }

    fn servers_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        self.overlay_header(ui, pal, "语言服务");
        if self.servers.is_empty() {
            muted(ui, "正在读取语言服务列表…", pal);
        }
        let mut install = None;
        let mut specify = None;
        ui.scroll()
            .style(
                Style::column()
                    .w_fill()
                    .h((self.servers.len().max(1) * 47).min(330) as f32),
            )
            .children(|ui| {
                for v in &self.servers {
                    let lang = strv(&v["language"]);
                    ui.key(lang, |ui| {
                        ui.container(Style::row().h(46).w_fill().items_center().gap(8).px(6))
                            .children(|ui| {
                                ui.container(Style::column().w_fill().gap(2))
                                    .children(|ui| {
                                        ui.text(format!(
                                            "{} · {}",
                                            language_label(lang),
                                            strv(&v["name"])
                                        ))
                                        .font_semibold()
                                        .text_size(12);
                                        muted(
                                            ui,
                                            match strv(&v["state"]) {
                                                "installed" => "已安装",
                                                "missingPrerequisite" => "缺少前置工具",
                                                _ => "未安装",
                                            },
                                            pal,
                                        );
                                    });
                                if v["installable"] == true
                                    && v["installing"] != true
                                    && ui.button("安装").small().primary().clicked()
                                {
                                    install = Some(lang.to_owned());
                                }
                                if v["installing"] == true {
                                    ui.text("安装中…").muted();
                                }
                                if ui.button("指定路径").small().outline().clicked() {
                                    specify = Some(lang.to_owned());
                                }
                            });
                        rule(ui, pal.c("border-subtle"), false);
                    });
                }
            });
        if let Some(lang) = install {
            self.install_lsp(lang);
        }
        if let Some(lang) = specify {
            self.lsp_path_dialog(ui, lang);
        }
    }

    /// 与 Qt 一样，缺失/进度提示位于编辑区右下，不阻止继续编辑。
    pub(super) fn draw_lsp_toast(
        &mut self,
        ui: &mut Ui<'_>,
        pal: &Palette,
        editor: cpui::Rect,
    ) -> Option<cpui::Rect> {
        let value = self.lsp_toast.clone()?;
        if editor.w < 290.0 || editor.h < 125.0 {
            return None;
        }
        let lang = strv(&value["language"]);
        let server = match (strv(&value["name"]), lang) {
            ("", "c" | "cpp") => "clangd",
            ("", "go") => "gopls",
            ("", "java") => "jdtls",
            ("", "python") => "basedpyright",
            ("", lang) => lang,
            (name, _) => name,
        };
        let phase = strv(&value["phase"]);
        let missing = phase.is_empty();
        let failed = phase == "failed";
        let installable = value["installable"] == true;
        let language =
            if installable && toast_languages(&value).len() > 1 && matches!(lang, "c" | "cpp") {
                "C/C++"
            } else {
                language_label(lang)
            };
        let title = if missing {
            format!("缺少 {language} 语言服务（{server}）")
        } else if failed {
            format!("{server} 安装失败")
        } else {
            format!("正在安装 {server}")
        };
        let body = if missing && installable {
            format!("未检测到可用的 {server}，是否按需下载安装到应用目录？")
        } else {
            strv(value["error"].get("message").unwrap_or(&value["message"])).to_owned()
        };
        let tone = if missing {
            "status-modified"
        } else if failed {
            "status-error"
        } else {
            "status-info"
        };
        let width = (editor.w - 24.0).min(392.0);
        let mut choice = None;
        let (_, response) = ui.key("lsp-toast", |ui| {
            ui.container(
                Style::column()
                    .absolute()
                    .bottom(12)
                    .right(12)
                    .w(width)
                    .pl(12)
                    .pr(10)
                    .py(10)
                    .gap(6)
                    .min_h(125)
                    .rounded(8)
                    .bg(pal.c("bg-elevated"))
                    .border(1, pal.c("border-strong")),
            )
            .children_with_response(|ui| {
                ui.container(Style::row().w_fill().h(22).gap(6).items_center())
                    .children(|ui| {
                        ui.container(Style::row().w(7).h(7).rounded(4).bg(pal.c(tone)))
                            .children(|_| {});
                        ui.text(&title)
                            .text_size(12.5)
                            .font_semibold()
                            .w_fill()
                            .truncate();
                        if icon_button(ui, Icon::Close, "关闭提示").clicked() {
                            choice = Some("close");
                        }
                    });
                ui.container(Style::column().w_fill().min_h(41).justify_center())
                    .children(|ui| {
                        ui.text(&body)
                            .text_size(11.5)
                            .text_color(pal.c("fg-secondary"))
                            .w_fill();
                    });
                if !missing
                    && !failed
                    && let (Some(done), Some(total)) = (
                        value["downloadedBytes"].as_u64(),
                        value["totalBytes"].as_u64(),
                    )
                    && total != 0
                {
                    muted(
                        ui,
                        format!("{:.0}%", 100.0 * done as f64 / total as f64),
                        pal,
                    );
                }
                if missing || failed {
                    ui.container(Style::row().w_fill().pt(2).gap(6).justify_end())
                        .children(|ui| {
                            if (installable || failed)
                                && ui
                                    .button(if failed { "重试" } else { "安装" })
                                    .small()
                                    .primary()
                                    .clicked()
                            {
                                choice = Some("install");
                            }
                            if ui.button("指定路径").small().outline().clicked() {
                                choice = Some("path");
                            }
                            if missing && ui.button("不再提示").small().outline().clicked() {
                                choice = Some("never");
                            }
                        });
                }
            })
        });
        match choice {
            Some("close" | "never") => {
                self.dismiss_lsp_toast(choice == Some("never"));
                self.focus_editor = true;
            }
            Some("path") => self.lsp_path_dialog(ui, lang.to_owned()),
            Some("install") => self.install_lsp(lang.to_owned()),
            _ => {}
        }
        let rect = response.rect();
        if rect.w == 0.0 {
            ui.request_repaint();
        }
        Some(rect)
    }

    fn lsp_path_dialog(&mut self, ui: &mut Ui<'_>, lang: String) {
        if self.file_dialog.is_some() {
            return;
        }
        self.lsp_path_language = Some(lang.clone());
        self.show_file_dialog(
            ui,
            "lsp-path",
            FileDialog::open_file()
                .title(format!("选择 {} 语言服务可执行文件", language_label(&lang)))
                .filter("可执行文件", &["exe", "cmd", "bat"]),
        );
    }

    fn definitions_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let field = self.picker_input(ui, "选择定义");
        if field.changed() {
            self.picker_index = 0;
        }
        let query = self.palette_query.to_lowercase();
        let choices: Vec<_> = self
            .definitions
            .iter()
            .enumerate()
            .filter_map(|(i, target)| {
                let path = self
                    .root
                    .as_ref()
                    .and_then(|root| target.path.strip_prefix(root).ok())
                    .unwrap_or(&target.path);
                let title = format!("{}:{}", path_text(path), target.jump.line + 1);
                title.to_lowercase().contains(&query).then_some((i, title))
            })
            .collect();
        picker_navigation(ui, &mut self.picker_index, choices.len());
        let mut choice = field
            .submitted()
            .then(|| choices.get(self.picker_index))
            .flatten()
            .map(|v| v.0);
        if choices.is_empty() {
            muted(ui, "没有匹配的定义", pal);
        }
        ui.list(choices.len())
            .row_height(31)
            .w(Sizing::FILL)
            .h(choices.len().clamp(1, 10) as f32 * 31.0)
            .show(|ui, i| {
                let (index, title) = &choices[i];
                if picker_row(ui, pal, Icon::File, title, "", self.picker_index == i) {
                    choice = Some(*index);
                }
            });
        if let Some(index) = choice {
            let target = &self.definitions[index];
            let (path, jump) = (target.path.clone(), target.jump.clone());
            self.close_overlay();
            self.open_file(path, Some(jump));
        }
    }

    fn completion_panel(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let field = self.picker_input(ui, "补全");
        let query = self.palette_query.to_lowercase();
        let items: Vec<_> = self
            .completions
            .iter()
            .filter(|v| strv(&v["filter"]).to_lowercase().contains(&query))
            .collect();
        if field.changed() {
            self.picker_index = 0;
        }
        picker_navigation(ui, &mut self.picker_index, items.len());
        let mut chosen = if field.submitted() {
            items.get(self.picker_index).map(|v| (*v).clone())
        } else {
            None
        };
        ui.list(items.len())
            .row_height(29)
            .w(Sizing::FILL)
            .h(items.len().clamp(1, 10) as f32 * 29.0)
            .show(|ui, i| {
                let v = items[i];
                if picker_row(
                    ui,
                    pal,
                    Icon::FileCode,
                    strv(&v["label"]),
                    strv(&v["detail"]),
                    i == self.picker_index,
                ) {
                    chosen = Some(v.clone());
                }
            });
        if let Some(item) = items.get(self.picker_index)
            && !strv(&item["doc_md"]).is_empty()
        {
            ui.text(strv(&item["doc_md"]))
                .text_size(11)
                .w_fill()
                .line_clamp(3)
                .muted();
        }
        if let Some(item) = chosen {
            self.complete(item);
        }
    }

    fn settings_panel(
        &mut self,
        ui: &mut Ui<'_>,
        pal: &Palette,
        w: f32,
        h: f32,
        left: f32,
        top: f32,
    ) {
        let mut json_editor = false;
        let mut close = false;
        let mut setting = None;
        ui.container(
            panel_style(pal, w, left, top)
                .h(h)
                .p(1)
                .gap(0)
                .rounded(10)
                .border(1, pal.c("border-strong")),
        )
        .children(|ui| {
            ui.container(
                Style::row()
                    .w_fill()
                    .h(49)
                    .pl(18)
                    .pr(14)
                    .gap(8)
                    .items_center()
                    .rounded_t(9)
                    .bg(pal.c("bg-chrome")),
            )
            .children(|ui| {
                ui.text("设置").text_size(14).font_semibold();
                ui.spacer();
                let theme = settings_theme(ui, pal);
                let button = ui.with_theme(theme, |ui| {
                    ui.button("在 JSON 中编辑")
                        .small()
                        .outline()
                        .icon(&icons::bitmap("file-json", pal.c("icon-secondary"), 12))
                        .response()
                });
                json_editor = button.clicked();
                close = settings_icon(ui, pal, "x", "关闭设置", 26, false);
            });
            rule(ui, pal.c("border-subtle"), false);
            if let Some(error) = self.prefs.error_message() {
                ui.container(
                    Style::row()
                        .w_fill()
                        .px(14)
                        .py(7)
                        .gap(10)
                        .items_center()
                        .bg(pal.c("bg-subtle")),
                )
                .children(|ui| {
                    ui.icon(Icon::Warning)
                        .size(15)
                        .text_color(pal.c("status-error"));
                    ui.text(&error)
                        .text_size(12)
                        .text_color(pal.c("status-error"))
                        .w_fill();
                    if ui.button("在 JSON 中编辑").small().outline().clicked() {
                        json_editor = true;
                    }
                });
                rule(ui, pal.c("status-error"), false);
            }
            let pending = self.prefs.values["ui.scale"].as_f64().unwrap() / 100.0;
            if (pending - f64::from(self.prefs.scale())).abs() > 0.001 {
                ui.container(
                    Style::row()
                        .w_fill()
                        .px(14)
                        .py(7)
                        .bg(pal.c("status-modified-bg")),
                )
                .children(|ui| {
                    ui.text("界面缩放将在下次启动后生效").text_size(12);
                });
                rule(ui, pal.c("border-subtle"), false);
            }
            let theme = settings_theme(ui, pal);
            ui.with_theme(theme, |ui| {
                ui.container(Style::stack().fill()).children(|ui| {
                    let (_, body) = ui
                        .scroll()
                        .style(Style::column().fill().pl(18).pr(24).pt(14).pb(18).gap(14))
                        .scrollbar(cpui::Scrollbar::Never)
                        .children_with_response(|ui| {
                            for (title, settings) in SETTINGS {
                                ui.container(Style::column().w_fill().gap(6))
                                    .children(|ui| {
                                        ui.container(Style::row().pl(2)).children(|ui| {
                                            ui.text(title)
                                                .font_semibold()
                                                .text_size(11)
                                                .text_color(pal.c("fg-muted"));
                                        });
                                        ui.container(
                                            Style::column()
                                                .w_fill()
                                                .py(2)
                                                .border(1, pal.c("border-subtle"))
                                                .rounded(8)
                                                .bg(pal.c("bg-canvas")),
                                        )
                                        .children(|ui| {
                                            for (i, item) in settings.iter().enumerate() {
                                                if i != 0 {
                                                    rule(ui, pal.c("border-subtle"), false);
                                                }
                                                ui.key(item.0, |ui| {
                                                    if let Some(value) =
                                                        self.setting_row(ui, pal, item)
                                                    {
                                                        setting = Some((item.0, value));
                                                    }
                                                });
                                            }
                                        });
                                    });
                            }
                        });
                    let metrics = ui.scroll_metrics(&body);
                    let range =
                        metrics
                            .filter(|m| m.max_offset() > 0.0)
                            .map(|m| scrollbar::Range {
                                offset: m.offset,
                                page: m.viewport,
                                max: m.max_offset(),
                            });
                    let mut bar = ui.local_mut(
                        "settings-scrollbar",
                        scrollbar::Scrollbar::default,
                        std::mem::take,
                    );
                    if let Some(offset) =
                        bar.draw(ui, pal, false, metrics.map_or(0.0, |m| m.viewport), range)
                    {
                        ui.set_scroll_offset(&body, offset);
                    }
                    let was_visible = ui.local_mut(
                        "settings-scrollbar-visible",
                        || false,
                        |old| std::mem::replace(old, range.is_some()),
                    );
                    if was_visible != range.is_some() {
                        ui.request_repaint();
                    }
                    ui.local_mut(
                        "settings-scrollbar",
                        scrollbar::Scrollbar::default,
                        |slot| *slot = bar,
                    );
                });
            });
        });
        if let Some((key, value)) = setting {
            if key == "ui.theme" {
                if let Some(index) = value.and_then(|v| v.as_u64()) {
                    self.choose_theme(index as usize);
                }
            } else {
                self.setting(key, value);
                if key == "editor.fontFamily" {
                    self.settings_font = None;
                }
                if key == "terminal.shell" {
                    self.settings_shell = None;
                }
            }
        }
        if json_editor {
            self.settings_json();
        } else if close {
            self.close_overlay();
        }
    }

    fn setting_row(
        &mut self,
        ui: &mut Ui<'_>,
        pal: &Palette,
        entry: &Setting,
    ) -> Option<Option<Value>> {
        let Setting(key, title, description, control) = entry;
        let key = *key;
        let overridden = self.prefs.overrides.contains(key);
        let invalid = !self.prefs.settings_error.is_empty();
        let value = &self.prefs.values[key];
        let mut output = None;
        ui.container(Style::row().w_fill().h(49).px(10).gap(10).items_center())
            .children(|ui| {
                ui.container(
                    Style::column()
                        .size(2, 28)
                        .rounded(1)
                        .bg(pal.c(if overridden { "accent-bg" } else { "bg-canvas" })),
                )
                .children(|_| {});
                ui.container(Style::column().w_fill().gap(2))
                    .children(|ui| {
                        ui.text(title).text_size(12.5).font_medium();
                        ui.text(description)
                            .text_size(11)
                            .text_color(pal.c("fg-muted"))
                            .truncate();
                    });
                match control {
                    Control::Theme => {
                        let mut options = Vec::new();
                        let mut headings = Vec::new();
                        for (order, heading) in ["已导入", "亮色", "深色"].into_iter().enumerate()
                        {
                            let items = self
                                .prefs
                                .palettes
                                .iter()
                                .enumerate()
                                .filter(|(_, p)| {
                                    let imported = p.id.starts_with("imported:");
                                    match order {
                                        0 => imported,
                                        1 => !imported && !p.dark,
                                        _ => !imported && p.dark,
                                    }
                                })
                                .map(|(i, p)| (i, p.name.as_str()));
                            let group = options.len();
                            options.extend(items);
                            if options.len() > group {
                                let index = usize::MAX - order;
                                options.insert(group, (index, heading));
                                headings.push(index);
                            }
                        }
                        let mut index = self.prefs.theme;
                        let mut response = None;
                        ui.container(Style::stack().size(200, 28)).children(|ui| {
                            // 组合框仍由 CPUI 提供，叠加的主题取色不接收点击。
                            let options = options
                                .iter()
                                .map(|&(id, name)| {
                                    (
                                        id,
                                        if headings.contains(&id) {
                                            name.to_owned()
                                        } else {
                                            format!("     {name}")
                                        },
                                    )
                                })
                                .collect::<Vec<_>>();
                            response = Some(
                                ui.select(&mut index, &options)
                                    .disabled_options(&headings)
                                    .small()
                                    .w(200)
                                    .aria_label(title)
                                    .response(),
                            );
                            ui.container(Style::row().absolute().left(9).top(8).size(12, 12))
                                .children(|ui| theme_dot(ui, pal));
                        });
                        let response = response.expect("主题组合框已布局");
                        if std::mem::take(&mut self.overlay_focus) {
                            ui.focus(&response);
                        }
                        if response.changed() {
                            output = Some(Some(json!(index)));
                        }
                    }
                    Control::Scale => {
                        let mut n = value.as_u64().unwrap();
                        let mut presets = vec![100, 110, 125, 150];
                        if !presets.contains(&n) {
                            presets.push(n);
                            presets.sort_unstable();
                        }
                        let options = presets
                            .into_iter()
                            .map(|v| {
                                (
                                    v,
                                    match v {
                                        110 => "110%（默认）".to_owned(),
                                        100 | 125 | 150 => format!("{v}%"),
                                        _ => format!("{v}%（自定义）"),
                                    },
                                )
                            })
                            .collect::<Vec<_>>();
                        if ui
                            .select(&mut n, &options)
                            .small()
                            .w(200)
                            .aria_label(title)
                            .disabled(invalid)
                            .changed()
                        {
                            output = Some(Some(json!(n)));
                        }
                    }
                    Control::Toggle => {
                        let on = *value == true;
                        if settings_toggle(ui, pal, title, on, invalid) {
                            output = Some(Some(json!(!on)));
                        }
                    }
                    Control::Number(unit) => {
                        let n = value.as_u64().unwrap() as i32;
                        if let Some(n) = settings_number(ui, pal, title, n, unit, invalid) {
                            output = Some(Some(json!(n)));
                        }
                    }
                    Control::Font | Control::Shell => {
                        let input = if matches!(control, Control::Font) {
                            &mut self.settings_font
                        } else {
                            &mut self.settings_shell
                        };
                        let value = input.get_or_insert_with(|| strv(value).to_owned());
                        let edited = ui
                            .text_input(value)
                            .small()
                            .mono()
                            .w(200)
                            .aria_label(title)
                            .disabled(invalid)
                            .response();
                        if (edited.submitted() || edited.lost_focus())
                            && *value != strv(&self.prefs.values[key])
                        {
                            output = Some(Some(json!(value.trim())));
                        }
                    }
                }
                if overridden && !matches!(control, Control::Theme) {
                    if settings_icon(
                        ui,
                        pal,
                        "refresh-cw",
                        &format!("恢复默认：{title}"),
                        24,
                        invalid,
                    ) {
                        output = Some(None);
                    }
                } else {
                    ui.container(Style::row().w(24)).children(|_| {});
                }
            });
        output
    }
}

/// 设置控件沿用 Qt 的 28px 高度、弱边框与单像素焦点描边。
fn settings_theme(ui: &Ui<'_>, pal: &Palette) -> cpui::Theme {
    let mut theme = ui.theme();
    theme.control_height_sm = 28.0;
    theme.font_size_sm = 12.0;
    theme.radius = 6.0;
    theme.radius_sm = 6.0;
    theme.accent = pal.c("border-focused");
    theme.ring = theme.accent.alpha(0.0);
    theme
}

fn settings_icon(
    ui: &mut Ui<'_>,
    pal: &Palette,
    icon: &'static str,
    label: &str,
    size: i32,
    disabled: bool,
) -> bool {
    ui.container(Style::stack().size(size, size).rounded(4))
        .hover(|s| s.when(!disabled, |s| s.bg(pal.c("ghost-hover"))))
        .disabled(disabled)
        .children(|ui| {
            let hit = action_hit(ui, label, label);
            ui.container(Style::row().fill().center()).children(|ui| {
                icons::draw(
                    ui,
                    icon,
                    pal.c(if hit.hovered() {
                        "fg-primary"
                    } else {
                        "icon-secondary"
                    }),
                    12,
                );
            });
            hit.clicked()
                || ui.key_pressed_on(&hit, Key::Enter)
                || ui.key_pressed_on(&hit, Key::Space)
        })
}

/// 原版关闭态为细描边和低对比滑块，不能使用 CPUI 默认的白色滑块。
fn settings_toggle(ui: &mut Ui<'_>, pal: &Palette, label: &str, on: bool, disabled: bool) -> bool {
    ui.container(Style::stack().size(36, 20))
        .disabled(disabled)
        .children(|ui| {
            let hit = ui
                .canvas(36, 20)
                .keys(&[Key::Space])
                .aria_role(cpui::accesskit::Role::Button)
                .aria_label(label)
                .aria_value(if on { "开启" } else { "关闭" })
                .paint(|p| {
                    let alpha = if disabled { 0.45 } else { 1.0 };
                    let focus = p.response().focused();
                    let stroke = if focus {
                        1.5
                    } else if on {
                        0.0
                    } else {
                        1.0
                    };
                    if stroke > 0.0 {
                        p.rounded(
                            Rect::new(1.0, 1.0, 34.0, 18.0),
                            9.0,
                            pal.c(if focus {
                                "border-focused"
                            } else {
                                "border-strong"
                            })
                            .alpha(alpha),
                        );
                    }
                    p.rounded(
                        Rect::new(
                            1.0 + stroke,
                            1.0 + stroke,
                            34.0 - 2.0 * stroke,
                            18.0 - 2.0 * stroke,
                        ),
                        9.0 - stroke,
                        pal.c(if on { "accent-bg" } else { "bg-subtle" })
                            .alpha(alpha),
                    );
                    p.rounded(
                        Rect::new(if on { 19.0 } else { 3.0 }, 3.0, 14.0, 14.0),
                        7.0,
                        pal.c(if on { "accent-fg" } else { "fg-muted" })
                            .alpha(alpha),
                    );
                });
            hit.clicked() || ui.key_pressed_on(&hit, Key::Space)
        })
}

/// 数值和上下箭头共用一个描边。输入提交与步进遵守 Qt 设置页的写回时机。
fn settings_number(
    ui: &mut Ui<'_>,
    pal: &Palette,
    label: &str,
    value: i32,
    unit: &str,
    disabled: bool,
) -> Option<i32> {
    let (saved, mut text) = ui.local("number-draft", || (value, value.to_string()));
    if saved != value {
        text = value.to_string();
    }
    let mut next = value;
    let field: Response = ui
        .container(
            Style::row()
                .size(120, 28)
                .pl(8)
                .gap(2)
                .items_center()
                .rounded(6)
                .bg(pal.c(if disabled { "bg-subtle" } else { "bg-elevated" }))
                .border(
                    1,
                    pal.c(if disabled {
                        "border-subtle"
                    } else {
                        "border-default"
                    }),
                ),
        )
        .hover(|s| s.when(!disabled, |s| s.border(1, pal.c("border-strong"))))
        .focus_within(|s| s.border(1, pal.c("border-focused")))
        .disabled(disabled)
        .children(|ui| {
            let field = ui
                .container(Style::stack().w_fill().h(26).overflow_hidden())
                .children(|ui| {
                    // 单位不参与可编辑内容，位置与现有数字紧邻，不占用步进按钮的空间。
                    let font = Font::mono(12.0);
                    let suffix_x = ui.font_system().measure(font, &text);
                    let field = ui
                        .container(Style::row().fill().items_center())
                        .children(|ui| {
                            ui.text_input(&mut text)
                                .small()
                                .mono()
                                .unframed()
                                .w_fill()
                                .aria_label(label)
                                .response()
                        });
                    if !unit.is_empty() && !field.focused() {
                        // 文本框和后缀使用同一行盒、同一基线，避免 14 与 px 上下错位。
                        let metrics = ui.font_system().metrics(font);
                        let line = (metrics.ascent + metrics.descent).ceil();
                        let top =
                            (26.0 - line) * 0.5 + (line - metrics.ascent - metrics.descent) * 0.5;
                        ui.container(Style::row().absolute().inset(0))
                            .children(|ui| {
                                ui.canvas(Sizing::FILL, Sizing::FILL)
                                    .pointer_events_none()
                                    .paint(|p| {
                                        p.text(
                                            font,
                                            (suffix_x, top),
                                            unit,
                                            pal.c(if disabled { "fg-muted" } else { "fg-primary" }),
                                        );
                                    });
                            });
                    }
                    field
                });
            ui.container(Style::column().size(20, 26)).children(|ui| {
                for (key, icon, step, name) in [
                    (Key::Up, "chevron-up", 1_i32, "增加"),
                    (Key::Down, "chevron-down", -1_i32, "减少"),
                ] {
                    let action = ui.key(step, |ui| {
                        ui.container(Style::stack().size(20, 13))
                            .hover(|s| s.when(!disabled, |s| s.bg(pal.c("ghost-hover"))))
                            .children(|ui| {
                                let hit = ui
                                    .canvas(20, 13)
                                    .aria_role(cpui::accesskit::Role::Button)
                                    .aria_label(format!("{name}{label}"))
                                    .paint(|_| {});
                                ui.container(Style::row().fill().center()).children(|ui| {
                                    icons::draw(ui, icon, pal.c("icon-secondary"), 9)
                                });
                                hit.clicked()
                            })
                    });
                    if !disabled && (action || ui.key_pressed_on(&field, key)) {
                        let current = text.parse::<i32>().ok().filter(|n| *n > 0).unwrap_or(value);
                        next = current.saturating_add(step).max(1);
                        text = next.to_string();
                        if action {
                            ui.focus(&field);
                        }
                    }
                }
            });
            field
        });
    if !disabled && next == value && (field.submitted() || field.lost_focus()) {
        next = text
            .trim()
            .parse::<i32>()
            .ok()
            .filter(|n| *n > 0)
            .unwrap_or(value);
        text = next.to_string();
    }
    ui.local_mut(
        "number-draft",
        || (value, String::new()),
        |slot| *slot = (value, text),
    );
    (next != value).then_some(next)
}

/// 匹配下标由核心按 UTF-16 给出。按字符边界分段，保留 Emoji 与中文的完整字形。
fn command_title(ui: &mut Ui<'_>, pal: &Palette, row: &Row, selected: bool) {
    let fg = pal.c(if selected {
        "fg-primary"
    } else {
        "fg-secondary"
    });
    let title = &row.entry.title;
    if row.positions.is_empty() {
        ui.text(title)
            .text_size(12)
            .text_color(fg)
            .w_fill()
            .truncate();
        return;
    }
    ui.container(Style::row().w_fill())
        .text_size(12)
        .children(|ui| {
            ui.rich_text::<()>(|rich| {
                let mut start = 0;
                let mut offset = 0;
                let mut was_hit = row.positions.contains(&0);
                for (byte, ch) in title.char_indices() {
                    let hit = row.positions.contains(&offset);
                    offset += ch.len_utf16() as u32;
                    if hit != was_hit {
                        let run = rich.text(&title[start..byte]);
                        if was_hit {
                            run.text_color(pal.c("status-info"))
                                .font_weight(cpui::FontWeight::SEMIBOLD);
                        }
                        (start, was_hit) = (byte, hit);
                    }
                }
                let run = rich.text(&title[start..]);
                if was_hit {
                    run.text_color(pal.c("status-info"))
                        .font_weight(cpui::FontWeight::SEMIBOLD);
                }
            })
            .text_color(fg)
            .w(Sizing::FILL)
            .truncate();
        });
}

/// 色样大小、语法令牌、双行标签和选中勾均与 Qt ThemeOption 相同。
fn theme_option(ui: &mut Ui<'_>, pal: &Palette, theme: &Palette, desc: &str, active: bool) -> bool {
    ui.container(
        Style::stack()
            .w_fill()
            .h(40)
            .rounded(4)
            .when(active, |s| s.bg(pal.c("bg-active-file"))),
    )
    .hover(|s| s.when(!active, |s| s.bg(pal.c("ghost-hover"))))
    .children(|ui| {
        ui.container(Style::row().fill().px(8).gap(9).items_center())
            .children(|ui| {
                ui.container(
                    Style::row()
                        .size(52, 18)
                        .p(3)
                        .gap(2)
                        .rounded(5)
                        .border(1, theme.c("border-subtle"))
                        .bg(theme.c("bg-chrome")),
                )
                .children(|ui| {
                    for color in ["bg-canvas", "syn-keyword", "syn-fn", "syn-string"] {
                        ui.container(Style::row().size(10, 12).rounded(2).bg(theme.c(color)))
                            .children(|_| {});
                    }
                });
                ui.container(Style::column().w_fill().gap(1))
                    .children(|ui| {
                        ui.text(&theme.name).text_size(12).font_medium().truncate();
                        ui.text(desc)
                            .text_size(10.5)
                            .text_color(pal.c("fg-muted"))
                            .truncate();
                    });
                ui.container(Style::row().size(14, 14).center())
                    .children(|ui| {
                        if active {
                            icons::draw(ui, "check", pal.c("fg-primary"), 13);
                        }
                    });
            });
        action_region(ui, &theme.name, desc)
    })
}

fn panel_style(pal: &Palette, w: f32, left: f32, top: f32) -> Style {
    panel_surface(pal, w, left).top(top)
}

/// 浮层共享外观，锚点由各自入口决定。
fn panel_surface(pal: &Palette, w: f32, left: f32) -> Style {
    Style::column()
        .absolute()
        .left(left)
        .w(w)
        .gap(4)
        .rounded(8)
        .bg(pal.c("bg-elevated"))
        .border(1, pal.c("border-default"))
        .shadow(15, 4, Color::hex(0).alpha(0.32))
}

fn picker_row(
    ui: &mut Ui<'_>,
    pal: &Palette,
    icon: Icon,
    title: &str,
    detail: &str,
    selected: bool,
) -> bool {
    ui.container(
        Style::stack()
            .w_fill()
            .h(29)
            .rounded(4)
            .bg(pal.c(if selected { "bg-active" } else { "bg-elevated" })),
    )
    .hover(|s| s.bg(pal.c("bg-hover")))
    .children(|ui| {
        ui.container(Style::row().fill().px(8).gap(7).items_center())
            .children(|ui| {
                ui.icon(icon).size(14).text_color(pal.c("fg-muted"));
                ui.text(title).text_size(13).truncate().w_fill();
                if !detail.is_empty() {
                    ui.text(detail).w(154).text_size(11).muted().truncate();
                }
            });
        action_region(ui, title, detail)
    })
}

fn picker_navigation(ui: &mut Ui<'_>, index: &mut usize, len: usize) {
    if ui.take_key(Key::Down) {
        *index = (*index + 1).min(len.saturating_sub(1));
    }
    if ui.take_key(Key::Up) {
        *index = index.saturating_sub(1);
    }
}
