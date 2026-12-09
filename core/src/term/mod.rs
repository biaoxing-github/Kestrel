//! ConPTY + alacritty_terminal 0.26.0。API 对照本机 registry 的 tty/event_loop/term 源码。
//! 后台只向 Hub 推送事件；EventListener 的应答直接进入 EventLoop 通道，不跨 UI。

pub mod keys;

use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex, OnceLock};
use std::thread::JoinHandle;

use alacritty_terminal::event::{Event as AlacrittyEvent, EventListener, WindowSize};
use alacritty_terminal::event_loop::{EventLoop, EventLoopSender, Msg, State};
use alacritty_terminal::grid::{Dimensions, Scroll};
use alacritty_terminal::index::{Column, Line, Point, Side};
use alacritty_terminal::selection::{Selection, SelectionType};
use alacritty_terminal::sync::FairMutex;
use alacritty_terminal::term::{Config, Term, TermMode, cell::Flags, color::Colors};
use alacritty_terminal::tty;
use alacritty_terminal::vte::ansi::{Color, CursorShape, Rgb};
use anyhow::{Context, Result};

use crate::hub::{Event, Hub};
use crate::process_tree::ProcessTree;

type ExitCallback = Arc<dyn Fn(u64, Option<i32>, bool) + Send + Sync>;

/// 全局主题调色板；应用内不改变进程环境，只在 PTY 子进程环境声明终端能力。
#[derive(Clone)]
pub struct Palette {
    pub ansi: [u32; 16],
    pub fg: u32,
    pub bg: u32,
}

impl Palette {
    fn indexed(&self, index: usize) -> u32 {
        match index {
            0..=15 => self.ansi[index],
            16..=231 => {
                let n = index - 16;
                let channel = |v: usize| if v == 0 { 0 } else { 55 + 40 * v } as u32;
                0xff000000 | channel(n / 36) << 16 | channel(n / 6 % 6) << 8 | channel(n % 6)
            }
            232..=255 => 0xff000000 | ((8 + 10 * (index as u32 - 232)) * 0x010101),
            257 => self.bg,                           // Background
            259..=266 => dim(self.ansi[index - 259]), // DimBlack..DimWhite
            268 => dim(self.fg),                      // DimForeground
            _ => self.fg,
        }
    }

    fn resolve(&self, color: Color, overrides: &Colors) -> u32 {
        let index = match color {
            Color::Spec(rgb) => return argb(rgb),
            Color::Named(name) => name as usize,
            Color::Indexed(index) => usize::from(index),
        };
        overrides[index].map_or_else(|| self.indexed(index), argb)
    }
}

fn argb(rgb: Rgb) -> u32 {
    0xff000000 | u32::from(rgb.r) << 16 | u32::from(rgb.g) << 8 | u32::from(rgb.b)
}

fn dim(color: u32) -> u32 {
    0xff000000
        | ((color >> 16 & 255) * 2 / 3) << 16
        | ((color >> 8 & 255) * 2 / 3) << 8
        | ((color & 255) * 2 / 3)
}

/// 同时为 Term 网格与 PTY 提供尺寸；两者必须一起调整。
#[derive(Clone, Copy)]
struct Size {
    cols: u16,
    rows: u16,
}

impl Dimensions for Size {
    fn total_lines(&self) -> usize {
        usize::from(self.rows)
    }
    fn screen_lines(&self) -> usize {
        usize::from(self.rows)
    }
    fn columns(&self) -> usize {
        usize::from(self.cols)
    }
}

impl Size {
    fn window(self) -> WindowSize {
        WindowSize {
            num_cols: self.cols,
            num_lines: self.rows,
            cell_width: 1,
            cell_height: 1,
        }
    }
}

/// 单元格 flags 沿用锁定版本的 Flags 位；颜色已完成反色和暗淡处理。
pub struct Cell {
    pub ch: u32,
    pub fg: u32,
    pub bg: u32,
    pub flags: u16,
    pub selected: bool,
}

/// 可见帧按行优先排列，宽字符占位仍占一个单元格。
pub struct Frame {
    pub cols: u16,
    pub rows: u16,
    pub cursor_row: u16,
    pub cursor_col: u16,
    pub cursor_visible: bool,
    pub display_offset: u32,
    pub cells: Vec<Cell>,
}

#[derive(Clone)]
struct Listener {
    id: u64,
    hub: Arc<Hub<Event>>,
    sender: Arc<OnceLock<EventLoopSender>>,
    palette: Arc<Mutex<Palette>>,
    size: Arc<Mutex<Size>>,
    exit_code: Arc<Mutex<Option<i32>>>,
    tree: Option<Arc<ProcessTree>>,
    stopping: Arc<std::sync::atomic::AtomicBool>,
    on_exit: Option<ExitCallback>,
}

impl Listener {
    fn send(&self, msg: Msg) {
        if let Err(err) = self.sender.get().expect("启动 I/O 前已安装通道").send(msg) {
            self.hub.push(Event::Error {
                source: "terminal".into(),
                message: format!("终端 {} 通道：{err}", self.id),
            });
        }
    }
}

impl EventListener for Listener {
    fn send_event(&self, event: AlacrittyEvent) {
        match event {
            AlacrittyEvent::Wakeup => self.hub.push(Event::TermDirty(self.id)),
            // 这里可能持有 Term 锁：仅发送通道消息，不能再次锁 Term。
            AlacrittyEvent::PtyWrite(text) => self.send(Msg::Input(text.into_bytes().into())),
            AlacrittyEvent::ColorRequest(index, format) => {
                let color = self.palette.lock().expect("调色板锁中毒").indexed(index);
                let rgb = Rgb {
                    r: (color >> 16) as u8,
                    g: (color >> 8) as u8,
                    b: color as u8,
                };
                self.send(Msg::Input(format(rgb).into_bytes().into()));
            }
            AlacrittyEvent::TextAreaSizeRequest(format) => {
                let size = self.size.lock().expect("尺寸锁中毒").window();
                self.send(Msg::Input(format(size).into_bytes().into()));
            }
            AlacrittyEvent::ChildExit(status) => {
                *self.exit_code.lock().expect("退出状态锁中毒") = status.code();
                // 根进程退出后不允许后代继续持有输出管道，先结束树再由上游排空。
                if let Some(tree) = &self.tree {
                    tree.terminate();
                }
            }
            // 0.26.0 先发 ChildExit，再排空输出，最后 Exit；只在最后发一次 UI 退出事件。
            AlacrittyEvent::Exit => {
                let code = *self.exit_code.lock().expect("退出状态锁中毒");
                self.hub.push(Event::TermExit { id: self.id, code });
                if let Some(notify) = &self.on_exit {
                    notify(
                        self.id,
                        code,
                        self.stopping.load(std::sync::atomic::Ordering::Acquire),
                    );
                }
            }
            _ => {} // 标题、剪贴板、鼠标等事件留 Phase 2；不参与当前终端状态流转。
        }
    }
}

struct Terminal {
    term: Arc<FairMutex<Term<Listener>>>,
    listener: Listener,
    thread: Option<TerminalThread>,
}

type TerminalThread = JoinHandle<(EventLoop<tty::Pty, Listener>, State)>;

/// 网格始终留在集合中，只有回收所需的线程和共享句柄带到锁外。
struct TaskCleanup {
    thread: TerminalThread,
    tree: Option<Arc<ProcessTree>>,
    sender: Arc<OnceLock<EventLoopSender>>,
    stopping: Arc<std::sync::atomic::AtomicBool>,
}

impl Terminal {
    fn stop(&mut self) -> Result<()> {
        self.listener
            .stopping
            .store(true, std::sync::atomic::Ordering::Release);
        if let Some(tree) = &self.listener.tree {
            tree.terminate_and_wait()?;
        }
        let _ = self
            .listener
            .sender
            .get()
            .expect("已安装通道")
            .send(Msg::Shutdown);
        if let Some(thread) = self.thread.take() {
            drop(
                thread
                    .join()
                    .map_err(|_| anyhow::anyhow!("终端 I/O 线程异常退出"))?,
            );
        }
        Ok(())
    }
}

impl Drop for Terminal {
    fn drop(&mut self) {
        self.listener
            .stopping
            .store(true, std::sync::atomic::Ordering::Release);
        if let Some(tree) = &self.listener.tree {
            tree.terminate();
        }
        // EventLoop::spawn 返回持有 PTY 的结果；join 后丢弃结果才能真正关闭 ConPTY。
        let _ = self
            .listener
            .sender
            .get()
            .expect("已安装通道")
            .send(Msg::Shutdown);
        if self
            .thread
            .take()
            .is_some_and(|thread| thread.join().is_err())
        {
            self.listener.hub.push(Event::Error {
                source: "terminal".into(),
                message: "终端 I/O 线程异常退出".into(),
            });
        }
    }
}

/// UI 同步调用的终端集合；后台状态只在 Term 内，不复制屏幕缓存。
pub struct Terminals {
    terminals: Mutex<HashMap<u64, Terminal>>,
    next_id: Mutex<u64>,
    palette: Arc<Mutex<Palette>>,
    hub: Arc<Hub<Event>>,
}

impl Terminals {
    fn take_task_cleanup(&self, id: u64) -> Option<TaskCleanup> {
        let mut terminals = self.terminals.lock().expect("终端集合锁中毒");
        let terminal = terminals.get_mut(&id)?;
        let thread = terminal.thread.take()?;
        Some(TaskCleanup {
            thread,
            tree: terminal.listener.tree.clone(),
            sender: terminal.listener.sender.clone(),
            stopping: terminal.listener.stopping.clone(),
        })
    }

    fn restore_task_thread(&self, id: u64, thread: TerminalThread) {
        let mut terminals = self.terminals.lock().expect("终端集合锁中毒");
        let terminal = terminals.get_mut(&id).expect("任务回收期间终端仍在集合中");
        assert!(terminal.thread.is_none(), "任务终端只能有一个I/O线程");
        terminal.thread = Some(thread);
    }

    pub fn new(hub: Arc<Hub<Event>>) -> Self {
        Self {
            terminals: Mutex::new(HashMap::new()),
            next_id: Mutex::new(0),
            hub,
            palette: Arc::new(Mutex::new(Palette {
                ansi: [0xff000000; 16],
                fg: 0xffffffff,
                bg: 0xff000000,
            })),
        }
    }

    /// shell 为可执行文件路径；args 是原样拼在命令行后面的参数（调用方负责引号），空串表示无参数。
    pub fn open(
        &self,
        shell: &str,
        args: &str,
        cwd: &str,
        env: HashMap<String, String>,
        cols: u16,
        rows: u16,
    ) -> Result<u64> {
        let args = if args.is_empty() {
            Vec::new()
        } else {
            vec![args.to_owned()]
        };
        self.create(shell, args, cwd, env, Size { cols, rows }, None, false)
    }

    /// 任务参数由上游的 escape_args 在 Windows 边界编码一次，普通 raw args 不变。
    pub fn open_task(
        &self,
        command: &[String],
        cwd: &str,
        env: HashMap<String, String>,
        cells: (u16, u16),
        batch_script: bool,
        notify: ExitCallback,
    ) -> Result<u64> {
        self.create(
            &command[0],
            command[1..].to_vec(),
            cwd,
            env,
            Size {
                cols: cells.0,
                rows: cells.1,
            },
            Some(notify),
            !batch_script,
        )
    }

    // 这些参数与终端启动配置字段逐项对应，单次构造没有复用参数对象的调用方。
    #[allow(clippy::too_many_arguments)]
    fn create(
        &self,
        shell: &str,
        args: Vec<String>,
        cwd: &str,
        mut env: HashMap<String, String>,
        size: Size,
        notify: Option<ExitCallback>,
        escape_args: bool,
    ) -> Result<u64> {
        let mut next = self.next_id.lock().expect("终端编号锁中毒");
        *next += 1;
        let id = *next;
        let tree = notify
            .as_ref()
            .map(|_| ProcessTree::new().map(Arc::new))
            .transpose()?;
        let listener = Listener {
            id,
            hub: self.hub.clone(),
            sender: Arc::new(OnceLock::new()),
            palette: self.palette.clone(),
            size: Arc::new(Mutex::new(size)),
            exit_code: Arc::new(Mutex::new(None)),
            tree: tree.clone(),
            stopping: Arc::new(std::sync::atomic::AtomicBool::new(false)),
            on_exit: notify,
        };
        // Windows 后端不会给程序名加引号，带空格的 pwsh 完整路径需在这里包裹。
        let program = if cfg!(windows) {
            format!("\"{}\"", shell.replace('/', "\\"))
        } else {
            shell.to_owned()
        };
        env.retain(|key, _| {
            !key.eq_ignore_ascii_case("TERM") && !key.eq_ignore_ascii_case("COLORTERM")
        });
        env.insert("TERM".into(), "xterm-256color".into());
        env.insert("COLORTERM".into(), "truecolor".into());
        let options = tty::Options {
            shell: Some(tty::Shell::new(program, args)),
            working_directory: Some(PathBuf::from(cwd)),
            drain_on_exit: true,
            env,
            #[cfg(windows)]
            // cmd /c 接受的是显式脚本字符串，不按CRT再次转义其中的双引号。
            escape_args: tree.is_some() && escape_args,
            #[cfg(windows)]
            job_handle: tree.as_ref().map(|tree| tree.raw_handle()),
        };
        let pty = tty::new(&options, size.window(), 0)
            .with_context(|| format!("创建终端 {shell}（{cwd}）失败"))?;
        let term = Arc::new(FairMutex::new(Term::new(
            Config::default(),
            &size,
            listener.clone(),
        )));
        let io = EventLoop::new(term.clone(), listener.clone(), pty, true, false)
            .context("创建终端 I/O 循环失败")?;
        listener
            .sender
            .set(io.channel())
            .unwrap_or_else(|_| unreachable!("通道只初始化一次"));
        let thread = Some(io.spawn()); // 上游通过具名线程 PTY reader 运行。
        self.terminals.lock().expect("终端集合锁中毒").insert(
            id,
            Terminal {
                term,
                listener,
                thread,
            },
        );
        Ok(id)
    }

    pub fn input(&self, id: u64, bytes: &[u8]) {
        // 上游 Notifier 同样跳过空输入，否则 EventLoop 的写入循环会挂起。
        if !bytes.is_empty()
            && let Some(t) = self.terminals.lock().expect("终端集合锁中毒").get(&id)
        {
            let mut term = t.term.lock();
            term.scroll_display(Scroll::Bottom);
            term.selection = None;
            drop(term);
            t.listener.send(Msg::Input(bytes.to_vec().into()));
            self.hub.push(Event::TermDirty(id));
        }
    }

    pub fn key(&self, id: u64, key: u32, mods: u8, text: &str) {
        let bytes = self
            .terminals
            .lock()
            .expect("终端集合锁中毒")
            .get(&id)
            .map(|t| keys::encode(key, mods, text, *t.term.lock().mode()));
        if let Some(bytes) = bytes {
            self.input(id, &bytes);
        }
    }

    pub fn resize(&self, id: u64, cols: u16, rows: u16) {
        // 行列下限由 TerminalView::gridSize 保证
        if let Some(t) = self.terminals.lock().expect("终端集合锁中毒").get(&id) {
            let size = Size { cols, rows };
            t.term.lock().resize(size);
            *t.listener.size.lock().expect("尺寸锁中毒") = size;
            t.listener.send(Msg::Resize(size.window()));
        }
    }

    /// 粘贴包裹在持锁读到的实际终端模式下编码。
    pub fn paste(&self, id: u64, text: &str) {
        let bracketed = self
            .terminals
            .lock()
            .expect("终端集合锁中毒")
            .get(&id)
            .is_some_and(|t| t.term.lock().mode().contains(TermMode::BRACKETED_PASTE));
        let text = text.replace("\r\n", "\n");
        let text = if bracketed {
            format!("\x1b[200~{}\x1b[201~", text.replace('\x1b', ""))
        } else {
            text.replace('\n', "\r")
        };
        self.input(id, text.as_bytes());
    }

    /// 正数回看历史；备用屏幕沿用应用要求的滚轮方向键。
    pub fn scroll(&self, id: u64, lines: i32) {
        if lines == 0 {
            return;
        }
        let terminals = self.terminals.lock().expect("终端集合锁中毒");
        if let Some(t) = terminals.get(&id) {
            let mut term = t.term.lock();
            if term
                .mode()
                .contains(TermMode::ALT_SCREEN | TermMode::ALTERNATE_SCROLL)
            {
                let key = if lines > 0 { 0x01000013 } else { 0x01000015 };
                let bytes =
                    keys::encode(key, 0, "", *term.mode()).repeat(lines.unsigned_abs() as usize);
                t.listener.send(Msg::Input(bytes.into()));
            } else {
                term.scroll_display(Scroll::Delta(lines));
            }
            self.hub.push(Event::TermDirty(id));
        }
    }

    /// 拖选仅改变历史视口；备用屏幕没有历史，也不向应用写入方向键。
    pub fn scroll_history(&self, id: u64, lines: i32) {
        if let Some(t) = self.terminals.lock().expect("终端集合锁中毒").get(&id) {
            t.term.lock().scroll_display(Scroll::Delta(lines));
            self.hub.push(Event::TermDirty(id));
        }
    }

    /// 可见行与格边界转为上游坐标，选区锚点仅保存在 Term 内。
    pub fn select(&self, id: u64, kind: u8, row: i32, col: u16) {
        if let Some(t) = self.terminals.lock().expect("终端集合锁中毒").get(&id) {
            let mut term = t.term.lock();
            if kind == 2 {
                term.selection = None;
            } else {
                let offset = term.grid().display_offset() as i32;
                let (column, side) = if usize::from(col) == term.columns() {
                    (Column(term.columns() - 1), Side::Right)
                } else {
                    (Column(usize::from(col)), Side::Left)
                };
                let point = Point::new(Line(row - offset), column);
                match kind {
                    0 => term.selection = Some(Selection::new(SelectionType::Simple, point, side)),
                    1 => {
                        // 子进程清屏或覆盖选区后，上游会清空 selection；继续拖动从当前格重建。
                        if let Some(selection) = term.selection.as_mut() {
                            selection.update(point, side);
                        } else {
                            term.selection =
                                Some(Selection::new(SelectionType::Simple, point, side));
                        }
                    }
                    _ => unreachable!("选择操作由 TerminalView 定义"),
                }
            }
            self.hub.push(Event::TermDirty(id));
        }
    }
    pub fn selection_text(&self, id: u64) -> String {
        self.terminals
            .lock()
            .expect("终端集合锁中毒")
            .get(&id)
            .and_then(|t| t.term.lock().selection_to_string())
            .unwrap_or_default()
    }

    pub fn frame(&self, id: u64) -> Option<Frame> {
        let terminals = self.terminals.lock().expect("终端集合锁中毒");
        let term = terminals.get(&id)?.term.lock();
        let palette = self.palette.lock().expect("调色板锁中毒");
        let content = term.renderable_content();
        let cells = content
            .display_iter
            .map(|cell| {
                let mut fg = palette.resolve(cell.fg, content.colors);
                let mut bg = palette.resolve(cell.bg, content.colors);
                if cell.flags.contains(Flags::DIM) {
                    fg = dim(fg);
                }
                if cell.flags.contains(Flags::INVERSE) {
                    std::mem::swap(&mut fg, &mut bg);
                }
                Cell {
                    ch: cell.c as u32,
                    fg,
                    bg,
                    flags: cell.flags.bits(),
                    selected: content.selection.is_some_and(|s| {
                        s.contains_cell(&cell, content.cursor.point, content.cursor.shape)
                    }),
                }
            })
            .collect();
        Some(Frame {
            cols: term.columns() as u16,
            rows: term.screen_lines() as u16,
            cursor_row: content.cursor.point.line.0 as u16,
            cursor_col: content.cursor.point.column.0 as u16,
            cursor_visible: content.cursor.shape != CursorShape::Hidden,
            display_offset: content.display_offset as u32,
            cells,
        })
    }

    pub fn set_palette(&self, palette: Palette) {
        *self.palette.lock().expect("调色板锁中毒") = palette;
        for id in self.terminals.lock().expect("终端集合锁中毒").keys() {
            self.hub.push(Event::TermDirty(*id));
        }
    }

    /// 普通终端就地关闭；任务和正被任务线程移出回收的终端交回同一队列。
    pub fn close_interactive(&self, id: u64) -> bool {
        let terminal = {
            let mut terminals = self.terminals.lock().expect("终端集合锁中毒");
            if terminals
                .get(&id)
                .is_none_or(|terminal| terminal.listener.tree.is_some())
            {
                return false;
            }
            terminals.remove(&id)
        };
        drop(terminal);
        true
    }

    pub fn close(&self, id: u64) {
        let Some(mut terminal) = self.terminals.lock().expect("终端集合锁中毒").remove(&id)
        else {
            return;
        };
        if terminal.listener.tree.is_some()
            && terminal.thread.is_some()
            && let Err(error) = terminal.stop()
        {
            self.hub.push(Event::Error {
                source: "terminal".into(),
                message: format!("关闭任务终端：{error:#}"),
            });
        }
    }

    /// 终止任务树并回收 PTY，保留 Term 网格直到关闭标签或重跑。
    pub fn stop(&self, id: u64) -> Result<()> {
        let Some(cleanup) = self.take_task_cleanup(id) else {
            return Ok(());
        };
        cleanup
            .stopping
            .store(true, std::sync::atomic::Ordering::Release);
        if let Some(tree) = &cleanup.tree
            && let Err(error) = tree.terminate_and_wait()
        {
            self.restore_task_thread(id, cleanup.thread);
            return Err(error);
        }
        let _ = cleanup
            .sender
            .get()
            .expect("已安装通道")
            .send(Msg::Shutdown);
        drop(
            cleanup
                .thread
                .join()
                .map_err(|_| anyhow::anyhow!("终端 I/O 线程异常退出"))?,
        );
        Ok(())
    }

    /// 自然退出同样确认后代回收，再发布任务终态。
    pub fn finish_task(&self, id: u64) -> Result<()> {
        let Some(cleanup) = self.take_task_cleanup(id) else {
            return Ok(());
        };
        if let Some(tree) = &cleanup.tree
            && let Err(error) = tree.terminate_and_wait()
        {
            self.restore_task_thread(id, cleanup.thread);
            return Err(error);
        }
        drop(
            cleanup
                .thread
                .join()
                .map_err(|_| anyhow::anyhow!("终端 I/O 线程异常退出"))?,
        );
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alacritty_terminal::vte::ansi::NamedColor;

    #[test]
    fn palette_indices_truecolor_and_overrides() {
        let p = Palette {
            ansi: [0xff112233; 16],
            fg: 0xffeeeeee,
            bg: 0xff101010,
        };
        let mut overrides = Colors::default();
        assert_eq!(p.indexed(16), 0xff000000);
        assert_eq!(p.indexed(231), 0xffffffff);
        assert_eq!(p.indexed(232), 0xff080808);
        assert_eq!(p.indexed(255), 0xffeeeeee);
        assert_eq!(
            p.resolve(Color::Named(NamedColor::Background), &overrides),
            p.bg
        );
        assert_eq!(p.resolve(Color::Indexed(1), &overrides), p.ansi[1]);
        let rgb = Rgb { r: 3, g: 5, b: 7 };
        overrides[1] = Some(rgb);
        assert_eq!(p.resolve(Color::Indexed(1), &overrides), 0xff030507);
        assert_eq!(p.resolve(Color::Spec(rgb), &overrides), 0xff030507);
        assert_eq!(
            p.resolve(Color::Named(NamedColor::DimForeground), &overrides),
            dim(p.fg)
        );
    }
}
