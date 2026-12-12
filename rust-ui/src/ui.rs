//! Kestrel 工作台的可见布局和操作入口，使用现有主题令牌。
mod overlays;
pub(crate) mod scrollbar;
mod sidebar;

use crate::{
    commands::{self, Cmd},
    document::{Ending, label, path_text},
    icons,
    preferences::Palette,
    workbench::{Drawer, Overlay, Prompt, Side, Switch, Workbench, strv},
};
use cpui::{
    Color, FileDialog, FileDialogOutcome, Font, FontWeight, IconName as Icon, Key, Response,
    Sizing, Style, Ui,
    raw_window_handle::{HasWindowHandle, RawWindowHandle},
};
use kestrel_core::lsp::Command as Lsp;
use std::{
    fmt::Display,
    os::windows::process::CommandExt,
    path::{Path, PathBuf},
    process::Command,
};
use windows_sys::Win32::{Foundation::HWND, System::Threading::CREATE_NO_WINDOW};

/// 拖放只携带标签 ID，同一窗口内重排，不转移编辑器或创建窗口。
#[derive(Clone, Copy)]
struct TabDrag(u64);

/// 边线单独占用一像素，不在内容区叠矩形卡片。
fn rule(ui: &mut Ui<'_>, color: Color, vertical: bool) {
    ui.container(
        if vertical {
            Style::column().w(1).h_fill()
        } else {
            Style::column().h(1).w_fill()
        }
        .bg(color),
    )
    .children(|_| {});
}

fn icon_button(ui: &mut Ui<'_>, icon: Icon, label: &str) -> Response {
    ui.button(label)
        .ghost()
        .small()
        .w(27)
        .icon(icon)
        .icon_only()
        .tooltip(label)
        .response()
}

fn chip(ui: &mut Ui<'_>, text: &str, selected: bool) -> bool {
    let mut theme = ui.theme();
    theme.secondary = theme.muted;
    ui.with_theme(theme, |ui| {
        ui.button(text)
            .small()
            .when(!selected, |btn| btn.ghost())
            .clicked()
    })
}

/// 复用 CPUI 的命中、Tab 与无障碍行为；视觉内容保留原本的行布局。
fn action_region(ui: &mut Ui<'_>, label: &str, detail: &str) -> bool {
    let hit = action_hit(ui, label, detail);
    hit.clicked() || ui.key_pressed_on(&hit, Key::Enter) || ui.key_pressed_on(&hit, Key::Space)
}

fn action_hit(ui: &mut Ui<'_>, label: &str, detail: &str) -> Response {
    let hit = action_target(ui, label, detail);
    ui.tooltip(&hit, detail);
    hit
}

/// 文件树的完整路径只供读屏区分同名项，悬停时不遮挡相邻行。
fn action_target(ui: &mut Ui<'_>, label: &str, detail: &str) -> Response {
    ui.canvas(Sizing::FILL, Sizing::FILL)
        .keys(&[Key::Enter, Key::Space])
        .aria_role(cpui::accesskit::Role::Button)
        .aria_label(label)
        .aria_description(detail)
        .paint(|_| {})
}

fn muted(ui: &mut Ui<'_>, text: impl Display, pal: &Palette) {
    ui.text(text)
        .text_color(pal.c("fg-muted"))
        .text_size(12)
        .truncate();
}

/// 与 Qt 的 KbdChip 一致：固定高度、等宽字形和一像素弱边框。
fn key_chip(ui: &mut Ui<'_>, pal: &Palette, text: &str) {
    ui.container(
        Style::row()
            .h(18)
            .px(4)
            .items_center()
            .rounded(4)
            .border(1, pal.c("border-subtle"))
            .bg(pal.c("bg-subtle")),
    )
    .children(|ui| {
        ui.text(text)
            .mono()
            .text_size(10.5)
            .text_color(pal.c("fg-secondary"));
    });
}

fn theme_dot(ui: &mut Ui<'_>, pal: &Palette) {
    let base = pal.c("bg-canvas");
    let accent = pal.c("syn-fn");
    let border = pal.c("border-strong");
    ui.canvas(12, 12).pointer_events_none().paint(|p| {
        let mut circle = cpui::Path::new();
        circle
            .arc((6.0, 6.0), 4.5, 0.0, std::f32::consts::TAU)
            .close();
        p.fill_path(&circle, cpui::FillRule::NonZero, base);
        let mut half = cpui::Path::new();
        let angle = std::f32::consts::FRAC_PI_4;
        half.arc((6.0, 6.0), 4.5, -angle, 3.0 * angle).close();
        p.fill_path(&half, cpui::FillRule::NonZero, accent);
        p.circle((6.0, 6.0), 4.5, 1.0, border);
    });
}

/// 标题栏工具按钮的热区与图标分开，保持 Qt 的 26px 控件尺寸。
fn title_tool(
    ui: &mut Ui<'_>,
    pal: &Palette,
    label: &str,
    icon: &'static str,
    checked: bool,
) -> bool {
    let fg = pal.c(if checked {
        "fg-primary"
    } else {
        "fg-secondary"
    });
    let mut clicked = false;
    ui.container(
        Style::stack()
            .w(26)
            .h(26)
            .rounded(5)
            .when(checked, |s| s.bg(pal.c("ghost-active"))),
    )
    .hover(|s| {
        s.bg(pal.c(if checked {
            "ghost-active"
        } else {
            "ghost-hover"
        }))
    })
    .children(|ui| {
        ui.container(Style::row().fill().justify_center().items_center())
            .children(|ui| icons::draw(ui, icon, fg, 14));
        clicked = action_region(ui, label, label);
    });
    clicked
}

/// 查找卡片和 Qt 共用 22px 热区、图标和选中描边。
fn find_tool(
    ui: &mut Ui<'_>,
    pal: &Palette,
    icon: &'static str,
    label: &str,
    checked: bool,
) -> bool {
    ui.container(Style::stack().size(22, 22).rounded(4).when(checked, |s| {
        s.bg(pal.c("ghost-active"))
            .border(1, pal.c("border-strong"))
    }))
    .hover(|s| s.when(!checked, |s| s.bg(pal.c("ghost-hover"))))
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
                13,
            );
        });
        hit.clicked() || ui.key_pressed_on(&hit, Key::Enter) || ui.key_pressed_on(&hit, Key::Space)
    })
}

impl Workbench {
    pub fn draw(&mut self, ui: &mut Ui<'_>) {
        startup_mark!("ui start");
        let parent = match ui.window_handle().ok().map(|h| h.as_raw()) {
            Some(RawWindowHandle::Win32(h)) => Some(h.hwnd.get() as HWND),
            _ => None,
        };
        if let Some(parent) = parent {
            self.register_window(parent, ui.waker());
        }
        self.initialize(ui.waker());
        // 本帧可能由消息或输入唤醒；先归并子控件通知，再决定命令对应的版本。
        let mut native = std::mem::take(&mut self.native_commands);
        native.extend(self.notices());
        self.tick(ui);
        self.dialog_results(ui);
        for action in native {
            if !self.editor_covered() {
                // 历史目标若已关掉，先完成加载，成功后下一步才能消费该记录。
                if matches!(action, Cmd::NavigateBack | Cmd::NavigateForward)
                    && self.pending_jump.is_some()
                    && let Some(parent) = parent
                {
                    self.editor_for_frame(parent, ui.waker());
                }
                self.execute(ui, action);
            }
        }
        if self.prompt.is_none() && self.file_dialog.is_none() {
            self.shortcuts(ui);
            let drops = ui.dropped_files().to_vec();
            for path in drops {
                if path.is_dir() {
                    self.open_project(path);
                    break;
                }
                self.open_file(path, None);
                if self.prompt.is_some() {
                    break;
                }
            }
        }
        self.open_queued(ui);
        startup_mark!("ui events done");
        let pal = self.prefs.palettes[self.prefs.theme].clone();
        icons::begin_frame(ui, &pal.id);
        if let Some(parent) = parent {
            self.editor_for_frame(parent, ui.waker());
        }
        let title = self.root.as_deref().map_or_else(
            || "Kestrel — 无项目".into(),
            |root| format!("{} — Kestrel", label(root)),
        );
        ui.set_title(title);
        let overlay = self.editor_covered();
        if overlay {
            self.freeze_editor();
        }
        ui.container(Style::stack().fill().bg(pal.c("bg-canvas")))
            .children(|ui| {
                ui.container(Style::column().fill())
                    .text_size(13)
                    .disabled(overlay)
                    .children(|ui| {
                        // Qt 标题栏控件不画键盘焦点圈；编辑区及设置仍用各自的焦点样式。
                        let mut title_theme = ui.theme();
                        title_theme.ring = title_theme.ring.alpha(0.0);
                        ui.with_theme(title_theme, |ui| self.title_bar(ui, &pal));
                        rule(ui, pal.c("border-subtle"), false);
                        if self.sidebar_shown {
                            // CPUI 给分隔线两边各留 2px 拖拽热区；Qt 存的是整块侧栏宽度。
                            let mut width = self.sidebar_width - 2.0;
                            ui.resizable(&mut width)
                                .min(178)
                                .max(528)
                                .min_rest(310)
                                .first(|ui| self.sidebar(ui, &pal))
                                .second(|ui| self.center(ui, &pal));
                            if width + 2.0 != self.sidebar_width {
                                self.sidebar_width = width + 2.0;
                                self.session_changes.sidebar = true;
                                self.checkpoint();
                            }
                        } else {
                            self.center(ui, &pal);
                        }
                        rule(ui, pal.c("border-subtle"), false);
                        self.status_bar(ui, &pal);
                    });
                self.draw_overlays(ui, &pal);
            });
        // 确认卡片可以在本帧完成退出；不等下一次输入或重绘。
        if self.pending_close {
            ui.close_window();
            return;
        }
        if self.editor_covered() && self.freeze_editor() {
            ui.request_repaint();
        } else if !self.editor_covered() {
            self.editor_background = None;
        }
        startup_mark!("ui layout done");
    }

    fn editor_covered(&self) -> bool {
        self.overlay != Overlay::None || self.prompt.is_some()
    }

    /// 弹窗打开时停止焦点与原生输入，静态画面留给 CPUI 当前窗口合成。
    fn freeze_editor(&mut self) -> bool {
        let capture = self.editor_background.is_none();
        let mut image = None;
        if let Some(view) = self.active_mut().and_then(|t| t.editor.as_mut()) {
            view.focus_parent();
            if capture {
                image = view.snapshot();
            }
            view.hide();
        }
        if image.is_some() {
            self.editor_background = image;
            self.editor_background_version += 1;
            return true;
        }
        false
    }

    fn title_bar(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let width = ui.window_size().0;
        let mut action = None;
        let fg = pal.c("fg-secondary");
        let main = pal.c("fg-primary");
        let theme_font = Font::ui(11.5).weight(FontWeight::MEDIUM);
        let theme_width = ui.font_system().measure(theme_font, &pal.name) + 55.0;
        let right_width = theme_width + 198.0;
        // 与 Qt 的 12/8 外边距、12px 列距和三等份布局一致。
        let search_width = ((width - 44.0) / 3.0).clamp(260.0, 420.0);
        let search_left = (width + 4.0 - search_width) * 0.5;
        ui.container(Style::stack().w_fill().h(37).bg(pal.c("bg-chrome")))
            .children(|ui| {
                ui.container(Style::row().fill().items_center().justify_between())
                    .drag_window()
                    .children(|ui| {
                        ui.container(Style::row().items_center().pl(12).gap(6))
                            .children(|ui| {
                                ui.container(
                                    Style::stack().w(22).h(22).rounded(4).bg(pal.c("accent-bg")),
                                )
                                .children(|ui| {
                                    ui.container(
                                        Style::row().fill().items_center().justify_center(),
                                    )
                                    .children(|ui| {
                                        icons::draw(ui, "arrow-up-right", pal.c("accent-fg"), 11)
                                    });
                                });
                                let project = self
                                    .root
                                    .as_deref()
                                    .map(label)
                                    .unwrap_or_else(|| "Kestrel".into());
                                let project_width = (ui
                                    .font_system()
                                    .measure(Font::ui(12.5).weight(FontWeight::MEDIUM), &project)
                                    + 39.0)
                                    .min((search_left - 52.0).clamp(72.0, 240.0));
                                ui.container(Style::stack().w(project_width).h(26).rounded(5))
                                    .hover(|s| s.bg(pal.c("ghost-hover")))
                                    .children(|ui| {
                                        ui.container(
                                            Style::row().fill().px(8).gap(6).items_center(),
                                        )
                                        .children(|ui| {
                                            ui.text(&project)
                                                .text_size(12.5)
                                                .font_medium()
                                                .text_color(main)
                                                .truncate();
                                            icons::draw(ui, "chevron-down", pal.c("fg-muted"), 11);
                                        });
                                        if action_region(ui, &project, "打开文件夹切换工作区")
                                        {
                                            action = Some(Cmd::Folder);
                                        }
                                    });
                            });
                        ui.container(Style::row().items_center().pr(8).gap(3))
                            .children(|ui| {
                                if title_tool(
                                    ui,
                                    pal,
                                    "收起 / 展开侧边栏",
                                    "panel-left",
                                    self.sidebar_shown,
                                ) {
                                    action = Some(Cmd::Sidebar);
                                }
                                if title_tool(
                                    ui,
                                    pal,
                                    "显示 / 隐藏终端",
                                    "panel-bottom",
                                    self.drawer == Some(Drawer::Term),
                                ) {
                                    action = Some(Cmd::Terminal);
                                }
                                ui.key("theme-menu", |ui| {
                                    ui.container(
                                        Style::stack()
                                            .w(theme_width)
                                            .h(24)
                                            .rounded(5)
                                            .border(
                                                1,
                                                pal.c(if self.overlay == Overlay::Theme {
                                                    "border-strong"
                                                } else {
                                                    "border-default"
                                                }),
                                            )
                                            .bg(pal.c(if self.overlay == Overlay::Theme {
                                                "ghost-hover"
                                            } else {
                                                "bg-canvas"
                                            })),
                                    )
                                    .hover(|s| {
                                        s.border(1, pal.c("border-strong")).bg(pal.c("ghost-hover"))
                                    })
                                    .children(|ui| {
                                        ui.container(
                                            Style::row().fill().pl(9).pr(8).gap(6).items_center(),
                                        )
                                        .children(|ui| {
                                            theme_dot(ui, pal);
                                            ui.text(&pal.name)
                                                .text_size(11.5)
                                                .font_medium()
                                                .text_color(fg)
                                                .truncate();
                                            icons::draw(ui, "chevron-down", pal.c("fg-muted"), 11);
                                        });
                                        let hit = action_hit(ui, &pal.name, "切换编辑器主题");
                                        self.theme_anchor = hit.rect();
                                        if hit.clicked()
                                            || ui.key_pressed_on(&hit, Key::Enter)
                                            || ui.key_pressed_on(&hit, Key::Space)
                                        {
                                            self.show_overlay(Overlay::Theme);
                                        }
                                    });
                                });
                                if title_tool(
                                    ui,
                                    pal,
                                    "切换亮色 / 深色",
                                    if pal.dark { "sun" } else { "moon" },
                                    false,
                                ) {
                                    action = Some(Cmd::ThemeMode);
                                }
                                ui.container(
                                    Style::row().w(1).h(14).mx(3).bg(pal.c("border-subtle")),
                                )
                                .children(|_| {});
                                ui.container(Style::row().items_center().gap(3))
                                    .children(|ui| {
                                        if ui
                                            .button("最小化")
                                            .small()
                                            .ghost()
                                            .w(28)
                                            .icon(&icons::bitmap("minus", fg, 11))
                                            .icon_only()
                                            .tooltip("最小化")
                                            .clicked()
                                        {
                                            ui.minimize_window();
                                        }
                                        let max = ui.window_maximized();
                                        let square = icons::bitmap(
                                            if max { "copy" } else { "square" },
                                            fg,
                                            10,
                                        );
                                        if ui
                                            .button(if max { "还原" } else { "最大化" })
                                            .small()
                                            .ghost()
                                            .w(28)
                                            .icon(&square)
                                            .icon_only()
                                            .tooltip(if max { "还原" } else { "最大化" })
                                            .maximize_button()
                                            .clicked()
                                        {
                                            ui.set_window_maximized(!max);
                                        }
                                        ui.container(Style::stack().w(28).h(26).rounded(4))
                                            .hover(|s| s.bg(Color::hex(0xdc2626)))
                                            .children(|ui| {
                                                ui.container(
                                                    Style::row()
                                                        .fill()
                                                        .items_center()
                                                        .justify_center(),
                                                )
                                                .children(|ui| icons::draw(ui, "x", fg, 13));
                                                if action_region(ui, "关闭窗口", "关闭窗口")
                                                {
                                                    ui.request_close();
                                                }
                                            });
                                    });
                            });
                    });
                // 窄窗时先避免覆盖右侧系统按钮。
                let search_width =
                    search_width.min((width - right_width - search_left - 12.0).max(92.0));
                let search = ui
                    .container(
                        Style::stack()
                            .absolute()
                            .left(search_left)
                            .top(6.0)
                            .w(search_width)
                            .h(26)
                            .rounded(5)
                            .border(1, pal.c("border-default"))
                            .bg(pal.c("bg-canvas")),
                    )
                    .hover(|s| s.border(1, pal.c("border-strong")).bg(pal.c("ghost-hover")))
                    .children(|ui| {
                        ui.container(Style::row().fill().pl(9).pr(7).items_center().gap(7))
                            .children(|ui| {
                                icons::draw(ui, "search", pal.c("fg-muted"), 11);
                                ui.text(if search_width > 190.0 {
                                    "搜索文件、命令…"
                                } else {
                                    "搜索…"
                                })
                                .text_size(12)
                                .muted()
                                .w_fill()
                                .truncate();
                                if search_width > 240.0 {
                                    let binding =
                                        commands::entry(Cmd::Palette).binding(&self.prefs.values);
                                    key_chip(ui, pal, &binding.replace('+', " "));
                                }
                            });
                        action_region(ui, "搜索文件、命令", "命令面板")
                    });
                if search {
                    action = Some(Cmd::Palette);
                }
            });
        if let Some(action) = action {
            self.execute(ui, action);
        }
    }

    fn center(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        if self.drawer.is_some() {
            let mut height = self.drawer_height;
            ui.container(Style::column().fill()).children(|ui| {
                ui.resizable(&mut height)
                    .vertical()
                    .size_second()
                    .min(109)
                    .min_rest(205)
                    .first(|ui| self.edit_area(ui, pal))
                    .second(|ui| self.drawer(ui, pal));
            });
            if height != self.drawer_height {
                self.drawer_height = height;
                self.session_changes.drawer = true;
                self.checkpoint();
            }
        } else {
            self.edit_area(ui, pal);
        }
    }

    fn edit_area(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        ui.container(
            Style::column()
                .fill()
                .bg(pal.c("bg-canvas"))
                .overflow_hidden(),
        )
        .children(|ui| {
            if self.tabs.is_empty() {
                self.welcome(ui, pal);
                return;
            }
            self.tab_bar(ui, pal);
            let Some(tab) = self.active() else {
                return;
            };
            let crumbs = tab
                .path
                .strip_prefix(self.root.as_deref().unwrap_or(Path::new("")))
                .unwrap_or(&tab.path);
            let crumbs = path_text(crumbs);
            let external = tab.external;
            let id = tab.id;
            ui.container(
                Style::row()
                    .h(27)
                    .w_fill()
                    .px(14)
                    .gap(5)
                    .items_center()
                    .overflow_hidden(),
            )
            .children(|ui| {
                // Qt 为每级目录绘制独立的 11px 图标，末级正文使用 Medium 字重。
                let mut segments = crumbs.split('/').filter(|s| !s.is_empty()).peekable();
                while let Some(segment) = segments.next() {
                    let current = segments.peek().is_none();
                    ui.text(segment)
                        .text_size(11.5)
                        .when(current, |text| text.font_medium())
                        .text_color(pal.c(if current { "fg-primary" } else { "fg-muted" }))
                        .truncate();
                    if !current {
                        icons::draw(ui, "chevron-right", pal.c("fg-muted"), 11);
                    }
                }
            });
            rule(ui, pal.c("border-subtle"), false);
            if external {
                ui.container(
                    Style::row()
                        .items_center()
                        .w_fill()
                        .px(12)
                        .gap(8)
                        .h(34)
                        .bg(pal.c("status-modified-bg")),
                )
                .children(|ui| {
                    ui.icon(Icon::Warning)
                        .size(14)
                        .text_color(pal.c("status-modified"));
                    ui.text("磁盘上的文件已改变").truncate();
                    ui.spacer();
                    if ui.button("重新加载").small().clicked() {
                        self.switch(Switch::Reload(id));
                    }
                    if ui.button("保留我的版本").small().ghost().clicked() {
                        self.keep_mine();
                    }
                });
            }
            let mut area = cpui::Rect::new(0.0, 0.0, 0.0, 0.0);
            let can_show = !self.editor_covered();
            let mut toast = None;
            let mut find = None;
            let mut layout = None;
            ui.container(Style::stack().fill().overflow_hidden())
                .children(|ui| {
                    area = ui
                        .key("native-code-viewport", |ui| {
                            ui.custom_area(0, Sizing::FILL, Sizing::FILL)
                                .revision(self.editor_background_version)
                                .aria_label("编辑器")
                                .response()
                        })
                        .rect();
                    if area.w > scrollbar::WIDTH && area.h > scrollbar::WIDTH {
                        layout = self.active().and_then(|tab| {
                            tab.editor
                                .as_ref()
                                .map(|view| view.layout(area, ui.scale_factor()))
                        });
                        if let Some(bounds) = &layout {
                            let vertical = ui.key("editor-vertical-scroll", |ui| {
                                self.editor_scroll[0].draw(
                                    ui,
                                    pal,
                                    false,
                                    bounds.viewport.h,
                                    bounds.vertical,
                                )
                            });
                            let horizontal = ui.key("editor-horizontal-scroll", |ui| {
                                self.editor_scroll[1].draw(
                                    ui,
                                    pal,
                                    true,
                                    bounds.viewport.w,
                                    bounds.horizontal,
                                )
                            });
                            if can_show
                                && let Some(view) =
                                    self.active().and_then(|tab| tab.editor.as_ref())
                            {
                                if let Some(offset) = vertical {
                                    view.scroll_to(false, offset);
                                }
                                if let Some(offset) = horizontal {
                                    view.scroll_to(true, offset);
                                }
                            }
                        }
                    }
                    // 设置、命令面板只遮住自己的卡片；背景仍保留原有提示与滚动条。
                    toast = self.draw_lsp_toast(ui, pal, area);
                    if self.find.shown && area.w > 0.0 {
                        find = self.find_bar(ui, pal, area.w, can_show);
                    }
                });
            let mut focus = self.focus_editor;
            if can_show && let Some(view) = self.active_mut().and_then(|t| t.editor.as_mut()) {
                if let Some(layout) = layout {
                    view.arrange(layout.viewport, ui.scale_factor());
                    startup_mark!("editor viewport shown");
                    view.cut_out_popups([toast, find], ui.scale_factor());
                    if focus && ui.window_focused() {
                        ui.clear_focus();
                        view.focus();
                        focus = false;
                    }
                } else {
                    ui.request_repaint();
                }
            }
            self.focus_editor = focus;
        });
    }

    fn tab_bar(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let (next, close, moved) = tab_strip(ui, pal, &self.tabs, self.active);
        if let Some((source, target, after)) = moved {
            self.move_tab(source, target, after);
        }
        if let Some(id) = next {
            self.activate(id, None);
        }
        if let Some(id) = close {
            self.switch(Switch::Close(id));
        }
    }
}

/// 标签条只返回界面动作；文档生命周期仍由工作台管理。
type TabActions = (Option<u64>, Option<u64>, Option<(u64, u64, bool)>);

fn tab_strip(
    ui: &mut Ui<'_>,
    pal: &Palette,
    tabs: &[crate::workbench::OpenTab],
    active_tab: Option<u64>,
) -> TabActions {
    const ARROW_WIDTH: f32 = 23.0;
    let mut next = None;
    let mut close = None;
    let mut moved = None;
    let mut scroll_buttons = ui.local_mut("tab-strip-overflow", || false, |value| *value);
    let mut active_body = None;
    ui.container(
        Style::stack()
            .w_fill()
            .h(36)
            .bg(pal.c("tab-inactive-bg"))
            .overflow_hidden(),
    )
    .children(|ui| {
        ui.container(
            Style::row()
                .absolute()
                .bottom(0)
                .h(1)
                .w_fill()
                .bg(pal.c("border-subtle")),
        )
        .children(|_| {});
        ui.container(Style::row().fill()).children(|ui| {
            let (_, strip) = ui
                .scroll()
                .style(Style::row().w_fill().h_fill())
                .scrollbar(cpui::Scrollbar::Never)
                .children_with_response(|ui| {
                    for tab in tabs {
                        let active = active_tab == Some(tab.id);
                        let mut title = label(&tab.path);
                        if tab.deleted {
                            title.push_str(" · 已删除");
                        } else if tab.editor.as_ref().is_some_and(|ed| ed.readonly()) {
                            title.push_str(" · 只读");
                        }
                        let width = (65.0
                            + ui.font_system()
                                .measure(Font::ui(13.0).weight(FontWeight::MEDIUM), &title))
                        .clamp(92.0, 220.0);
                        let (icon, tone) = icons::file(&tab.path);
                        let tone = if tab.deleted { "status-error" } else { tone };
                        ui.key(tab.id, |ui| {
                            let group = ui
                                .container(Style::stack().h_fill().w(width - 1.0).bg(pal.c(
                                    if active {
                                        "tab-active-bg"
                                    } else {
                                        "tab-inactive-bg"
                                    },
                                )))
                                .hover(|s| s.when(!active, |s| s.bg(pal.c("ghost-hover"))));
                            group.children(|ui| {
                                let (_, body) = ui
                                    .container(
                                        Style::row().fill().pl(12).pr(8).gap(6).items_center(),
                                    )
                                    .children_with_response(|ui| {
                                        let label_hovered = ui
                                            .container(Style::stack().w_fill().h_fill())
                                            .children(|ui| {
                                                // 图标放在命中画布下方，点图标和点标题触发同一个标签动作。
                                                ui.container(
                                                    Style::row()
                                                        .absolute()
                                                        .left(0)
                                                        .top(0)
                                                        .bottom(0)
                                                        .items_center(),
                                                )
                                                .children(|ui| {
                                                    icons::draw(ui, icon, pal.c(tone), 14)
                                                });
                                                let hit = ui
                                                    .canvas(Sizing::FILL, Sizing::FILL)
                                                    .keys(&[Key::Enter, Key::Space])
                                                    .aria_role(cpui::accesskit::Role::Tab)
                                                    .aria_label(&title)
                                                    .paint(|_| {});
                                                if ui.drag_source(&hit, || TabDrag(tab.id))
                                                    && !active
                                                {
                                                    next = Some(tab.id);
                                                }
                                                ui.container(
                                                    Style::row().fill().pl(21).items_center(),
                                                )
                                                .children(|ui| {
                                                    ui.text(&title)
                                                        .text_size(12.5)
                                                        .w_fill()
                                                        .truncate()
                                                        .when(active, |text| text.font_medium())
                                                        .text_color(pal.c(if tab.deleted {
                                                            "status-error"
                                                        } else if active || hit.hovered() {
                                                            "fg-primary"
                                                        } else {
                                                            "fg-secondary"
                                                        }));
                                                });
                                                if hit.clicked()
                                                    || ui.key_pressed_on(&hit, Key::Enter)
                                                    || ui.key_pressed_on(&hit, Key::Space)
                                                {
                                                    next = Some(tab.id);
                                                }
                                                if hit.middle_clicked() {
                                                    close = Some(tab.id);
                                                }
                                                hit.hovered()
                                            });
                                        let button = ui
                                            .container(Style::stack().w(18).h(18).rounded(4))
                                            .hover(|s| s.bg(pal.c("ghost-active")));
                                        button.children(|ui| {
                                            let hit = ui
                                                .canvas(18, 18)
                                                .keys(&[Key::Enter, Key::Space])
                                                .aria_role(cpui::accesskit::Role::Button)
                                                .aria_label("关闭标签")
                                                .paint(|p| {
                                                    let hovered = p.response().hovered();
                                                    if tab.edited() && !hovered {
                                                        p.rounded(
                                                            cpui::Rect::new(6.0, 6.0, 6.0, 6.0),
                                                            3.0,
                                                            pal.c("status-modified"),
                                                        );
                                                    } else if label_hovered || hovered {
                                                        let color = pal.c(if hovered {
                                                            "fg-primary"
                                                        } else {
                                                            "icon-secondary"
                                                        });
                                                        // 与 12px Lucide x 的线段一致；绘制和点击共用画布。
                                                        p.line(
                                                            (6.0, 6.0),
                                                            (12.0, 12.0),
                                                            1.0,
                                                            color,
                                                        );
                                                        p.line(
                                                            (12.0, 6.0),
                                                            (6.0, 12.0),
                                                            1.0,
                                                            color,
                                                        );
                                                    }
                                                });
                                            ui.tooltip(&hit, "关闭标签（Ctrl+W）");
                                            if hit.clicked()
                                                || hit.middle_clicked()
                                                || ui.key_pressed_on(&hit, Key::Enter)
                                                || ui.key_pressed_on(&hit, Key::Space)
                                            {
                                                close = Some(tab.id);
                                            }
                                        });
                                    });
                                if active {
                                    active_body = Some(body);
                                }
                                let mut target = ui.drop_target::<TabDrag>(&body);
                                if let Some((x, _)) = target.pointer_relative() {
                                    if let Some(TabDrag(source)) = target.drop() {
                                        if source != tab.id {
                                            moved = Some((source, tab.id, x >= 0.5));
                                        }
                                    } else if target
                                        .payload()
                                        .is_some_and(|source| source.0 != tab.id)
                                    {
                                        // 只画插入位置，拖动时不用另一个浮层遮住标签。
                                        let line = Style::row()
                                            .absolute()
                                            .top(0)
                                            .w(2)
                                            .h_fill()
                                            .bg(pal.c("fg-primary"));
                                        ui.container(if x < 0.5 {
                                            line.left(0)
                                        } else {
                                            line.right(0)
                                        })
                                        .children(|_| {});
                                    }
                                }
                                let edge = if active {
                                    Style::row().top(0).h(1.5).bg(pal.c("fg-primary"))
                                } else {
                                    Style::row().bottom(0).h(1).bg(pal.c("border-subtle"))
                                };
                                ui.container(edge.absolute().w_fill()).children(|_| {});
                            });
                            rule(ui, pal.c("border-subtle"), true);
                        });
                    }
                });
            if let Some(metrics) = ui.scroll_metrics(&strip) {
                let layout = (active_tab, metrics.viewport);
                let previous = ui.local_mut(
                    "tab-strip-layout",
                    || (None, 0.0),
                    |value| std::mem::replace(value, layout),
                );
                // 箭头出现或窗格缩窄时，活动标签连同关闭按钮一起留在视口里。
                if previous != layout
                    && let Some(body) = active_body
                {
                    ui.scroll_into_view(&body);
                }
                // 加回按钮宽度计算是否仍需按钮，避免内容刚好放得下时闪烁。
                let full_width = metrics.viewport
                    + if scroll_buttons {
                        ARROW_WIDTH * 2.0
                    } else {
                        0.0
                    };
                let overflow = metrics.extent > full_width + 0.5;
                if scroll_buttons {
                    for (label, icon, step, disabled) in [
                        (
                            "向左滚动标签",
                            Icon::ChevronLeft,
                            -160.0,
                            metrics.offset <= 0.5,
                        ),
                        (
                            "向右滚动标签",
                            Icon::ChevronRight,
                            160.0,
                            metrics.offset + 0.5 >= metrics.max_offset(),
                        ),
                    ] {
                        // 使用固定的视口预留宽度，不让工具包的图标按钮扩大滚动范围。
                        let mut clicked = false;
                        ui.container(Style::row().size(ARROW_WIDTH, 36))
                            .disabled(disabled)
                            .children(|ui| {
                                let hit = ui
                                    .canvas(Sizing::FILL, Sizing::FILL)
                                    .keys(&[Key::Enter, Key::Space])
                                    .aria_role(cpui::accesskit::Role::Button)
                                    .aria_label(label)
                                    .paint(|p| {
                                        let (w, h) = p.size();
                                        if p.response().hovered() {
                                            p.rect(
                                                cpui::Rect::new(0.0, 0.0, w, h),
                                                pal.c("ghost-hover"),
                                            );
                                        }
                                        p.icon(
                                            icon,
                                            cpui::Rect::new(
                                                (w - 13.0) / 2.0,
                                                (h - 13.0) / 2.0,
                                                13.0,
                                                13.0,
                                            ),
                                            pal.c(if disabled {
                                                "fg-muted"
                                            } else {
                                                "icon-secondary"
                                            }),
                                        );
                                    });
                                ui.tooltip(&hit, label);
                                clicked = hit.clicked()
                                    || ui.key_pressed_on(&hit, Key::Enter)
                                    || ui.key_pressed_on(&hit, Key::Space);
                            });
                        if clicked {
                            ui.set_scroll_offset(&strip, metrics.offset + step);
                        }
                    }
                }
                if overflow != scroll_buttons {
                    scroll_buttons = overflow;
                    ui.request_repaint();
                }
            }
        });
    });
    ui.local_mut(
        "tab-strip-overflow",
        || false,
        |value| *value = scroll_buttons,
    );
    (next, close, moved)
}

impl Workbench {
    fn welcome(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut action = None;
        let mut open = None;
        let mut new = None;
        let mut forget = None;
        let space = ui.window_size().0
            - if self.sidebar_shown {
                self.sidebar_width
            } else {
                0.0
            };
        let narrow = space < 655.0;
        let command_width = if narrow {
            (space - 44.0).clamp(230.0, 360.0)
        } else {
            360.0
        };
        let recents: Vec<_> = self
            .session
            .recent
            .iter()
            .filter(|p| Some(*p) != self.root.as_ref())
            .take(8)
            .collect();
        ui.scroll()
            .style(Style::column().fill().px(24).py(24).items_center())
            .children(|ui| {
                let height = if narrow {
                    470.0
                } else {
                    304.0 + recents.len() as f32 * 32.0
                };
                let top = ((ui.window_size().1 - 64.0 - height) * 0.5 - 24.0).max(0.0);
                ui.container(Style::column().h(top)).children(|_| {});
                ui.container(
                    (if narrow {
                        Style::column()
                    } else {
                        Style::row()
                    })
                    .items_center()
                    .gap(if narrow { 20 } else { 36 }),
                )
                .children(|ui| {
                    ui.container(
                        Style::column()
                            .w(if narrow { command_width } else { 144.0 })
                            .gap(8),
                    )
                    .children(|ui| {
                        ui.container(
                            Style::row()
                                .size(56, 56)
                                .center()
                                .rounded(8)
                                .bg(pal.c("accent-bg")),
                        )
                        .children(|ui| {
                            icons::draw(ui, "arrow-up-right", pal.c("accent-fg"), 28);
                        });
                        ui.container(Style::row().items_center().pt(4).gap(8))
                            .children(|ui| {
                                ui.text("Kestrel").font_semibold().text_size(20);
                                ui.container(
                                    Style::row()
                                        .h(20)
                                        .px(8)
                                        .rounded(4)
                                        .items_center()
                                        .border(1, pal.c("border-subtle"))
                                        .bg(pal.c("bg-subtle")),
                                )
                                .children(|ui| {
                                    ui.text(concat!("v", env!("CARGO_PKG_VERSION")))
                                        .mono()
                                        .text_size(10.5)
                                        .text_color(pal.c("fg-muted"));
                                });
                            });
                        ui.text("轻量级原生代码编辑器")
                            .text_size(12)
                            .text_color(pal.c("fg-muted"));
                        ui.container(Style::row().pt(8)).children(|ui| {
                            if ui
                                .button("打开文件夹")
                                .primary()
                                .icon(&icons::bitmap("folder", pal.c("accent-fg"), 14))
                                .w(144)
                                .clicked()
                            {
                                action = Some(Cmd::Folder);
                            }
                        });
                    });
                    if !narrow {
                        ui.container(Style::column().w(1).h(height).bg(pal.c("border-subtle")))
                            .children(|_| {});
                    }
                    ui.container(Style::column().w(command_width).gap(2))
                        .children(|ui| {
                            if !recents.is_empty() {
                                ui.text("最近项目").text_size(11).font_semibold().muted();
                            }
                            for path in recents {
                                ui.key(path, |ui| {
                                    ui.container(Style::row().w_fill().items_center().gap(4))
                                        .children(|ui| {
                                            let name = label(path);
                                            let detail = path_text(path);
                                            let visible = self.recent_dirs.contains(path);
                                            // 文字只在列内省略，不参与行宽和右侧操作列的计算。
                                            let clicked = ui
                                                .container(Style::stack().w_fill().h(28).rounded(4))
                                                .hover(|s| s.bg(pal.c("ghost-hover")))
                                                .children(|ui| {
                                                    ui.container(
                                                        Style::row()
                                                            .fill()
                                                            .items_center()
                                                            .px(8)
                                                            .gap(8),
                                                    )
                                                    .children(|ui| {
                                                        icons::draw(
                                                            ui,
                                                            "folder",
                                                            pal.c("icon-secondary"),
                                                            14,
                                                        );
                                                        ui.text(&name)
                                                            .w(command_width * 0.42)
                                                            .text_size(12.5)
                                                            .truncate();
                                                        ui.text(&detail)
                                                            .w_fill()
                                                            .text_size(11)
                                                            .text_color(pal.c("fg-muted"))
                                                            .truncate();
                                                    });
                                                    action_region(ui, &name, &detail)
                                                });
                                            if clicked {
                                                open = Some(path.clone());
                                            }
                                            if visible
                                                && icon_button(
                                                    ui,
                                                    Icon::ArrowUpRight,
                                                    "在新窗口中打开",
                                                )
                                                .clicked()
                                            {
                                                new = Some(path.clone());
                                            }
                                            if !visible
                                                && icon_button(ui, Icon::Close, "移除失效项目")
                                                    .clicked()
                                            {
                                                forget = Some(path.clone());
                                            }
                                        })
                                });
                            }
                            ui.text("常用命令")
                                .text_size(11)
                                .font_semibold()
                                .text_color(pal.c("fg-muted"));
                            ui.container(Style::column().h(4)).children(|_| {});
                            for (cmd, name, icon) in [
                                (Cmd::Palette, "命令面板", "search"),
                                (Cmd::Recent, "打开最近项目", "folder-open"),
                                (Cmd::Open, "打开文件", "file"),
                                (Cmd::TaskPalette, "运行任务", "terminal"),
                                (Cmd::Search, "项目搜索", "search"),
                                (Cmd::Terminal, "显示 / 隐藏终端", "panel-bottom"),
                                (Cmd::Sidebar, "收起 / 展开侧栏", "panel-left"),
                                (Cmd::ThemeNext, "轮换主题", "sun"),
                                (Cmd::Settings, "打开设置", "file-json"),
                            ] {
                                let (_, row) = ui.key(commands::entry(cmd).id, |ui| {
                                    ui.container(
                                        Style::row()
                                            .w_fill()
                                            .h(30)
                                            .px(8)
                                            .items_center()
                                            .gap(8)
                                            .rounded(4),
                                    )
                                    .hover(|s| s.bg(pal.c("ghost-hover")))
                                    .children_with_response(|ui| {
                                        icons::draw(ui, icon, pal.c("icon-secondary"), 13);
                                        ui.text(name)
                                            .text_color(pal.c("fg-secondary"))
                                            .text_size(12.5)
                                            .w_fill();
                                        let key = commands::entry(cmd).binding(&self.prefs.values);
                                        if !key.is_empty() {
                                            key_chip(ui, pal, &key.replace('+', " "));
                                        }
                                    })
                                });
                                if row.clicked() {
                                    action = Some(cmd);
                                }
                            }
                        });
                });
            });
        if let Some(action) = action {
            self.execute(ui, action);
        }
        if let Some(path) = open {
            self.open_project(path);
        }
        if let Some(path) = new {
            self.new_window(Some(path));
        }
        if let Some(path) = forget {
            self.forget_recent(path);
        }
    }

    /// 浮在编辑区右上角，不增减编辑区高度，也不遮挡卡片之外的点击。
    fn find_bar(
        &mut self,
        ui: &mut Ui<'_>,
        pal: &Palette,
        area_width: f32,
        interactive: bool,
    ) -> Option<cpui::Rect> {
        let mut refresh = false;
        let mut step = None;
        let mut replace = None;
        let mut close = false;
        let count = self.find.hits.len();
        let selection = if self.find.query.is_empty() {
            String::new()
        } else if self.find.counting() {
            "查找中…".to_owned()
        } else if count > crate::workbench::FIND_LIMIT {
            format!("共 {}+ 个", crate::workbench::FIND_LIMIT)
        } else if count == 0 {
            "无结果".to_owned()
        } else if self.find.selected == 0 {
            format!("共 {count} 个")
        } else {
            format!("第 {} / 共 {count} 个", self.find.selected)
        };
        let width = (area_width - 24.0).clamp(272.0, 480.0);
        let counter = if width < 364.0 { 48.0 } else { 78.0 };
        let input_width = width - counter - 202.0;
        let (_, card) = ui
            .container(
                Style::column()
                    .absolute()
                    .top(8)
                    .left((area_width - width - 16.0).max(8.0))
                    .w(width)
                    .p(8)
                    .gap(4)
                    .rounded(8)
                    .border(1, pal.c("border-strong"))
                    .bg(pal.c("bg-elevated")),
            )
            .children_with_response(|ui| {
                let mut theme = ui.theme();
                theme.surface = pal.c("bg-canvas");
                theme.border = pal.c("border-default");
                // Qt 的查找输入只有一像素焦点边框，不另描外圈。
                theme.accent = pal.c("border-focused");
                theme.border_strong = theme.border;
                theme.ring = theme.accent.alpha(0.0);
                ui.with_theme(theme, |ui| {
                    ui.container(Style::row().items_center().gap(4))
                        .children(|ui| {
                            let icon = if self.find.replace {
                                "chevron-down"
                            } else {
                                "chevron-right"
                            };
                            if find_tool(ui, pal, icon, "展开 / 收起替换", false) {
                                self.find.replace = !self.find.replace;
                            }
                            let input = ui.key("find-query", |ui| {
                                ui.text_input(&mut self.find.query)
                                    .small()
                                    .w(input_width)
                                    .placeholder("查找…")
                                    .aria_label("查找内容")
                                    .response()
                            });
                            if interactive && std::mem::take(&mut self.find.focus) {
                                // 查找框实际出现时再交接焦点，覆盖同帧打开文档留下的聚焦请求。
                                self.focus_editor = false;
                                if let Some(view) = self.active().and_then(|t| t.editor.as_ref()) {
                                    view.focus_parent();
                                }
                                ui.focus(&input);
                                let n = self.find.query.len();
                                ui.select_text(&input, 0..n);
                            }
                            refresh = input.changed();
                            if input.submitted() {
                                step = Some(ui.input().shift);
                            }
                            for (icon, label, value) in [
                                ("case-sensitive", "区分大小写", &mut self.find.case),
                                ("whole-word", "全词匹配", &mut self.find.word),
                                ("regex", "正则表达式", &mut self.find.regex),
                            ] {
                                if find_tool(ui, pal, icon, label, *value) {
                                    *value = !*value;
                                    refresh = true;
                                }
                            }
                            ui.container(Style::row().w(counter).justify_center())
                                .children(|ui| {
                                    ui.text(&selection)
                                        .mono()
                                        .text_size(11)
                                        .truncate()
                                        .text_color(pal.c("fg-muted"));
                                });
                            if find_tool(ui, pal, "chevron-up", "上一个匹配项", false) {
                                step = Some(true);
                            }
                            if find_tool(ui, pal, "chevron-down", "下一个匹配项", false) {
                                step = Some(false);
                            }
                            close = find_tool(ui, pal, "x", "关闭查找", false)
                                || (interactive && ui.take_key(Key::Escape));
                        });
                    if self.find.replace {
                        ui.container(Style::row().pl(26).items_center().gap(4))
                            .children(|ui| {
                                let r = ui.key("find-replacement", |ui| {
                                    ui.text_input(&mut self.find.replacement)
                                        .small()
                                        .w(input_width)
                                        .placeholder("替换为…")
                                        .aria_label("替换内容")
                                        .response()
                                });
                                if r.submitted() || find_tool(ui, pal, "replace", "替换当前", false)
                                {
                                    replace = Some(false);
                                }
                                if find_tool(ui, pal, "replace-all", "全部替换", false) {
                                    replace = Some(true);
                                }
                            });
                    }
                    if !self.find.error.is_empty() {
                        ui.text(&self.find.error)
                            .truncate()
                            .text_color(pal.c("status-error"));
                    }
                });
            });
        if close {
            self.find.shown = false;
            self.refresh_find();
            self.focus_editor = true;
            return None;
        }
        if refresh {
            self.refresh_find();
        }
        if let Some(back) = step {
            self.find_step(back);
        }
        if let Some(all) = replace {
            self.replace_find(all);
        }
        let rect = card.rect();
        (rect.w > 0.0).then_some(rect)
    }

    fn drawer(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut close = None;
        let mut term = false;
        let mut problems = false;
        let Some(current) = self.drawer else {
            return;
        };
        ui.container(
            Style::column()
                .fill()
                .bg(pal.c("bg-chrome"))
                .overflow_hidden(),
        )
        .children(|ui| {
            ui.container(Style::row().w_fill().h(31).px(9).gap(5).items_center())
                .children(|ui| {
                    term = chip(ui, "终端", current == Drawer::Term);
                    let n: usize = self.diagnostics.values().map(Vec::len).sum();
                    problems = chip(ui, &format!("诊断 {n}"), current == Drawer::Problems);
                    ui.spacer();
                    if icon_button(ui, Icon::Close, "关闭底部面板").clicked() {
                        self.drawer = None;
                        self.focus_editor = true;
                    }
                });
            rule(ui, pal.c("border-subtle"), false);
            if current == Drawer::Problems {
                self.problems(ui, pal);
            } else {
                ui.container(Style::row().w_fill().h(27).px(8).items_center().gap(5))
                    .children(|ui| {
                        let mut select = None;
                        for tab in &self.terminals.tabs {
                            ui.key(tab.id, |ui| {
                                let title = match tab.exit {
                                    _ if tab.stopped => format!("{} · 已停止", tab.label),
                                    Some(Some(code)) => format!("{} · {code}", tab.label),
                                    Some(None) => format!("{} · 已退出", tab.label),
                                    None => tab.label.clone(),
                                };
                                if chip(ui, &title, self.terminals.active == Some(tab.id)) {
                                    select = Some(tab.id);
                                }
                                if icon_button(ui, Icon::Close, "关闭终端").clicked() {
                                    close = Some(tab.id);
                                }
                            });
                        }
                        if let Some(id) = select {
                            self.terminals.show(id);
                        }
                        if icon_button(ui, Icon::Plus, "新建终端").clicked() {
                            self.shell();
                        }
                        if self.terminals.tabs.iter().any(|t| {
                            Some(t.id) == self.terminals.active
                                && t.exit.is_none()
                                && t.run.is_some()
                        }) && ui.button("停止任务").small().ghost().clicked()
                        {
                            self.execute(ui, Cmd::TaskStop);
                        }
                    });
                let services = self.services.as_ref().expect("绘制前已初始化后台服务");
                self.terminals.draw(ui, pal, &services.terminals);
            }
        });
        if let Some(id) = close
            && let Some(tab) = self.terminals.tabs.iter().find(|t| t.id == id)
        {
            if tab.run.is_some() {
                self.service().tasks.close_terminal(id);
                self.terminals.remove(id);
            } else if tab.exit.is_some() {
                self.service().terminals.close(id);
                self.terminals.remove(id);
            } else {
                self.prompt = Some(Prompt::Terminal(id));
            }
        }
        if term {
            self.drawer = Some(Drawer::Term);
            self.shell();
            self.focus_terminal();
        }
        if problems {
            self.drawer = Some(Drawer::Problems);
        }
    }

    /// 两个分支入口显示相同的忙碌原因和用户配置的按键。
    fn branch_tip(&self) -> String {
        if self.git_op.is_some() {
            return self.branch_operation.unwrap_or("Git 操作尚未结束").into();
        }
        let key = commands::entry(Cmd::GitBranches).binding(&self.prefs.values);
        if key.is_empty() {
            "切换分支…".into()
        } else {
            format!("切换分支…  {key}")
        }
    }

    fn status_bar(&mut self, ui: &mut Ui<'_>, pal: &Palette) {
        let mut action = None;
        let mut lsp = false;
        ui.container(
            Style::row()
                .w_fill()
                .h(23)
                .px(10)
                .gap(8)
                .items_center()
                .bg(pal.c("bg-chrome")),
        )
        .text_size(11)
        .children(|ui| {
            let fg = pal.c("fg-secondary");
            let sep = |ui: &mut Ui<'_>| {
                ui.text("·").text_size(11).text_color(pal.c("fg-muted"));
            };
            if self.git_status["state"] == "ready" {
                let git = ui
                    .button(strv(&self.git_status["branch"]))
                    .ghost()
                    .small()
                    .icon(&icons::bitmap("git-branch", fg, 11))
                    .disabled(self.git_op.is_some())
                    .tooltip(self.branch_tip())
                    .response();
                if git.clicked() {
                    action = Some(Cmd::GitBranches);
                }
                if let Some(added) = self.git_status["added"].as_i64() {
                    ui.text(format!("+{added}"))
                        .text_size(11)
                        .text_color(pal.c("status-added"));
                }
                if let Some(removed) = self.git_status["deleted"].as_i64() {
                    ui.text(format!("−{removed}"))
                        .text_size(11)
                        .text_color(pal.c("status-error"));
                }
                sep(ui);
            }
            let (errors, warnings) = self.diagnostic_counts;
            if ui
                .button(format!("{errors} 错误 · {warnings} 警告"))
                .ghost()
                .small()
                .icon(&icons::bitmap("triangle-alert", fg, 11))
                .clicked()
            {
                action = Some(Cmd::Problems);
            }
            sep(ui);
            let message = if self.status.is_empty() && self.active.is_none() {
                concat!("Kestrel ", env!("CARGO_PKG_VERSION"), " · core 0.1.0")
            } else {
                self.status.as_str()
            };
            ui.text(message)
                .w_fill()
                .text_size(11)
                .text_color(pal.c("fg-muted"))
                .truncate();
            if let Some(tab) = self.active()
                && let Some(view) = &tab.editor
            {
                let (line, column) = view.coordinates();
                let lang = tab.language;
                if lang != "plaintext" {
                    let status = self
                        .lsp_status
                        .get(lang)
                        .map(|v| strv(&v["state"]))
                        .unwrap_or("");
                    let (label, tone) = match status {
                        "ready" => ("已就绪", "status-added"),
                        "missing" => ("未安装", "status-error"),
                        "error" => ("错误", "status-error"),
                        "starting" => ("启动中", "status-info"),
                        _ => ("未启动", "fg-muted"),
                    };
                    let text = format!("LSP({}) {label}", language_label(lang));
                    let width = (ui.font_system().measure(Font::ui(11.0), &text) + 16.0).ceil();
                    lsp = ui
                        .container(Style::stack().w(width).h(20).rounded(4))
                        .hover(|s| s.bg(pal.c("ghost-hover")))
                        .children(|ui| {
                            ui.container(Style::row().fill().items_center().px(2).gap(5))
                                .children(|ui| {
                                    ui.container(Style::row().w(6).h(6).rounded(3).bg(pal.c(tone)))
                                        .children(|_| {});
                                    ui.text(&text).text_size(11).text_color(fg);
                                });
                            action_region(ui, &text, "语言服务状态")
                        });
                    sep(ui);
                }
                ui.container(Style::row().gap(6).items_center())
                    .children(|ui| {
                        ui.text(format!("行 {line}, 列 {column}"))
                            .mono()
                            .text_size(11)
                            .text_color(fg);
                        sep(ui);
                        ui.text(format!(
                            "{}{}",
                            tab.encoding,
                            if tab.bom { " BOM" } else { "" }
                        ))
                        .mono()
                        .text_size(11)
                        .text_color(fg);
                        sep(ui);
                        ui.text(view.eol().label())
                            .mono()
                            .text_size(11)
                            .text_color(fg);
                        sep(ui);
                        ui.text(if lang == "cpp" {
                            "cpp"
                        } else {
                            language_label(lang)
                        })
                        .text_size(11)
                        .text_color(fg);
                        if view.readonly() {
                            ui.container(
                                Style::row()
                                    .h(17)
                                    .px(4)
                                    .items_center()
                                    .rounded(4)
                                    .border(1, pal.c("border-subtle"))
                                    .bg(pal.c("status-modified-bg")),
                            )
                            .children(|ui| {
                                ui.text("只读")
                                    .text_size(10.5)
                                    .text_color(pal.c("status-modified"));
                            });
                        }
                    });
            }
        });
        if lsp {
            self.open_lsp_status();
        }
        if let Some(action) = action {
            self.execute(ui, action);
        }
    }

    fn shortcuts(&mut self, ui: &mut Ui<'_>) {
        if self.overlay != Overlay::None {
            // 输入框聚焦时只放行显式抓取，不能把搜索按键转发到编辑器。
            if self.overlay == Overlay::Branches
                && self
                    .bindings
                    .iter()
                    .any(|&(cmd, key, _)| cmd == Cmd::GitFetch && ui.shortcut_pressed(key))
            {
                self.execute(ui, Cmd::GitFetch);
            }
            return;
        }
        let terminal = self.drawer == Some(Drawer::Term) && self.terminals.is_focused();
        let editor = self
            .active()
            .and_then(|t| t.editor.as_ref())
            .is_some_and(|view| view.focused());
        let command = self.bindings.iter().find_map(|&(cmd, shortcut, _)| {
            let editing = matches!(
                cmd,
                Cmd::Definition
                    | Cmd::Implementation
                    | Cmd::CallHierarchy
                    | Cmd::References
                    | Cmd::Complete
                    | Cmd::Format
                    | Cmd::Comment
                    | Cmd::Occurrence
            );
            let terminal_blocked = matches!(
                cmd,
                Cmd::TaskPalette
                    | Cmd::Definition
                    | Cmd::Implementation
                    | Cmd::CallHierarchy
                    | Cmd::References
                    | Cmd::NavigateBack
                    | Cmd::NavigateForward
                    | Cmd::Complete
                    | Cmd::Format
                    | Cmd::Find
                    | Cmd::Replace
                    | Cmd::Comment
                    | Cmd::Occurrence
                    | Cmd::Wrap
            );
            ((!editing || editor)
                && (!terminal || !terminal_blocked)
                && ui.shortcut_pressed(shortcut))
            .then_some(cmd)
        });
        if let Some(action) = command {
            self.execute(ui, action);
        }
    }

    pub(super) fn execute(&mut self, ui: &mut Ui<'_>, cmd: Cmd) {
        match cmd {
            Cmd::Open => self.file_dialog(ui, "open", FileDialog::open_file().title("打开文件")),
            Cmd::Folder => {
                self.file_dialog(ui, "folder", FileDialog::open_folder().title("打开文件夹"))
            }
            Cmd::FolderWindow => self.file_dialog(
                ui,
                "folder-window",
                FileDialog::open_folder().title("在新窗口打开项目"),
            ),
            Cmd::NewWindow => self.new_window(None),
            Cmd::Save => self.save_active(),
            Cmd::SaveAs => {
                if self.file_dialog.is_none()
                    && let Some(tab) = self.active()
                {
                    let dialog = FileDialog::save_file()
                        .title("另存为")
                        .file_name(label(&tab.path))
                        .directory(tab.path.parent().unwrap().to_owned());
                    self.save_dialog = Some(tab.id);
                    self.show_file_dialog(ui, "save-as", dialog);
                }
            }
            Cmd::Close => {
                if let Some(id) = self.active {
                    self.switch(Switch::Close(id));
                }
            }
            Cmd::Palette => self.show_overlay(Overlay::Commands),
            Cmd::Settings => {
                self.settings_font = None;
                self.settings_shell = None;
                self.show_overlay(Overlay::Settings);
            }
            Cmd::Recent => self.show_overlay(Overlay::Recent),
            Cmd::SettingsJson => self.settings_json(),
            Cmd::Sidebar => {
                self.sidebar_shown = !self.sidebar_shown;
            }
            Cmd::Tree | Cmd::Git | Cmd::Search => {
                self.sidebar_shown = true;
                self.side = match cmd {
                    Cmd::Tree => Side::Files,
                    Cmd::Git => Side::Git,
                    _ => Side::Search,
                };
                if cmd == Cmd::Search {
                    if let Some(view) = self.active().and_then(|t| t.editor.as_ref()) {
                        view.focus_parent();
                    }
                    self.search.focus = true;
                    self.focus_editor = false;
                }
                if cmd == Cmd::Git {
                    self.refresh_git();
                }
            }
            Cmd::Terminal => {
                if self.drawer == Some(Drawer::Term) {
                    self.drawer = None;
                    self.focus_editor = true;
                } else {
                    self.drawer = Some(Drawer::Term);
                    self.shell();
                    self.focus_terminal();
                }
            }
            Cmd::Problems => {
                self.drawer = Some(Drawer::Problems);
            }
            Cmd::NextTab | Cmd::PrevTab => {
                let count = self.tabs.len();
                if let Some(index) = self.tabs.iter().position(|t| Some(t.id) == self.active) {
                    let ix = if cmd == Cmd::NextTab {
                        (index + 1) % count
                    } else {
                        (index + count - 1) % count
                    };
                    self.activate(self.tabs[ix].id, None);
                }
            }
            Cmd::Find | Cmd::Replace => {
                if let Some(view) = self.active().and_then(|t| t.editor.as_ref()) {
                    if cmd == Cmd::Find
                        && let Some(text) = view.selected_text()
                    {
                        self.find.query = text;
                    }
                    self.find.shown = true;
                    self.find.replace = cmd == Cmd::Replace;
                    self.find.focus = true;
                    self.refresh_find();
                }
            }
            Cmd::Wrap => {
                if let Some(t) = self.active_mut() {
                    t.wrap = !t.wrap;
                    if let Some(view) = &t.editor {
                        view.set_wrap(t.wrap);
                    }
                }
            }
            Cmd::Comment | Cmd::Occurrence | Cmd::Lf | Cmd::CrLf => {
                if let Some(t) = self.active()
                    && let Some(view) = &t.editor
                {
                    match cmd {
                        Cmd::Comment => view.comment(t.language),
                        Cmd::Occurrence => view.next_occurrence(),
                        Cmd::Lf => view.convert_eol(Ending::Lf),
                        Cmd::CrLf => view.convert_eol(Ending::CrLf),
                        _ => unreachable!(),
                    }
                }
            }
            Cmd::ThemeNext => self.choose_theme((self.prefs.theme + 1) % self.prefs.palettes.len()),
            Cmd::ThemeMode => {
                let dark = !self.palette().dark;
                let last = if dark {
                    &self.session.last_dark_theme
                } else {
                    &self.session.last_light_theme
                };
                let index = self
                    .prefs
                    .palettes
                    .iter()
                    .position(|p| p.dark == dark && p.id == *last)
                    .unwrap_or_else(|| self.prefs.default_theme(dark));
                self.choose_theme(index);
            }
            Cmd::ThemeImport => self.file_dialog(
                ui,
                "import",
                FileDialog::open_file()
                    .title("导入 VS Code 主题")
                    .filter("VS Code 主题", &["json", "jsonc"]),
            ),
            Cmd::GitRefresh => self.refresh_git(),
            Cmd::GitBranches => {
                self.list_branches();
            }
            Cmd::GitFetch => {
                self.fetch_branches();
            }
            Cmd::GitStage | Cmd::GitUnstage => {
                if let Some((path, staged)) = self.git_selection.clone()
                    && staged == (cmd == Cmd::GitUnstage)
                {
                    self.git_stage(&path, !staged);
                }
            }
            Cmd::GitCommit => self.git_commit(),
            Cmd::TaskPalette => {
                self.show_overlay(Overlay::Tasks);
                self.list_tasks(None);
            }
            Cmd::TaskLast | Cmd::TaskBuild => self.list_tasks(Some(cmd)),
            Cmd::TaskStop => {
                if let Some(run) = self
                    .terminals
                    .tabs
                    .iter()
                    .find(|t| {
                        Some(t.id) == self.terminals.active && t.run.is_some() && t.exit.is_none()
                    })
                    .and_then(|t| t.run)
                {
                    self.stop_task(run);
                }
            }
            Cmd::LspList => self.show_overlay(Overlay::Servers),
            Cmd::LspRestart => {
                if let Some(id) = self.active {
                    self.lsp(Lsp::Restart(self.epoch(), id));
                }
            }
            Cmd::Complete => self.lsp_request("completion", None, false),
            Cmd::Definition => self.lsp_request("definition", None, false),
            Cmd::Implementation => self.lsp_request("implementation", None, false),
            Cmd::CallHierarchy => self.lsp_request("prepareCallHierarchy", None, false),
            Cmd::References => self.lsp_request("references", None, false),
            Cmd::NavigateBack => self.navigate_history(false),
            Cmd::NavigateForward => self.navigate_history(true),
            Cmd::Format => self.lsp_request("formatting", None, false),
            Cmd::TerminalCopy => {
                if let Some(id) = self.terminals.active {
                    let copy = self.service().terminals.selection_text(id);
                    if !copy.is_empty() {
                        ui.copy_text(copy);
                    }
                }
            }
            Cmd::TerminalPaste => {
                if let Some(id) = self.terminals.active
                    && let Some(text) = ui.clipboard_text()
                {
                    self.service().terminals.paste(id, &text);
                }
            }
        }
    }

    fn file_dialog(&mut self, ui: &mut Ui<'_>, key: &'static str, dialog: FileDialog) {
        let dialog = if let Some(root) = &self.root {
            dialog.directory(root.clone())
        } else {
            dialog
        };
        self.show_file_dialog(ui, key, dialog);
    }

    fn show_file_dialog(&mut self, ui: &mut Ui<'_>, key: &'static str, dialog: FileDialog) {
        if self.file_dialog.is_none() {
            self.file_dialog = Some(key);
            ui.show_file_dialog(key, dialog);
        }
    }

    fn dialog_results(&mut self, ui: &mut Ui<'_>) {
        let Some(key) = self.file_dialog else { return };
        let Some(outcome) = ui.file_dialog_outcome(key) else {
            return;
        };
        self.file_dialog = None;
        let save = self.save_dialog.take();
        match outcome {
            FileDialogOutcome::Chosen(paths) => {
                for path in paths.iter().cloned() {
                    match key {
                        "open" => self.open_file(path, None),
                        "folder" => self.open_project(path),
                        "folder-window" => self.new_window(Some(path)),
                        "save-as" => {
                            let result = self.save(save.expect("另存为已记录文档"), Some(path));
                            self.result(result);
                        }
                        "import" => {
                            let result = self.prefs.import(&path);
                            if let Some(warning) = self.result(result) {
                                self.choose_theme(self.prefs.theme);
                                if !warning.is_empty() {
                                    self.message(warning);
                                }
                            }
                        }
                        "lsp-path" => self.set_lsp_path(path),
                        _ => unreachable!(),
                    }
                }
            }
            FileDialogOutcome::Unavailable => self.message("无法打开系统文件对话框"),
            _ => {}
        }
        if key == "lsp-path" {
            self.lsp_path_language = None;
        }
    }

    fn new_window(&mut self, target: Option<PathBuf>) {
        let result = (|| -> anyhow::Result<()> {
            let mut cmd = Command::new(std::env::current_exe()?);
            cmd.creation_flags(CREATE_NO_WINDOW)
                .arg("--data-dir")
                .arg(&self.prefs.directory)
                .arg("--new-window");
            if let Some(target) = target {
                cmd.arg(target);
            }
            cmd.spawn()?;
            Ok(())
        })();
        self.result(result);
    }
}

fn language_label(lang: &str) -> &str {
    match lang {
        "python" => "Python",
        "java" => "Java",
        "go" => "Go",
        "cpp" => "C++",
        "c" => "C",
        _ => "纯文本",
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::workbench::OpenTab;
    use cpui::{
        App, Context, Offscreen,
        accesskit::{Rect, Role},
    };

    struct Strip {
        palette: Palette,
        tabs: Vec<OpenTab>,
        active: Option<u64>,
        moved: Option<(u64, u64, bool)>,
        closed: Option<u64>,
    }

    impl App for Strip {
        fn ui(&mut self, ui: &mut Ui<'_>) {
            icons::begin_frame(ui, &self.palette.id);
            let (_, close, moved) = tab_strip(ui, &self.palette, &self.tabs, self.active);
            // 同一帧可以多次布局；动作只在产生它的那一轮出现。
            self.moved = self.moved.or(moved);
            self.closed = self.closed.or(close);
        }
    }

    fn control(ctx: &Context, role: Role, label: &str) -> Option<Rect> {
        ctx.accessibility().nodes.into_iter().find_map(|(_, node)| {
            (node.role() == role && node.label() == Some(label))
                .then(|| node.bounds())
                .flatten()
        })
    }

    #[test]
    fn tab_strip_drops_after_target_and_reveals_overflowed_tabs() {
        let palette = Palette::compile(
            "shadcn-zinc".into(),
            include_str!("../../app/resources/themes/shadcn-zinc.json"),
        )
        .unwrap();
        let tab = |id| OpenTab::new(id, PathBuf::from(format!("{id}.txt")), 0, false);
        let mut ctx = Context::new(palette.native_theme());
        let mut canvas = Offscreen::new(460.0, 90.0, 1.0).unwrap();
        let mut strip = Strip {
            palette,
            tabs: (1..=3).map(tab).collect(),
            active: Some(1),
            moved: None,
            closed: None,
        };
        ctx.frame(&mut canvas, &mut strip);
        let anchor = |ctx: &Context, role, label, ratio| {
            let r = control(ctx, role, label).unwrap();
            (
                (r.x0 + (r.x1 - r.x0) * ratio) as f32,
                ((r.y0 + r.y1) * 0.5) as f32,
            )
        };
        assert!(control(&ctx, Role::Button, "向右滚动标签").is_none());
        // 图标和文件名属于同一个拖动区域。
        ctx.input.pointer = Some(anchor(&ctx, Role::Tab, "1.txt", 0.12));
        ctx.input.pressed = true;
        ctx.input.down = true;
        ctx.frame(&mut canvas, &mut strip);
        ctx.input.pointer = Some(anchor(&ctx, Role::Tab, "3.txt", 0.85));
        ctx.frame(&mut canvas, &mut strip);
        ctx.input.released = true;
        ctx.input.down = false;
        ctx.frame(&mut canvas, &mut strip);
        assert_eq!(strip.moved, Some((1, 3, true)));
        assert!(strip.closed.is_none(), "重排不能关闭标签");

        // 当标签超宽时只显示 Qt 式翻动按钮，选中的末尾标签应自动滚入视口。
        strip.tabs.extend((4..=10).map(tab));
        strip.active = Some(10);
        ctx.input.pointer = None;
        for _ in 0..4 {
            ctx.frame(&mut canvas, &mut strip);
        }
        let left = control(&ctx, Role::Button, "向左滚动标签").unwrap();
        let last = control(&ctx, Role::Tab, "10.txt").expect("活动标签未进入视口");
        assert!(
            last.x1 + 26.0 <= left.x0 + 1.0,
            "活动标签和关闭操作被右侧箭头裁掉：{last:?}，{left:?}"
        );
        let before = control(&ctx, Role::Tab, "8.txt").unwrap();
        let mut click = |ctx: &mut Context, strip: &mut Strip, label| {
            ctx.input.pointer = Some(anchor(ctx, Role::Button, label, 0.5));
            (ctx.input.pressed, ctx.input.down) = (true, true);
            ctx.frame(&mut canvas, strip);
            (ctx.input.released, ctx.input.down) = (true, false);
            ctx.frame(&mut canvas, strip);
        };
        click(&mut ctx, &mut strip, "向左滚动标签");
        let after_left = control(&ctx, Role::Tab, "8.txt").unwrap();
        assert!(
            after_left.x0 > before.x0,
            "左按钮未滚动：{before:?} → {after_left:?}"
        );
        click(&mut ctx, &mut strip, "向右滚动标签");
        let after_right = control(&ctx, Role::Tab, "8.txt").unwrap();
        assert_eq!(after_right, before, "右按钮未恢复原位置");
        let last = control(&ctx, Role::Tab, "10.txt").unwrap();
        ctx.input.pointer = Some((last.x1 as f32 + 15.0, 18.0));
        ctx.frame(&mut canvas, &mut strip);
        (ctx.input.pressed, ctx.input.down) = (true, true);
        ctx.frame(&mut canvas, &mut strip);
        (ctx.input.released, ctx.input.down) = (true, false);
        ctx.frame(&mut canvas, &mut strip);
        assert_eq!(strip.closed, Some(10), "关闭图标必须点到活动标签");
    }
}
