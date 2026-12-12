//! Windows 原生 Scintilla 视口。Rust 持有窗口、文档身份、主题和跨面板行为。
use crate::{
    commands::Cmd,
    document::{Ending, utf16_byte_offset},
    preferences::{Palette, Preferences},
};
use anyhow::{Context, Result, ensure};
use cpui::{Color, Rect, Waker};
use serde_json::Value;
use std::{
    cell::{Cell, RefCell},
    collections::HashSet,
    ffi::{CString, c_char, c_void},
    ops::Range,
    ptr::null_mut,
};
use windows_sys::Win32::{
    Foundation::{HWND, LPARAM, LRESULT, RECT, WPARAM},
    Graphics::Gdi::{
        BI_RGB, BITMAPINFO, BITMAPINFOHEADER, CombineRgn, CreateCompatibleDC, CreateDIBSection,
        CreateRectRgn, DIB_RGB_COLORS, DeleteDC, DeleteObject, GdiFlush, GetDC, RGN_DIFF,
        ReleaseDC, SelectObject, SetWindowRgn,
    },
    System::{LibraryLoader::GetModuleHandleW, Threading::GetCurrentThreadId},
    UI::{
        Controls::NMHDR,
        HiDpi::GetDpiForWindow,
        Input::KeyboardAndMouse::{GetFocus, GetKeyState, SetFocus, VK_CONTROL, VK_MENU, VK_SHIFT},
        Shell::{DefSubclassProc, RemoveWindowSubclass, SetWindowSubclass},
        WindowsAndMessaging::{
            CallNextHookEx, CreateWindowExW, DestroyWindow, GetClientRect, GetParent, GetPropW,
            HC_ACTION, HHOOK, IsWindow, MSG, PM_REMOVE, RemovePropW, SW_HIDE, SW_SHOWNA,
            SWP_NOACTIVATE, SWP_NOZORDER, SendMessageW, SetPropW, SetWindowPos, SetWindowsHookExW,
            ShowWindow, UnhookWindowsHookEx, WH_GETMESSAGE, WM_KEYDOWN, WM_NOTIFY, WM_NULL,
            WM_PRINTCLIENT, WM_SYSKEYDOWN, WS_CHILD, WS_CLIPCHILDREN,
        },
    },
};

#[allow(dead_code)]
mod sci {
    include!(concat!(env!("OUT_DIR"), "/sci.rs"));
}
use sci::*;
mod navigation;

unsafe extern "C" {
    fn Scintilla_RegisterClasses(module: *mut c_void) -> i32;
    fn KestrelIndexAppend(index: &mut *mut c_void, data: *const u8, size: usize) -> bool;
    fn KestrelIndexFree(index: *mut c_void);
    fn KestrelCreateDiskDocument(path: *const u16, skip: isize, index: *mut c_void) -> *mut c_void;
}

/// 只在快照构建期间拥有 C++ 稀疏索引，安装时把两个向量移交磁盘文档。
#[derive(Default)]
pub(crate) struct DiskIndex(*mut c_void);

// 索引只含数字和独占向量，不持有窗口、线程局部对象或输入块引用。
unsafe impl Send for DiskIndex {}

impl DiskIndex {
    /// 追加一块 UTF-8 正文，前一块末尾的 CR 由扫描器保留至本块判定。
    pub fn append(&mut self, bytes: &[u8]) -> Result<()> {
        ensure!(
            unsafe { KestrelIndexAppend(&mut self.0, bytes.as_ptr(), bytes.len()) },
            "无法建立大文件行索引"
        );
        Ok(())
    }
}

impl Drop for DiskIndex {
    fn drop(&mut self) {
        // 包括读盘失败、转码重建、预读作废和移交后的空索引。
        unsafe { KestrelIndexFree(self.0) };
    }
}
unsafe extern "system" {
    fn CreateLexer(name: *const c_char) -> *mut c_void;
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct Chord {
    pub vk: u32,
    pub ctrl: bool,
    pub shift: bool,
    pub alt: bool,
}

pub(crate) enum Notice {
    Edit {
        start: usize,
        removed: usize,
        bytes: Vec<u8>,
    },
    Key(Cmd),
    Hover(usize),
    /// 点击点使用 Scintilla 的 UTF-8 字节坐标，不改变已有光标。
    Navigate(usize, &'static str),
}

#[repr(C)]
struct Notification {
    header: NMHDR,
    position: isize,
    ch: i32,
    modifiers: i32,
    modification: i32,
    text: *const u8,
    length: isize,
    lines_added: isize,
    message: i32,
    wparam: usize,
    lparam: isize,
    line: isize,
    level_now: i32,
    level_before: i32,
    margin: i32,
    list_type: i32,
    x: i32,
    y: i32,
    token: i32,
    annotation_lines_added: isize,
    updated: i32,
}

struct Signals {
    navigation: navigation::Pointer,
    child: HWND,
    wake: Waker,
    /// 一轮原生绘制会同时报告选区、滚动条和尺寸变化，合并为一次工作台更新。
    wake_pending: Cell<bool>,
    queue: RefCell<Vec<Notice>>,
    shortcuts: RefCell<Vec<(Chord, Cmd)>>,
    // 原生控件在绘制时才知道最长行和换行后的行数，只在范围改变时通知桌面层。
    extent: Cell<(isize, isize)>,
    coordinates: Cell<Option<(usize, usize, usize)>>,
}

impl Signals {
    fn request_update(&self) {
        if !self.wake_pending.replace(true) {
            self.wake.wake();
        }
    }
}

fn visible_lines(hwnd: HWND) -> isize {
    unsafe {
        let lines = SendMessageW(hwnd, SCI_GETLINECOUNT, 0, 0);
        SendMessageW(hwnd, SCI_VISIBLEFROMDOCLINE, lines as usize, 0)
    }
}

/// 仅从本 GUI 线程的消息队列拦截已注册编辑区的全局快捷键。
pub(crate) struct KeyboardRouter(HHOOK);
const EDITOR_SIGNALS: *const u16 = windows_sys::w!("KestrelRust.EditorSignals");

impl KeyboardRouter {
    pub fn install() -> Result<Self> {
        let hook = unsafe {
            SetWindowsHookExW(
                WH_GETMESSAGE,
                Some(route_key),
                null_mut(),
                GetCurrentThreadId(),
            )
        };
        ensure!(
            !hook.is_null(),
            "无法接线编辑器快捷键：{}",
            std::io::Error::last_os_error()
        );
        Ok(Self(hook))
    }
}

impl Drop for KeyboardRouter {
    fn drop(&mut self) {
        unsafe { UnhookWindowsHookEx(self.0) };
    }
}

// 在 winit 调用 TranslateMessage 前消费按键；普通键、系统输入法和其他窗口走原路径。
unsafe extern "system" fn route_key(code: i32, wp: WPARAM, lp: LPARAM) -> LRESULT {
    if code == HC_ACTION as i32 && wp == PM_REMOVE as WPARAM {
        let msg = unsafe { &mut *(lp as *mut MSG) };
        if matches!(msg.message, WM_KEYDOWN | WM_SYSKEYDOWN) {
            let data = unsafe { GetPropW(msg.hwnd, EDITOR_SIGNALS) }.cast::<Signals>();
            if let Some(signals) = unsafe { data.as_ref() }
                && let Some(cmd) = shortcut(signals, msg.wParam as u32)
            {
                // 不等下一帧才移交键盘，否则紧跟查找快捷键的字符可能替换正文选区。
                if matches!(cmd, Cmd::Find | Cmd::Replace) {
                    unsafe { SetFocus(GetParent(msg.hwnd)) };
                }
                signals.queue.borrow_mut().push(Notice::Key(cmd));
                signals.request_update();
                msg.message = WM_NULL;
            }
        }
    }
    unsafe { CallNextHookEx(null_mut(), code, wp, lp) }
}

fn shortcut(signals: &Signals, vk: u32) -> Option<Cmd> {
    let down = |vk| unsafe { GetKeyState(i32::from(vk)) < 0 };
    let key = Chord {
        vk,
        ctrl: down(VK_CONTROL),
        shift: down(VK_SHIFT),
        alt: down(VK_MENU),
    };
    signals
        .shortcuts
        .borrow()
        .iter()
        .find_map(|&(chord, cmd)| (chord == key).then_some(cmd))
}

// WM_NOTIFY 只在 Win32 消息调用期间借用字节；队列拥有完整插入内容。
unsafe extern "system" fn parent_message(
    window: HWND,
    message: u32,
    wp: WPARAM,
    lp: LPARAM,
    _: usize,
    data: usize,
) -> LRESULT {
    let signals = unsafe { &*(data as *const Signals) };
    if message == WM_NOTIFY && lp != 0 {
        let header = unsafe { &*(lp as *const NMHDR) };
        if header.hwndFrom == signals.child {
            let notification = unsafe { &*(lp as *const Notification) };
            let position = notification.position;
            match header.code {
                SCN_MODIFIED => {
                    let flags = notification.modification as u32;
                    if flags & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT) != 0 {
                        signals.coordinates.set(None);
                        signals.navigation.clear(signals.child);
                    }
                    let length = notification.length as usize;
                    if flags & SC_MOD_INSERTTEXT != 0 {
                        let bytes = if length == 0 {
                            Vec::new()
                        } else {
                            unsafe { std::slice::from_raw_parts(notification.text, length) }
                                .to_vec()
                        };
                        signals.queue.borrow_mut().push(Notice::Edit {
                            start: position as usize,
                            removed: 0,
                            bytes,
                        });
                    } else if flags & SC_MOD_DELETETEXT != 0 {
                        signals.queue.borrow_mut().push(Notice::Edit {
                            start: position as usize,
                            removed: length,
                            bytes: Vec::new(),
                        });
                    }
                }
                SCN_CHARADDED if matches!(notification.ch, 10 | 13) => {
                    indent_after_return(signals.child, notification.ch as u8);
                }
                SCN_DWELLSTART if position >= 0 && !signals.navigation.highlighted() => {
                    signals
                        .queue
                        .borrow_mut()
                        .push(Notice::Hover(position as usize));
                }
                SCN_MARGINCLICK if notification.margin == 2 => {
                    let line = unsafe {
                        SendMessageW(signals.child, SCI_LINEFROMPOSITION, position as usize, 0)
                    };
                    unsafe {
                        SendMessageW(signals.child, SCI_TOGGLEFOLD, line as usize, 0);
                    }
                }
                SCN_PAINTED => {
                    startup_mark!("editor painted");
                    let width = unsafe { SendMessageW(signals.child, SCI_GETSCROLLWIDTH, 0, 0) };
                    let extent = (visible_lines(signals.child), width);
                    if signals.extent.replace(extent) != extent {
                        signals.request_update();
                    }
                }
                _ => {}
            }
            if matches!(
                header.code,
                SCN_MODIFIED
                    | SCN_UPDATEUI
                    | SCN_CHARADDED
                    | SCN_DWELLSTART
                    | SCN_SAVEPOINTLEFT
                    | SCN_SAVEPOINTREACHED
            ) {
                signals.request_update();
            }
        }
    }
    unsafe { DefSubclassProc(window, message, wp, lp) }
}

/// 原生 HWND 全部由 GUI 线程创建、绘制和销毁。子类通知不持有工作台引用。
pub(crate) struct Editor {
    signals: *mut Signals,
    parent: HWND,
    shown: bool,
    // CPUI 报告的是其逻辑单位，子窗口位置存储为换算后的设备像素。
    bounds: [i32; 4],
    style_scale: f32,
    restore_line: Option<usize>,
    /// 新标签初次定位时 HWND 可能还没有尺寸，等实际视口布局后再检查落点。
    reveal_hit: bool,
    popup_cutouts: [Option<[i32; 4]>; 2],
}

/// 设备像素，不让布局系统用图片的固有尺寸重新量出编辑区。
pub(crate) struct EditorSnapshot {
    width: u32,
    height: u32,
    rgba: Vec<u8>,
}

/// 同 Qt 一样只在内容溢出时留出滚动条；范围使用 Scintilla 的显示行和设备像素。
pub(crate) struct EditorLayout {
    pub viewport: Rect,
    pub vertical: Option<super::ui::scrollbar::Range>,
    pub horizontal: Option<super::ui::scrollbar::Range>,
}

impl EditorSnapshot {
    pub fn paint(&self, frame: &mut cpui::Frame<'_>, rect: Rect) {
        frame.pixels((rect.x, rect.y), self.width, self.height, &self.rgba, rect);
    }
}

impl Editor {
    fn signals(&self) -> &Signals {
        // 独立分配，通过原始指针交给 Win32 回调；事件和快捷键仅经内部可变性更新。
        unsafe { &*self.signals }
    }

    pub fn new(parent: HWND, wake: Waker, shortcuts: Vec<(Chord, Cmd)>) -> Result<Self> {
        use std::sync::OnceLock;
        static REGISTERED: OnceLock<bool> = OnceLock::new();
        let module = unsafe { GetModuleHandleW(std::ptr::null()) };
        ensure!(
            *REGISTERED.get_or_init(|| unsafe { Scintilla_RegisterClasses(module) != 0 }),
            "无法注册 Scintilla 编辑控件"
        );
        let class: Vec<_> = "Scintilla\0".encode_utf16().collect();
        let child = unsafe {
            CreateWindowExW(
                0,
                class.as_ptr(),
                std::ptr::null(),
                WS_CHILD | WS_CLIPCHILDREN,
                0,
                0,
                0,
                0,
                parent,
                null_mut(),
                module,
                null_mut(),
            )
        };
        ensure!(
            !child.is_null(),
            "创建编辑器失败：{}",
            std::io::Error::last_os_error()
        );
        let out = Self {
            parent,
            signals: Box::into_raw(Box::new(Signals {
                navigation: navigation::Pointer::default(),
                child,
                wake,
                wake_pending: Cell::new(false),
                queue: RefCell::default(),
                shortcuts: RefCell::new(shortcuts),
                extent: Cell::default(),
                coordinates: Cell::default(),
            })),
            shown: false,
            bounds: [-1; 4],
            style_scale: 0.0,
            restore_line: None,
            reveal_hit: false,
            popup_cutouts: [None; 2],
        };
        let ptr = out.signals as usize;
        ensure!(
            unsafe { SetWindowSubclass(child, Some(navigation::mouse_message), 1, ptr) } != 0,
            "编辑器鼠标接线失败"
        );
        ensure!(
            unsafe { SetWindowSubclass(parent, Some(parent_message), child as usize, ptr) } != 0,
            "编辑器通知接线失败"
        );
        ensure!(
            unsafe { SetPropW(child, EDITOR_SIGNALS, ptr as *mut c_void) } != 0,
            "编辑器快捷键接线失败"
        );
        out.call(SCI_SETCODEPAGE, SC_CP_UTF8 as usize, 0);
        out.call(SCI_SETIMEINTERACTION, SC_IME_INLINE as usize, 0);
        out.call(SCI_SETMARGINMASKN, 1, (1 << 20) | (1 << 21) | (1 << 22));
        out.call(SCI_SETMARGINMASKN, 2, SC_MASK_FOLDERS as isize);
        out.call(SCI_SETMARGINSENSITIVEN, 2, 1);
        for (margin, kind) in [
            (0, SC_MARGIN_NUMBER),
            (1, SC_MARGIN_SYMBOL),
            (2, SC_MARGIN_SYMBOL),
        ] {
            out.call(SCI_SETMARGINTYPEN, margin, kind as isize);
        }
        for (marker, kind) in [
            (20, SC_MARK_LEFTRECT),
            (21, SC_MARK_LEFTRECT),
            (22, SC_MARK_SHORTARROW),
            (SC_MARKNUM_FOLDER, SC_MARK_ARROW),
            (SC_MARKNUM_FOLDEREND, SC_MARK_ARROW),
            (SC_MARKNUM_FOLDEROPEN, SC_MARK_ARROWDOWN),
            (SC_MARKNUM_FOLDEROPENMID, SC_MARK_ARROWDOWN),
            (SC_MARKNUM_FOLDERMIDTAIL, SC_MARK_EMPTY),
            (SC_MARKNUM_FOLDERSUB, SC_MARK_EMPTY),
            (SC_MARKNUM_FOLDERTAIL, SC_MARK_EMPTY),
        ] {
            out.call(SCI_MARKERDEFINE, marker as usize, kind as isize);
        }
        out.call(
            SCI_SETAUTOMATICFOLD,
            (SC_AUTOMATICFOLD_SHOW | SC_AUTOMATICFOLD_CHANGE) as usize,
            0,
        );
        out.call(SCI_SETSCROLLWIDTH, 1, 0);
        out.call(SCI_SETSCROLLWIDTHTRACKING, 1, 0);
        out.call(SCI_SETCARETLINEVISIBLEALWAYS, 1, 0);
        out.call(SCI_SETMULTIPLESELECTION, 1, 0);
        out.call(SCI_SETADDITIONALSELECTIONTYPING, 1, 0);
        out.call(SCI_SETMOUSESELECTIONRECTANGULARSWITCH, 1, 0);
        out.call(SCI_SETINDENTATIONGUIDES, SC_IV_LOOKBOTH as usize, 0);
        out.call(SCI_SETMOUSEDWELLTIME, 500, 0);
        out.call(
            SCI_SETMODEVENTMASK,
            (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT) as usize,
            0,
        );
        Ok(out)
    }

    fn call(&self, code: u32, wp: usize, lp: isize) -> isize {
        unsafe { SendMessageW(self.signals().child, code, wp, lp) }
    }

    /// 双轴占位由实际绘制范围决定，避免 Win32 原生滚动条改变编辑区宽度和配色。
    pub fn layout(&self, area: Rect, scale: f32) -> EditorLayout {
        use super::ui::scrollbar::{Range, WIDTH};

        let margins = (0..self.call(SCI_GETMARGINS, 0, 0) as usize)
            .map(|index| self.call(SCI_GETMARGINWIDTHN, index, 0))
            .sum::<isize>()
            + self.call(SCI_GETMARGINLEFT, 0, 0)
            + self.call(SCI_GETMARGINRIGHT, 0, 0);
        let line_height = self.call(SCI_TEXTHEIGHT, 0, 0);
        let lines = visible_lines(self.signals().child);
        let scroll_width = self.call(SCI_GETSCROLLWIDTH, 0, 0);
        let wrapped = self.call(SCI_GETWRAPMODE, 0, 0) != 0;
        let px = |v: f32| (v * scale).round() as isize;
        let page_rows = |bar| ((px(area.y + area.h - bar) - px(area.y)) / line_height).max(1);
        let page_width = |bar| (px(area.x + area.w - bar) - px(area.x) - margins).max(1);
        // 一个滚动条占用的空间可能使另一方向也需要滚动。
        let mut vertical = lines > page_rows(0.0);
        let horizontal = !wrapped && scroll_width > page_width(if vertical { WIDTH } else { 0.0 });
        vertical |= horizontal && lines > page_rows(WIDTH);
        let horizontal = !wrapped && scroll_width > page_width(if vertical { WIDTH } else { 0.0 });
        let v_space = if vertical { WIDTH } else { 0.0 };
        let h_space = if horizontal { WIDTH } else { 0.0 };
        let h_page = page_width(v_space);
        let v_page = page_rows(h_space);
        EditorLayout {
            viewport: Rect::new(area.x, area.y, area.w - v_space, area.h - h_space),
            vertical: vertical.then(|| Range {
                offset: self.call(SCI_GETFIRSTVISIBLELINE, 0, 0) as f32,
                page: v_page as f32,
                max: (lines - v_page) as f32,
            }),
            horizontal: horizontal.then(|| Range {
                offset: self.call(SCI_GETXOFFSET, 0, 0) as f32,
                page: h_page as f32,
                max: (scroll_width - h_page) as f32,
            }),
        }
    }

    /// 滚动条只改变视口，不移动插入点或清空选择。
    pub fn scroll_to(&self, horizontal: bool, offset: f32) {
        let (get, set) = if horizontal {
            (SCI_GETXOFFSET, SCI_SETXOFFSET)
        } else {
            (SCI_GETFIRSTVISIBLELINE, SCI_SETFIRSTVISIBLELINE)
        };
        let next = offset.round() as isize;
        if self.call(get, 0, 0) != next {
            self.call(set, next as usize, 0);
        }
    }

    pub fn arrange(&mut self, rect: Rect, scale: f32) {
        let px = |n: f32| (n * scale).round() as i32;
        let bounds = [
            px(rect.x),
            px(rect.y),
            px(rect.x + rect.w) - px(rect.x),
            px(rect.y + rect.h) - px(rect.y),
        ];
        if bounds[2] <= 0 || bounds[3] <= 0 {
            self.hide();
            return;
        }
        if bounds != self.bounds {
            self.cut_out_popups([None; 2], scale);
            self.bounds = bounds;
            unsafe {
                SetWindowPos(
                    self.signals().child,
                    null_mut(),
                    bounds[0],
                    bounds[1],
                    bounds[2],
                    bounds[3],
                    SWP_NOACTIVATE | SWP_NOZORDER,
                );
            }
        }
        self.show_position();
    }

    /// 仅复用已布局、无浮层裁剪的相同视口，尺寸变化交给正常布局。
    pub fn navigation_bounds(&self) -> Option<[i32; 4]> {
        (self.shown && self.popup_cutouts == [None; 2]).then_some(self.bounds)
    }

    pub fn resume_navigation(&mut self, bounds: [i32; 4], focused: bool) {
        if self.bounds == bounds && self.popup_cutouts == [None; 2] {
            self.show_position();
            if focused {
                self.focus();
            }
        }
    }

    fn show_position(&mut self) {
        if !self.shown {
            self.shown = true;
            unsafe {
                ShowWindow(self.signals().child, SW_SHOWNA);
            }
        }
        if let Some(line) = self.restore_line.take() {
            self.call(SCI_SETFIRSTVISIBLELINE, line, 0);
        }
        if std::mem::take(&mut self.reveal_hit) {
            let pos = self.caret();
            let y = self.call(SCI_POINTYFROMPOSITION, 0, pos as isize);
            if y < 0 || y + self.call(SCI_TEXTHEIGHT, 0, 0) > self.bounds[3] as isize {
                self.call(SCI_VERTICALCENTRECARET, 0, 0);
            }
            self.call(SCI_SCROLLCARET, 0, 0);
        }
    }

    pub fn hide(&mut self) {
        if self.shown {
            self.signals().navigation.clear(self.signals().child);
            self.shown = false;
            unsafe {
                ShowWindow(self.signals().child, SW_HIDE);
            }
        }
    }

    /// 模态层只采集一次编辑区。原生控件隐藏后仍保留正文，CPUI 可在其上绘制弹层。
    pub fn snapshot(&self) -> Option<EditorSnapshot> {
        if !self.shown {
            return None;
        }
        unsafe {
            let hwnd = self.signals().child;
            let mut client = RECT::default();
            GetClientRect(hwnd, &mut client);
            let (width, height) = (client.right, client.bottom);
            if width <= 0 || height <= 0 {
                return None;
            }
            let screen = GetDC(hwnd);
            if screen.is_null() {
                return None;
            }
            let target = CreateCompatibleDC(screen);
            let info = BITMAPINFO {
                bmiHeader: BITMAPINFOHEADER {
                    biSize: std::mem::size_of::<BITMAPINFOHEADER>() as u32,
                    biWidth: width,
                    biHeight: -height,
                    biPlanes: 1,
                    biBitCount: 32,
                    biCompression: BI_RGB,
                    ..Default::default()
                },
                ..Default::default()
            };
            let mut pixels = null_mut();
            let bitmap =
                CreateDIBSection(screen, &info, DIB_RGB_COLORS, &mut pixels, null_mut(), 0);
            let result = if !target.is_null() && !bitmap.is_null() {
                let prior = SelectObject(target, bitmap);
                SendMessageW(hwnd, WM_PRINTCLIENT, target as usize, 0);
                GdiFlush();
                let n = width as usize * height as usize * 4;
                let mut rgba = std::slice::from_raw_parts(pixels.cast::<u8>(), n).to_vec();
                for px in rgba.chunks_exact_mut(4) {
                    px.swap(0, 2);
                    px[3] = 255;
                }
                SelectObject(target, prior);
                Some(EditorSnapshot {
                    width: width as u32,
                    height: height as u32,
                    rgba,
                })
            } else {
                None
            };
            if !bitmap.is_null() {
                DeleteObject(bitmap);
            }
            if !target.is_null() {
                DeleteDC(target);
            }
            ReleaseDC(hwnd, screen);
            result
        }
    }

    /// 非模态浮层只占卡片位置。其余编辑区继续接收鼠标输入，尤其是阴影边距。
    pub fn cut_out_popups(&mut self, popups: [Option<Rect>; 2], scale: f32) {
        let [x, y, w, h] = self.bounds;
        let pixel = |v: f32| (v * scale).round() as i32;
        let cutouts = popups.map(|popup| {
            popup.and_then(|p| {
                let left = (pixel(p.x) - x).clamp(0, w.max(0));
                let top = (pixel(p.y) - y).clamp(0, h.max(0));
                let right = (pixel(p.x + p.w) - x).clamp(0, w.max(0));
                let bottom = (pixel(p.y + p.h) - y).clamp(0, h.max(0));
                (left < right && top < bottom).then_some([left, top, right, bottom])
            })
        });
        if cutouts == self.popup_cutouts {
            return;
        }
        unsafe {
            let hwnd = self.signals().child;
            if cutouts.iter().any(Option::is_some) {
                let region = CreateRectRgn(0, 0, w, h);
                for [l, t, r, b] in cutouts.into_iter().flatten() {
                    let hole = CreateRectRgn(l, t, r, b);
                    if !region.is_null() && !hole.is_null() {
                        CombineRgn(region, region, hole, RGN_DIFF);
                    }
                    if !hole.is_null() {
                        DeleteObject(hole);
                    }
                }
                // SetWindowRgn 成功时由系统接管 region。
                if region.is_null() || SetWindowRgn(hwnd, region, 1) == 0 {
                    if !region.is_null() {
                        DeleteObject(region);
                    }
                    return;
                }
            } else {
                SetWindowRgn(hwnd, null_mut(), 1);
            }
        }
        self.popup_cutouts = cutouts;
    }

    pub fn focus(&self) {
        unsafe {
            SetFocus(self.signals().child);
        }
    }
    pub fn focus_parent(&self) {
        if unsafe { GetFocus() } == self.signals().child {
            unsafe {
                SetFocus(self.parent);
            }
        }
    }

    pub fn notices(&self) -> Vec<Notice> {
        self.signals().wake_pending.set(false);
        self.signals().queue.take()
    }
    pub fn shortcuts(&mut self, shortcuts: Vec<(Chord, Cmd)>) {
        self.signals().shortcuts.replace(shortcuts);
    }
    pub fn focused(&self) -> bool {
        unsafe { GetFocus() == self.signals().child }
    }
    pub fn len(&self) -> usize {
        self.call(SCI_GETLENGTH, 0, 0) as usize
    }

    /// 装入内存正文；返回是否更换了 Scintilla 文档，以便调用方恢复文档私有的词法器。
    pub fn install(&self, text: &str, readonly: bool, without_styles: bool) -> bool {
        self.signals().navigation.clear(self.signals().child);
        self.call(SCI_SETMODEVENTMASK, 0, 0);
        let current_without_styles =
            self.call(SCI_GETDOCUMENTOPTIONS, 0, 0) & SC_DOCUMENTOPTION_STYLES_NONE as isize != 0;
        let replaced =
            without_styles != current_without_styles || self.call(SCI_ISDISKDOCUMENT, 0, 0) != 0;
        if replaced {
            let options = if without_styles {
                SC_DOCUMENTOPTION_STYLES_NONE
            } else {
                SC_DOCUMENTOPTION_DEFAULT
            };
            let doc = self.call(SCI_CREATEDOCUMENT, 0, options as isize);
            self.call(SCI_SETDOCPOINTER, 0, doc);
            self.signals().coordinates.set(None);
            self.call(SCI_RELEASEDOCUMENT, 0, doc);
            self.call(SCI_SETCODEPAGE, SC_CP_UTF8 as usize, 0);
        }
        self.call(SCI_SETREADONLY, 0, 0);
        self.call(SCI_SETUNDOCOLLECTION, 0, 0);
        self.call(SCI_CLEARALL, 0, 0);
        self.call(SCI_ALLOCATE, text.len(), 0);
        self.call(SCI_ADDTEXT, text.len(), text.as_ptr() as isize);
        self.call(
            SCI_SETEOLMODE,
            match Ending::detect(text) {
                Ending::Lf => SC_EOL_LF,
                Ending::CrLf => SC_EOL_CRLF,
                Ending::Cr => SC_EOL_CR,
            } as usize,
            0,
        );
        self.call(SCI_EMPTYUNDOBUFFER, 0, 0);
        self.call(SCI_SETUNDOCOLLECTION, 1, 0);
        self.save_point();
        self.set_readonly(readonly);
        self.call(
            SCI_SETMODEVENTMASK,
            (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT) as usize,
            0,
        );
        replaced
    }

    /// 建立不可变快照文档后再切换指针；打开失败时保留当前标签正文。
    pub fn install_disk(
        &self,
        snapshot: &kestrel_core::disk_snapshot::DiskSnapshot,
        index: DiskIndex,
        readonly: bool,
        ending: Ending,
    ) -> Result<()> {
        let path = snapshot.snapshot_path();
        let wide: Vec<u16> = path.encode_utf16().chain(Some(0)).collect();
        let document = unsafe {
            KestrelCreateDiskDocument(wide.as_ptr(), snapshot.snapshot_skip() as isize, index.0)
        } as isize;
        ensure!(document != 0, "无法建立大文件磁盘文档：{path}");
        self.call(SCI_SETMODEVENTMASK, 0, 0);
        self.call(SCI_SETREADONLY, 0, 0);
        self.call(SCI_SETDOCPOINTER, 0, document);
        self.signals().coordinates.set(None);
        self.call(SCI_RELEASEDOCUMENT, 0, document);
        self.call(SCI_SETCODEPAGE, SC_CP_UTF8 as usize, 0);
        self.set_eol(ending);
        self.call(SCI_EMPTYUNDOBUFFER, 0, 0);
        self.save_point();
        self.set_readonly(readonly);
        self.call(
            SCI_SETMODEVENTMASK,
            (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT) as usize,
            0,
        );
        Ok(())
    }

    pub fn set_readonly(&self, value: bool) {
        self.call(SCI_SETREADONLY, usize::from(value), 0);
    }
    pub fn readonly(&self) -> bool {
        self.call(SCI_GETREADONLY, 0, 0) != 0
    }
    pub fn set_wrap(&self, wrap: bool) {
        self.call(
            SCI_SETWRAPMODE,
            if wrap { SC_WRAP_WORD } else { SC_WRAP_NONE } as usize,
            0,
        );
    }
    pub fn save_point(&self) {
        self.call(SCI_SETSAVEPOINT, 0, 0);
    }
    pub fn mark_recovered(&self) {
        self.call(SCI_SETUNDOSAVEPOINT, usize::MAX, 0);
    }
    pub fn dirty(&self) -> bool {
        self.call(SCI_GETMODIFY, 0, 0) != 0
    }
    pub fn caret(&self) -> usize {
        self.call(SCI_GETCURRENTPOS, 0, 0) as usize
    }
    /// 保留 Scintilla 显示行，不用文档逻辑行替代折叠、换行后的滚动位置。
    pub fn first_line(&self) -> usize {
        self.restore_line
            .unwrap_or_else(|| self.call(SCI_GETFIRSTVISIBLELINE, 0, 0) as usize)
    }

    pub fn restore_first_line(&mut self, line: usize) {
        self.restore_line = Some(line);
    }
    pub fn eol(&self) -> Ending {
        match self.call(SCI_GETEOLMODE, 0, 0) as u32 {
            SC_EOL_CRLF => Ending::CrLf,
            SC_EOL_CR => Ending::Cr,
            _ => Ending::Lf,
        }
    }
    pub fn convert_eol(&self, ending: Ending) {
        if self.readonly() {
            return;
        }
        let mode = match ending {
            Ending::Lf => SC_EOL_LF,
            Ending::CrLf => SC_EOL_CRLF,
            Ending::Cr => SC_EOL_CR,
        };
        self.call(SCI_CONVERTEOLS, mode as usize, 0);
        self.set_eol(ending);
    }
    pub fn set_eol(&self, ending: Ending) {
        let mode = match ending {
            Ending::Lf => SC_EOL_LF,
            Ending::CrLf => SC_EOL_CRLF,
            Ending::Cr => SC_EOL_CR,
        };
        self.call(SCI_SETEOLMODE, mode as usize, 0);
    }
    pub fn word_before(&self, point: usize) -> Range<usize> {
        self.call(SCI_WORDSTARTPOSITION, point, 1) as usize..point
    }

    pub fn next_occurrence(&self) {
        self.call(SCI_TARGETWHOLEDOCUMENT, 0, 0);
        self.call(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE as usize, 0);
        self.call(SCI_MULTIPLESELECTADDNEXT, 0, 0);
    }

    pub fn text(&self) -> String {
        let length = self.call(SCI_GETLENGTH, 0, 0) as usize;
        let mut bytes = vec![0; length + 1];
        self.call(SCI_GETTEXT, bytes.len(), bytes.as_mut_ptr() as isize);
        bytes.pop();
        String::from_utf8(bytes).expect("磁盘快照已解码为 UTF-8，普通文档同样使用 UTF-8")
    }

    /// 按 UTF-8 字符边界读取固定大小块，避免保存大文件时复制整个文档。
    pub fn text_chunks(&self, chunk_size: usize) -> impl Iterator<Item = String> + '_ {
        assert!(chunk_size > 0, "文本块大小必须大于零");
        let length = self.len();
        let mut start = 0;
        std::iter::from_fn(move || {
            if start == length {
                return None;
            }
            let mut end = start.saturating_add(chunk_size).min(length);
            while end < length && self.byte_at(end) & 0xc0 == 0x80 {
                end += 1;
            }
            let text = self.slice(start..end);
            start = end;
            Some(text)
        })
    }

    fn byte_at(&self, position: usize) -> u8 {
        self.call(SCI_GETCHARAT, position, 0) as u8
    }

    fn slice(&self, range: Range<usize>) -> String {
        #[repr(C)]
        struct TextRange {
            start: isize,
            end: isize,
            text: *mut u8,
        }
        let mut bytes = vec![0; range.len() + 1];
        let mut input = TextRange {
            start: range.start as isize,
            end: range.end as isize,
            text: bytes.as_mut_ptr(),
        };
        self.call(
            SCI_GETTEXTRANGEFULL,
            0,
            (&mut input as *mut TextRange) as isize,
        );
        bytes.pop();
        String::from_utf8(bytes).expect("行与选区端点是有效 UTF-8 位置")
    }

    pub fn select(&self, range: Range<usize>) {
        self.call(SCI_SETSEL, range.start, range.end as isize);
        self.call(SCI_SCROLLCARET, 0, 0);
    }

    pub fn selection(&self) -> Range<usize> {
        self.call(SCI_GETSELECTIONSTART, 0, 0) as usize
            ..self.call(SCI_GETSELECTIONEND, 0, 0) as usize
    }

    /// 只读取主选区的 UTF-8 字节，不经剪贴板，也不复制整篇文档。
    pub fn selected_text(&self) -> Option<String> {
        let range = self.selection();
        (!range.is_empty()).then(|| self.slice(range))
    }

    pub fn line_range(&self, line: usize) -> Option<Range<usize>> {
        if line >= self.call(SCI_GETLINECOUNT, 0, 0) as usize {
            return None;
        }
        Some(
            self.call(SCI_POSITIONFROMLINE, line, 0) as usize
                ..self.call(SCI_GETLINEENDPOSITION, line, 0) as usize,
        )
    }

    pub fn select_hit(&mut self, line: usize, col: usize, len: usize, raw_utf8: bool) {
        if let Some(range) = self.line_range(line) {
            // UTF-16 单元至多对应三个 UTF-8 字节；只取定位所需前缀并向后补齐字符。
            let end_column = col.saturating_add(len);
            let prefix = if raw_utf8 {
                end_column
            } else {
                end_column.saturating_mul(3)
            };
            let mut stop = range.start + prefix.min(range.len());
            while stop < range.end && self.byte_at(stop) & 0xc0 == 0x80 {
                stop += 1;
            }
            let text = self.slice(range.start..stop);
            let (start, end) = if raw_utf8 {
                (Some(col), Some(col.saturating_add(len)))
            } else {
                (
                    utf16_byte_offset(&text, col),
                    utf16_byte_offset(&text, col.saturating_add(len)),
                )
            };
            let valid =
                |offset: Option<usize>| offset.filter(|&offset| text.is_char_boundary(offset));
            let start = valid(start).unwrap_or(0);
            let end = valid(end).unwrap_or(start);
            self.call(SCI_ENSUREVISIBLE, line, 0);
            self.select(range.start + start..range.start + end);
            self.restore_line = None;
            self.reveal_hit = true;
        }
    }

    pub fn coordinates(&self) -> (usize, usize) {
        let pos = self.caret();
        if let Some((cached, line, column)) = self.signals().coordinates.get()
            && cached == pos
        {
            return (line, column);
        }
        let line = self.call(SCI_LINEFROMPOSITION, pos, 0) as usize;
        let lo = self.call(SCI_POSITIONFROMLINE, line, 0) as usize;
        let count = self.call(SCI_COUNTCHARACTERS, lo, pos as isize) as usize;
        self.signals()
            .coordinates
            .set(Some((pos, line + 1, count + 1)));
        (line + 1, count + 1)
    }

    pub fn position(&self, point: usize) -> Value {
        let line = self.call(SCI_LINEFROMPOSITION, point, 0) as usize;
        let lo = self.call(SCI_POSITIONFROMLINE, line, 0) as usize;
        // 直接在文档内数 UTF-16 单元，不复制长行的前缀。
        let character = self.call(SCI_COUNTCODEUNITS, lo, point as isize);
        serde_json::json!({"line":line,"character":character})
    }

    pub fn range(&self, range: &Value) -> Option<Range<usize>> {
        self.locate(&range["start"])
            .zip(self.locate(&range["end"]))
            .and_then(|(a, b)| (a <= b).then_some(a..b))
    }

    fn locate(&self, position: &Value) -> Option<usize> {
        let line = self.line_range(position["line"].as_u64()? as usize)?;
        let bytes = utf16_byte_offset(
            &self.slice(line.clone()),
            position["character"].as_u64()? as usize,
        )?;
        Some(line.start + bytes)
    }

    pub fn replace(&self, edits: &[(Range<usize>, String)]) {
        self.call(SCI_BEGINUNDOACTION, 0, 0);
        for (range, value) in edits.iter().rev() {
            self.call(SCI_SETTARGETRANGE, range.start, range.end as isize);
            self.call(SCI_REPLACETARGET, value.len(), value.as_ptr() as isize);
        }
        self.call(SCI_ENDUNDOACTION, 0, 0);
    }

    pub fn set_language(&self, lang: &str) {
        self.signals().navigation.language.set(lang != "plaintext");
        let (lexer, words) = language_spec(lang);
        let lexer_ptr = lexer.map_or(null_mut(), |name| unsafe { CreateLexer(name.as_ptr()) });
        self.call(SCI_SETILEXER, 0, lexer_ptr as isize);
        if lexer.is_some() {
            self.call(
                SCI_SETPROPERTY,
                c"fold".as_ptr() as usize,
                c"1".as_ptr() as isize,
            );
            for (index, text) in words.iter().enumerate() {
                let text = CString::new(*text).expect("内置关键词无 NUL");
                self.call(SCI_SETKEYWORDS, index, text.as_ptr() as isize);
            }
            if lang == "go" {
                self.call(
                    SCI_SETPROPERTY,
                    c"lexer.cpp.backquoted.strings".as_ptr() as usize,
                    c"1".as_ptr() as isize,
                );
            }
        }
    }

    pub fn style(
        &mut self,
        pal: &Palette,
        prefs: &Preferences,
        lang: &str,
        wrap: bool,
        force: bool,
    ) {
        let zoom = prefs.scale();
        let scale = unsafe { GetDpiForWindow(self.signals().child) } as f32 / 96.0 * zoom;
        if self.style_scale == scale && !force {
            return;
        }
        self.style_scale = scale;
        let color = |key| bgr(pal.c(key));
        let cfg = &prefs.values;
        let font = CString::new(cfg["editor.fontFamily"].as_str().unwrap()).expect("字体无 NUL");
        self.call(
            SCI_STYLESETFONT,
            STYLE_DEFAULT as usize,
            font.as_ptr() as isize,
        );
        let font_px = cfg["editor.fontSize"].as_f64().unwrap() as f32;
        // Scintilla Windows 接收点而非像素；系统 DPI 由原生控件独立处理。
        self.call(
            SCI_STYLESETSIZEFRACTIONAL,
            STYLE_DEFAULT as usize,
            (font_px * 75.0 * zoom).round() as isize,
        );
        self.call(SCI_STYLESETBACK, STYLE_DEFAULT as usize, color("bg-canvas"));
        self.call(
            SCI_STYLESETFORE,
            STYLE_DEFAULT as usize,
            color("fg-primary"),
        );
        self.call(SCI_STYLECLEARALL, 0, 0);
        self.call(
            SCI_STYLESETFORE,
            STYLE_LINENUMBER as usize,
            color("fg-muted"),
        );
        self.call(
            SCI_STYLESETBACK,
            STYLE_LINENUMBER as usize,
            color("bg-canvas"),
        );
        self.call(
            SCI_STYLESETFORE,
            STYLE_INDENTGUIDE as usize,
            color("border-subtle"),
        );
        for (marker, token) in [
            (20, "status-added"),
            (21, "status-modified"),
            (22, "status-error"),
        ] {
            self.call(SCI_MARKERSETBACK, marker, color(token));
            self.call(SCI_MARKERSETFORE, marker, color(token));
        }
        for (style, token) in styles(lang) {
            self.call(SCI_STYLESETFORE, *style as usize, color(token));
        }
        for (element, token) in [
            (SC_ELEMENT_CARET, "fg-primary"),
            (SC_ELEMENT_CARET_ADDITIONAL, "fg-secondary"),
            (SC_ELEMENT_SELECTION_BACK, "bg-selection"),
            (SC_ELEMENT_SELECTION_ADDITIONAL_BACK, "bg-selection"),
            (SC_ELEMENT_SELECTION_INACTIVE_BACK, "bg-selection-inactive"),
            (
                SC_ELEMENT_SELECTION_INACTIVE_ADDITIONAL_BACK,
                "bg-selection-inactive",
            ),
            (SC_ELEMENT_CARET_LINE_BACK, "bg-line-hl"),
        ] {
            self.call(
                SCI_SETELEMENTCOLOUR,
                element as usize,
                0xff00_0000 | color(token),
            );
        }
        // 清零行距再测量会临时增大每屏行数，Scintilla 会把靠近文末的视口向上推。
        let base = self.call(SCI_TEXTHEIGHT, 0, 0)
            - self.call(SCI_GETEXTRAASCENT, 0, 0)
            - self.call(SCI_GETEXTRADESCENT, 0, 0);
        let logical_height = (font_px.max(8.0) * 20.0 / 13.0).round();
        let extra = ((logical_height * scale).round() as isize - base).max(0);
        self.call(SCI_SETEXTRAASCENT, extra as usize / 2, 0);
        self.call(SCI_SETEXTRADESCENT, (extra - extra / 2) as usize, 0);
        self.call(
            SCI_SETMARGINWIDTHN,
            0,
            self.call(
                SCI_TEXTWIDTH,
                STYLE_LINENUMBER as usize,
                c"_99999".as_ptr() as isize,
            ),
        );
        self.call(SCI_SETMARGINWIDTHN, 1, (6.0 * scale).round() as isize);
        self.call(SCI_SETMARGINWIDTHN, 2, (10.0 * scale).round() as isize);
        self.call(SCI_SETMARGINLEFT, 0, (8.0 * scale).round() as isize);
        self.call(SCI_SETCARETWIDTH, scale.round() as usize, 0);
        self.call(SCI_SETCARETLINEVISIBLE, 1, 0);
        self.call(SCI_SETFOLDMARGINCOLOUR, 1, color("bg-canvas"));
        self.call(SCI_SETFOLDMARGINHICOLOUR, 1, color("bg-canvas"));
        self.call(SCI_SETMARGINBACKN, 1, color("bg-canvas"));
        for (marker, tint) in [
            (SC_MARKNUM_FOLDER, 0xff00_0000 | color("fg-secondary")),
            (SC_MARKNUM_FOLDEREND, 0xff00_0000 | color("fg-secondary")),
            (SC_MARKNUM_FOLDEROPEN, 0xa500_0000 | color("fg-muted")),
            (SC_MARKNUM_FOLDEROPENMID, 0xa500_0000 | color("fg-muted")),
        ] {
            self.call(SCI_MARKERSETFORETRANSLUCENT, marker as usize, tint);
            self.call(SCI_MARKERSETBACKTRANSLUCENT, marker as usize, tint);
        }
        self.call(SCI_INDICSETSTYLE, 0, INDIC_ROUNDBOX as isize);
        self.call(SCI_INDICSETALPHA, 0, 60);
        self.call(SCI_INDICSETFORE, 0, color("fg-primary"));
        self.call(SCI_INDICSETSTYLE, navigation::LINK, INDIC_PLAIN as isize);
        self.call(SCI_INDICSETFORE, navigation::LINK, color("status-modified"));
        for (offset, (style, token)) in [(250, "status-error"), (251, "status-modified")]
            .into_iter()
            .enumerate()
        {
            let indicator = INDICATOR_CONTAINER as usize + offset;
            self.call(SCI_INDICSETSTYLE, indicator, INDIC_SQUIGGLEPIXMAP as isize);
            self.call(SCI_INDICSETFORE, indicator, color(token));
            self.call(SCI_STYLESETFORE, style, color(token));
        }
        self.call(
            SCI_EOLANNOTATIONSETVISIBLE,
            EOLANNOTATION_STADIUM as usize,
            0,
        );
        let tab = cfg["editor.tabSize"].as_u64().unwrap() as usize;
        self.call(SCI_SETTABWIDTH, tab, 0);
        self.call(SCI_SETINDENT, tab, 0);
        self.call(
            SCI_SETUSETABS,
            usize::from(!cfg["editor.insertSpaces"].as_bool().unwrap()),
            0,
        );
        self.call(
            SCI_SETWRAPMODE,
            if wrap { SC_WRAP_WORD } else { SC_WRAP_NONE } as usize,
            0,
        );
    }

    pub fn highlight(&self, indicator: usize, ranges: impl IntoIterator<Item = Range<usize>>) {
        self.call(SCI_SETINDICATORCURRENT, indicator, 0);
        self.call(SCI_INDICATORCLEARRANGE, 0, self.call(SCI_GETLENGTH, 0, 0));
        for r in ranges {
            self.call(SCI_INDICATORFILLRANGE, r.start, r.len() as isize);
        }
    }

    pub fn mark_git(&self, hunks: &[Value]) {
        // 未分配标记时 MarkerNext 直接返回；DeleteAll 则每种标记都会遍历全文行数。
        if self.call(SCI_MARKERNEXT, 0, (1 << 20) | (1 << 21) | (1 << 22)) >= 0 {
            for marker in 20..=22 {
                self.call(SCI_MARKERDELETEALL, marker, 0);
            }
        }
        for hunk in hunks {
            let marker = match hunk["kind"].as_str() {
                Some("add") => 20,
                Some("del") => 22,
                _ => 21,
            };
            let start = hunk["start"].as_u64().unwrap_or(0);
            let count = hunk["count"].as_u64().unwrap_or(1).max(1);
            let lines = self.call(SCI_GETLINECOUNT, 0, 0) as u64;
            for line in start..start.saturating_add(count).min(lines) {
                self.call(SCI_MARKERADD, line as usize, marker);
            }
        }
    }

    pub fn call_tip(&self, point: usize, text: &str) -> Result<()> {
        let text = CString::new(text).context("提示文本包含 NUL")?;
        self.call(SCI_CALLTIPSHOW, point, text.as_ptr() as isize);
        Ok(())
    }

    pub fn visible_text(&self) -> (usize, usize) {
        let first = self.first_line();
        let last = first + self.call(SCI_LINESONSCREEN, 0, 0).max(1) as usize + 1;
        let position = |line| {
            let line = self.call(SCI_DOCLINEFROMVISIBLE, line, 0);
            if line < 0 {
                return self.len();
            }
            let byte = self.call(SCI_POSITIONFROMLINE, line as usize, 0);
            if byte < 0 { self.len() } else { byte as usize }
        };
        (position(first), position(last))
    }

    pub fn matches(
        &self,
        query: &str,
        regex: bool,
        case: bool,
        word: bool,
        bounds: (usize, usize),
        limit: usize,
    ) -> Result<Vec<Range<usize>>> {
        if query.is_empty() {
            return Ok(Vec::new());
        }
        let flags = (if regex {
            SCFIND_REGEXP | SCFIND_CXX11REGEX
        } else {
            0
        }) | (if case { SCFIND_MATCHCASE } else { 0 })
            | (if word { SCFIND_WHOLEWORD } else { 0 });
        self.call(SCI_SETSTATUS, SC_STATUS_OK as usize, 0);
        self.call(SCI_SETSEARCHFLAGS, flags as usize, 0);
        let (mut from, to) = bounds;
        let backward = from > to;
        let mut found = Vec::new();
        while if backward { from >= to } else { from <= to } {
            self.call(SCI_SETTARGETRANGE, from, to as isize);
            let start = self.call(SCI_SEARCHINTARGET, query.len(), query.as_ptr() as isize);
            if start < 0 {
                break;
            }
            let end = self.call(SCI_GETTARGETEND, 0, 0) as usize;
            let start = start as usize;
            if !word || self.call(SCI_ISRANGEWORD, start, end as isize) != 0 {
                found.push(start..end);
            }
            if found.len() == limit || (if backward { start } else { end }) == to {
                break;
            }
            from = match (backward, end > start) {
                (false, true) => end,
                (true, true) => start,
                (false, false) => self.call(SCI_POSITIONAFTER, end, 0) as usize,
                (true, false) => self.call(SCI_POSITIONBEFORE, start, 0) as usize,
            };
        }
        ensure!(
            self.call(SCI_GETSTATUS, 0, 0) != SC_STATUS_WARN_REGEX as isize,
            "查找正则表达式无效"
        );
        Ok(found)
    }

    /// 在目标范围内重新匹配，让 Scintilla 展开原版的正则替换引用。
    pub fn replace_matches(
        &self,
        query: &str,
        replacement: &str,
        regex: bool,
        matches: &[Range<usize>],
    ) {
        self.call(SCI_BEGINUNDOACTION, 0, 0);
        for range in matches.iter().rev() {
            self.call(
                SCI_SETTARGETRANGE,
                range.start,
                self.call(SCI_GETLENGTH, 0, 0),
            );
            if self.call(SCI_SEARCHINTARGET, query.len(), query.as_ptr() as isize)
                == range.start as isize
                && self.call(SCI_GETTARGETEND, 0, 0) == range.end as isize
            {
                self.call(
                    if regex {
                        SCI_REPLACETARGETRE
                    } else {
                        SCI_REPLACETARGET
                    },
                    replacement.len(),
                    replacement.as_ptr() as isize,
                );
            }
        }
        self.call(SCI_ENDUNDOACTION, 0, 0);
    }

    /// 按 Qt 的顺序绘制波浪线和每行第一条诊断，注释不写入正文。
    pub fn show_diagnostics(&self, rows: &[Value]) {
        for offset in 0..=1 {
            self.highlight(INDICATOR_CONTAINER as usize + offset, std::iter::empty());
        }
        self.call(SCI_EOLANNOTATIONCLEARALL, 0, 0);
        let mut annotated = HashSet::new();
        for row in rows {
            let Some(range) = self.range(&row["range"]) else {
                continue;
            };
            let severity = row["severity"].as_u64().unwrap_or(1);
            if (1..=2).contains(&severity) {
                self.call(
                    SCI_SETINDICATORCURRENT,
                    INDICATOR_CONTAINER as usize + severity as usize - 1,
                    0,
                );
                self.call(SCI_INDICATORFILLRANGE, range.start, range.len() as isize);
            }
            let line = self.call(SCI_LINEFROMPOSITION, range.start, 0) as usize;
            if annotated.insert(line) {
                let message = row["message"].as_str().unwrap_or_default();
                let first = message.split(['\n', '\0']).next().unwrap_or_default();
                let text = CString::new(first).expect("行尾注释已截断 NUL");
                self.call(SCI_EOLANNOTATIONSETTEXT, line, text.as_ptr() as isize);
                self.call(
                    SCI_EOLANNOTATIONSETSTYLE,
                    line,
                    if severity == 1 { 250 } else { 251 },
                );
            }
        }
    }

    pub fn comment(&self, lang: &str) {
        let prefix = match lang {
            "python" => "#",
            "go" | "java" | "c" | "cpp" => "//",
            _ => return,
        };
        if self.readonly() {
            return;
        }
        let selection = self.selection();
        let first = self.call(SCI_LINEFROMPOSITION, selection.start, 0) as usize;
        let mut last = self.call(SCI_LINEFROMPOSITION, selection.end, 0) as usize;
        if last > first && self.line_range(last).unwrap().start == selection.end {
            last -= 1;
        }
        let lines: Vec<_> = (first..=last)
            .map(|line| {
                let start = self.call(SCI_GETLINEINDENTPOSITION, line, 0) as usize;
                (start, self.slice(start..self.line_range(line).unwrap().end))
            })
            .collect();
        let remove = lines.iter().all(|(_, text)| text.starts_with(prefix));
        let edits: Vec<_> = lines
            .iter()
            .map(|(at, text)| {
                if remove {
                    let n = prefix.len() + usize::from(text[prefix.len()..].starts_with(' '));
                    (*at..*at + n, String::new())
                } else {
                    (*at..*at, format!("{prefix} "))
                }
            })
            .collect();
        self.replace(&edits);
    }
}

impl Drop for Editor {
    fn drop(&mut self) {
        let child = self.signals().child;
        // Windows 也可能先因父窗口退出而销毁子窗口。
        unsafe {
            if IsWindow(self.parent) != 0 {
                RemoveWindowSubclass(self.parent, Some(parent_message), child as usize);
            }
            if IsWindow(child) != 0 {
                RemoveWindowSubclass(child, Some(navigation::mouse_message), 1);
                RemovePropW(child, EDITOR_SIGNALS);
                DestroyWindow(child);
            }
            drop(Box::from_raw(self.signals));
        }
    }
}

// 在换行通知内缩进，快速连续输入时光标仍位于新行的真实开头。
fn indent_after_return(hwnd: HWND, ch: u8) {
    let call = |code, wp, lp| unsafe { SendMessageW(hwnd, code, wp, lp) };
    if ch == b'\r' && call(SCI_GETEOLMODE, 0, 0) != SC_EOL_CR as isize {
        return;
    }
    let caret = call(SCI_GETCURRENTPOS, 0, 0);
    let line = call(SCI_LINEFROMPOSITION, caret as usize, 0) as usize;
    if line == 0 || caret != call(SCI_POSITIONFROMLINE, line, 0) {
        return;
    }
    let mut at = call(SCI_GETLINEENDPOSITION, line - 1, 0);
    let first = call(SCI_POSITIONFROMLINE, line - 1, 0);
    let mut extra = 0;
    while at > first {
        let prev = call(SCI_POSITIONBEFORE, at as usize, 0);
        let mut buf = [0u8; 4];
        for (i, v) in buf.iter_mut().enumerate().take((at - prev) as usize) {
            *v = call(SCI_GETCHARAT, prev as usize + i, 0) as u8;
        }
        let c = std::str::from_utf8(&buf[..(at - prev) as usize])
            .expect("Scintilla 的字符边界位于 UTF-8 正文");
        if !c.trim_end().is_empty() {
            if c == "{" || c == ":" {
                extra = call(SCI_GETTABWIDTH, 0, 0);
            }
            break;
        }
        at = prev;
    }
    let indent = call(SCI_GETLINEINDENTATION, line - 1, 0) + extra;
    if indent != 0 {
        call(SCI_SETLINEINDENTATION, line, indent);
        call(
            SCI_GOTOPOS,
            call(SCI_GETLINEINDENTPOSITION, line, 0) as usize,
            0,
        );
    }
}

fn bgr(c: Color) -> isize {
    let byte = |v: f32| (v * 255.0).round() as isize;
    byte(c.r) | byte(c.g) << 8 | byte(c.b) << 16
}

const CPP: &[(u32, &str)] = &[
    (SCE_C_WORD, "syn-keyword"),
    (SCE_C_WORD2, "syn-type"),
    (SCE_C_GLOBALCLASS, "syn-type"),
    (SCE_C_STRING, "syn-string"),
    (SCE_C_CHARACTER, "syn-string"),
    (SCE_C_STRINGRAW, "syn-string"),
    (SCE_C_VERBATIM, "syn-string"),
    (SCE_C_STRINGEOL, "syn-string"),
    (SCE_C_NUMBER, "syn-number"),
    (SCE_C_COMMENT, "syn-comment"),
    (SCE_C_COMMENTLINE, "syn-comment"),
    (SCE_C_COMMENTDOC, "syn-comment"),
    (SCE_C_COMMENTLINEDOC, "syn-comment"),
    (SCE_C_COMMENTDOCKEYWORD, "syn-comment"),
    (SCE_C_PREPROCESSOR, "syn-macro"),
    (SCE_C_OPERATOR, "syn-punct"),
];
const PY: &[(u32, &str)] = &[
    (SCE_P_WORD, "syn-keyword"),
    (SCE_P_DEFNAME, "syn-fn"),
    (SCE_P_CLASSNAME, "syn-type"),
    (SCE_P_STRING, "syn-string"),
    (SCE_P_CHARACTER, "syn-string"),
    (SCE_P_TRIPLE, "syn-string"),
    (SCE_P_TRIPLEDOUBLE, "syn-string"),
    (SCE_P_FSTRING, "syn-string"),
    (SCE_P_FCHARACTER, "syn-string"),
    (SCE_P_FTRIPLE, "syn-string"),
    (SCE_P_FTRIPLEDOUBLE, "syn-string"),
    (SCE_P_STRINGEOL, "syn-string"),
    (SCE_P_NUMBER, "syn-number"),
    (SCE_P_COMMENTLINE, "syn-comment"),
    (SCE_P_COMMENTBLOCK, "syn-comment"),
    (SCE_P_DECORATOR, "syn-macro"),
    (SCE_P_OPERATOR, "syn-punct"),
];

pub(crate) fn language(path: &std::path::Path) -> &'static str {
    match path
        .extension()
        .and_then(|e| e.to_str())
        .unwrap_or("")
        .to_ascii_lowercase()
        .as_str()
    {
        "py" | "pyi" | "pyw" => "python",
        "java" => "java",
        "go" => "go",
        "c" => "c",
        "cc" | "cpp" | "cxx" | "h" | "hh" | "hpp" | "hxx" | "inl" => "cpp",
        _ => "plaintext",
    }
}

fn styles(lang: &str) -> &'static [(u32, &'static str)] {
    match lang {
        "python" => PY,
        "cpp" | "c" | "go" | "java" => CPP,
        _ => &[],
    }
}

fn language_spec(lang: &str) -> (Option<&'static std::ffi::CStr>, &'static [&'static str]) {
    match lang {
        "python" => (Some(c"python"), &[PYTHON_WORDS]),
        "go" => (Some(c"cpp"), &[GO_WORDS, GO_TYPES]),
        "java" => (Some(c"cpp"), &[JAVA_WORDS]),
        "c" => (Some(c"cpp"), &[C_WORDS]),
        "cpp" => (Some(c"cpp"), &[CPP_WORDS]),
        _ => (None, &[]),
    }
}

// 与 Qt 版语言定义共用同一份关键词数据，避免双处维护。
include!(concat!(env!("OUT_DIR"), "/keywords.rs"));
