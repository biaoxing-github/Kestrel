//! 项目搜索结果与真实 PTY 视图。可见列表和终端画布只声明当前屏幕的内容。
use crate::{preferences::Palette, workbench::Jump};
use cpui::{Color, Font, FontWeight, Key, KeyCode, Rect, Response, Sizing, Ui};
use kestrel_core::{
    search::{FileHits, Stats},
    term::{Frame, Terminals},
};
use std::{collections::HashSet, path::PathBuf};

#[derive(Default)]
pub(crate) struct SearchPanel {
    pub query: String,
    pub include: String,
    pub exclude: String,
    pub case: bool,
    pub word: bool,
    pub regex: bool,
    pub filters: bool,
    pub focus: bool,
    pub busy: bool,
    pub stats: Option<Stats>,
    pub error: String,
    pub files: Vec<FileHits>,
    pub collapsed: HashSet<String>,
    pub visible: Vec<(usize, Option<usize>)>,
}

impl SearchPanel {
    pub fn clear(&mut self) {
        *self = Self::default();
    }
    pub fn reindex(&mut self) {
        self.visible.clear();
        for (file, hits) in self.files.iter().enumerate() {
            self.visible.push((file, None));
            if !self.collapsed.contains(&hits.path) {
                self.visible
                    .extend((0..hits.hits.len()).map(|hit| (file, Some(hit))));
            }
        }
    }

    /// 搜索引擎返回文件内 UTF-8 列和预览内 UTF-16 范围。
    pub fn jump(&self, file: usize, hit: usize) -> (PathBuf, Jump) {
        let entry = &self.files[file];
        let hit = &entry.hits[hit];
        let length = hit
            .ranges
            .first()
            .and_then(|&[lo, hi]| {
                let begin = crate::document::utf16_byte_offset(&hit.text, lo)?;
                let end = crate::document::utf16_byte_offset(&hit.text, hi)?;
                Some(end - begin)
            })
            .unwrap_or(0);
        (
            PathBuf::from(&entry.path),
            Jump {
                line: hit.line.saturating_sub(1) as usize,
                column: hit.col,
                length,
                utf8: true,
                travel: None,
            },
        )
    }
}

pub(crate) struct TerminalTab {
    pub id: u64,
    pub run: Option<u64>,
    pub label: String,
    pub exit: Option<Option<i32>>,
    pub stopped: bool,
}

pub(crate) struct TerminalPanel {
    pub tabs: Vec<TerminalTab>,
    pub active: Option<u64>,
    pub grid: (u16, u16),
    pub focus: bool,
    pub refresh: bool,
    frame: Option<Frame>,
    selection: bool,
    focused: bool,
}

impl Default for TerminalPanel {
    fn default() -> Self {
        Self {
            tabs: Vec::new(),
            active: None,
            grid: (80, 24),
            focus: false,
            refresh: false,
            frame: None,
            selection: false,
            focused: false,
        }
    }
}

impl TerminalPanel {
    pub fn is_focused(&self) -> bool {
        self.focused
    }
    pub fn add(&mut self, id: u64, run: Option<u64>, label: String) {
        if !self.tabs.iter().any(|t| t.id == id) {
            self.tabs.push(TerminalTab {
                id,
                run,
                label,
                exit: None,
                stopped: false,
            });
        }
        self.show(id);
    }

    pub fn show(&mut self, id: u64) {
        self.active = Some(id);
        self.refresh = true;
        self.focus = true;
        self.selection = false;
    }

    pub fn remove(&mut self, id: u64) {
        self.tabs.retain(|tab| tab.id != id);
        if self.active == Some(id) {
            self.active = self.tabs.last().map(|tab| tab.id);
            self.refresh = true;
            self.selection = false;
            self.focus = self.active.is_some();
        }
    }

    pub fn draw(&mut self, ui: &mut Ui<'_>, pal: &Palette, terminals: &Terminals) {
        let Some(id) = self.active else {
            ui.text("没有打开的终端").muted();
            return;
        };
        let live = self.tabs.iter().any(|t| t.id == id && t.exit.is_none());
        let font = Font::mono(13.0);
        let metrics = ui.font_system().metrics(font);
        let width = metrics.cell.max(1.0);
        let height = (metrics.ascent + metrics.descent).ceil().max(18.0);
        if self.refresh {
            self.frame = terminals.frame(id);
            self.refresh = false;
        }
        let hit = ui.key("terminal-grid", |ui| {
            ui.canvas(Sizing::FILL, Sizing::FILL)
                .ime()
                .keys(&[
                    Key::Escape,
                    Key::Tab,
                    Key::Insert,
                    Key::PageUp,
                    Key::PageDown,
                ])
                .aria_label("终端")
                .paint(|p| {
                    let (w, h) = p.size();
                    p.rect(Rect::new(0.0, 0.0, w, h), pal.c("term-bg"));
                    p.opaque();
                    let Some(frame) = &self.frame else {
                        return;
                    };
                    let cols = usize::from(frame.cols);
                    let bg = pal.c("term-bg");
                    for (i, cell) in frame.cells.iter().enumerate() {
                        let x = 6.0 + (i % cols) as f32 * width;
                        let y = 4.0 + (i / cols) as f32 * height;
                        if x >= w || y >= h {
                            continue;
                        }
                        let box_ = Rect::new(x, y, width, height);
                        if cell.selected {
                            p.rect(box_, pal.c("bg-selection"));
                        } else if argb(cell.bg) != bg {
                            p.rect(box_, argb(cell.bg));
                        }
                        if let Some(ch) = char::from_u32(cell.ch)
                            && ch != ' '
                            && cell.flags & (0x40 | 0x100 | 0x400) == 0
                        {
                            let face = if cell.flags & 2 != 0 {
                                font.weight(FontWeight::BOLD)
                            } else {
                                font
                            };
                            let face = if cell.flags & 4 != 0 {
                                face.italic()
                            } else {
                                face
                            };
                            p.text(face, (x, y), ch, argb(cell.fg));
                            if cell.flags & 0x7808 != 0 {
                                p.line(
                                    (x, y + height - 2.0),
                                    (x + width, y + height - 2.0),
                                    1.0,
                                    argb(cell.fg),
                                );
                            }
                        }
                    }
                    if frame.cursor_visible && live {
                        let x = 6.0 + f32::from(frame.cursor_col) * width;
                        let y = 4.0 + f32::from(frame.cursor_row) * height;
                        p.rect(Rect::new(x, y + height - 2.0, width, 2.0), pal.c("term-fg"));
                        if let Some(ime) = p.ime()
                            && !ime.preedit().is_empty()
                        {
                            let ink = ime.preedit().to_owned();
                            p.rect(
                                Rect::new(x, y, p.measure(font, &ink), height),
                                pal.c("bg-active"),
                            );
                            p.text(font, (x, y), ink, pal.c("term-fg"));
                        }
                        p.ime_caret(Rect::new(x, y, width, height));
                    }
                })
        });
        if std::mem::take(&mut self.focus) {
            ui.focus(&hit);
        }
        let rect = hit.rect();
        if rect.w > 12.0 && rect.h > 8.0 {
            let grid = (
                ((rect.w - 12.0) / width).floor().max(2.0) as u16,
                ((rect.h - 8.0) / height).floor().max(1.0) as u16,
            );
            if grid != self.grid {
                self.grid = grid;
                for tab in &self.tabs {
                    terminals.resize(tab.id, grid.0, grid.1);
                }
            }
        }
        if hit.hovered() {
            let scroll = ui.input().scroll;
            if scroll != 0.0 {
                let rows = (scroll / height).round() as i32;
                terminals.scroll(
                    id,
                    -if rows == 0 {
                        scroll.signum() as i32
                    } else {
                        rows
                    },
                );
            }
        }
        if hit.pressed() {
            self.selection = true;
            ui.grab(&hit);
        }
        if self.selection
            && (ui.input().down || hit.released() || hit.pressed())
            && let Some((x, y)) = ui.pointer()
        {
            let row = ((y - rect.y - 4.0) / height)
                .floor()
                .clamp(0.0, f32::from(self.grid.1 - 1)) as i32;
            let col = ((x - rect.x - 6.0) / width)
                .round()
                .clamp(0.0, f32::from(self.grid.0)) as u16;
            terminals.select(id, u8::from(!hit.pressed()), row, col);
        }
        if !ui.input().down {
            self.selection = false;
        }
        self.focused = hit.focused();
        if self.focused {
            self.keys(ui, &hit, id, live, terminals);
        }
    }

    fn keys(&self, ui: &mut Ui<'_>, hit: &Response, id: u64, live: bool, terminals: &Terminals) {
        let mut copied = false;
        if ui.key_pressed_on(hit, Key::Copy) {
            let value = terminals.selection_text(id);
            if !value.is_empty() {
                ui.copy_text(value);
                copied = true;
            }
        }
        if !live {
            return;
        }
        if let Some(ime) = ui.ime_on(hit) {
            if ime.pasted() {
                terminals.paste(id, ime.text());
            } else if !ime.text().is_empty() {
                terminals.input(id, ime.text().as_bytes());
            }
        }
        let mut sent = HashSet::new();
        for shortcut in &ui.input().shortcuts {
            let mods = u8::from(shortcut.mods.shift)
                | u8::from(shortcut.mods.alt) << 1
                | u8::from(shortcut.mods.ctrl) << 2;
            match shortcut.key {
                KeyCode::Named(key) if mods != 0 => {
                    if let Some(code) = keycode(key) {
                        terminals.key(id, code, mods, "");
                        sent.insert(key);
                    }
                }
                KeyCode::Char(c)
                    if (shortcut.mods.ctrl || shortcut.mods.alt)
                        && !(copied && c == 'c')
                        && !(shortcut.mods.ctrl && c == 'v')
                        && (ui.input().text.is_empty()
                            || shortcut.mods.ctrl && !shortcut.mods.alt) =>
                {
                    terminals.key(id, c.to_ascii_uppercase() as u32, mods, "");
                }
                _ => {}
            }
        }
        for &key in &ui.input().keys {
            if !sent.contains(&key)
                && let Some(code) = keycode(key)
            {
                terminals.key(id, code, u8::from(ui.input().shift), "");
            }
        }
    }
}

fn argb(v: u32) -> Color {
    Color::hex(v & 0xff_ffff)
}

fn keycode(key: Key) -> Option<u32> {
    Some(match key {
        Key::Escape => 0x01000000,
        Key::Tab => 0x01000001,
        Key::Backspace => 0x01000003,
        Key::Enter => 0x01000004,
        Key::Insert => 0x01000006,
        Key::Delete => 0x01000007,
        Key::Home => 0x01000010,
        Key::End => 0x01000011,
        Key::Left => 0x01000012,
        Key::Up => 0x01000013,
        Key::Right => 0x01000014,
        Key::Down => 0x01000015,
        Key::PageUp => 0x01000016,
        Key::PageDown => 0x01000017,
        Key::F1 => 0x01000030,
        Key::F2 => 0x01000031,
        Key::F3 => 0x01000032,
        Key::F4 => 0x01000033,
        Key::F5 => 0x01000034,
        Key::F6 => 0x01000035,
        Key::F7 => 0x01000036,
        Key::F8 => 0x01000037,
        Key::F9 => 0x01000038,
        Key::F10 => 0x01000039,
        Key::F11 => 0x0100003a,
        Key::F12 => 0x0100003b,
        _ => return None,
    })
}
