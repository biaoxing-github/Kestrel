//! 在 Scintilla 处理多光标之前命中正文；悬停只操作当前单词，不请求语言服务。
use super::*;
use windows_sys::Win32::UI::{
    Controls::WM_MOUSELEAVE,
    Input::KeyboardAndMouse::{ReleaseCapture, SetCapture},
    WindowsAndMessaging::{
        IDC_HAND, IDC_IBEAM, LoadCursorW, SetCursor, WM_CAPTURECHANGED, WM_KEYUP, WM_KILLFOCUS,
        WM_LBUTTONDOWN, WM_LBUTTONUP, WM_MOUSEMOVE, WM_MOUSEWHEEL, WM_SETCURSOR, WM_XBUTTONDBLCLK,
        WM_XBUTTONDOWN, WM_XBUTTONUP,
    },
};

pub(super) const LINK: usize = INDICATOR_CONTAINER as usize + 4;
const CTRL: usize = 8;
const SHIFT: usize = 4;
const LEFT: usize = 1;

#[derive(Default)]
pub(super) struct Pointer {
    pub language: Cell<bool>,
    /// 只清掉自己的旧范围，避免与查找及诊断的指示器互相覆盖。
    mark: Cell<Option<(usize, usize)>>,
    last: Cell<Option<LPARAM>>,
    /// Alt 单击增删光标；发生拖动则交回原生矩形选区。
    alt_down: Cell<Option<LPARAM>>,
    consumed: Cell<bool>,
}

impl Pointer {
    pub fn highlighted(&self) -> bool {
        self.mark.get().is_some()
    }

    pub fn clear(&self, hwnd: HWND) {
        if let Some((start, end)) = self.mark.take() {
            unsafe {
                SendMessageW(hwnd, SCI_SETINDICATORCURRENT, LINK, 0);
                SendMessageW(hwnd, SCI_INDICATORCLEARRANGE, start, (end - start) as isize);
            }
        }
    }

    /// 命中字符而非最近插入点，单词最后一个字的右半边也可点击。
    fn hit(&self, hwnd: HWND, lp: LPARAM) -> Option<usize> {
        let call = |m, w, l| unsafe { SendMessageW(hwnd, m, w, l) };
        let p = usize::try_from(call(
            SCI_CHARPOSITIONFROMPOINTCLOSE,
            lp as u16 as usize,
            lp >> 16,
        ))
        .ok()?;
        if self
            .mark
            .get()
            .is_some_and(|(lo, hi)| (lo..hi).contains(&p))
        {
            return Some(p);
        }
        let end = call(SCI_WORDENDPOSITION, p, 1) as usize;
        if end <= p {
            return None;
        }
        let start = call(SCI_WORDSTARTPOSITION, end, 1) as usize;
        let first = call(SCI_GETCHARAT, start, 0) as u8;
        if first.is_ascii_digit() {
            return None;
        }
        self.clear(hwnd);
        self.mark.set(Some((start, end)));
        call(SCI_SETINDICATORCURRENT, LINK, 0);
        call(SCI_INDICATORFILLRANGE, start, (end - start) as isize);
        Some(p)
    }
}

/// Ctrl 松开时没有鼠标移动也要撤销手型和下划线。
fn cursor(hand: bool) {
    unsafe {
        SetCursor(LoadCursorW(
            null_mut(),
            if hand { IDC_HAND } else { IDC_IBEAM },
        ));
    }
}

pub(super) unsafe extern "system" fn mouse_message(
    hwnd: HWND,
    msg: u32,
    wp: WPARAM,
    lp: LPARAM,
    _: usize,
    data: usize,
) -> LRESULT {
    let signals = unsafe { &*(data as *const Signals) };
    let state = &signals.navigation;
    let native = |m, w, l| unsafe { DefSubclassProc(hwnd, m, w, l) };
    match msg {
        WM_XBUTTONDOWN | WM_XBUTTONDBLCLK => {
            let cmd = if wp >> 16 == 1 {
                Cmd::NavigateBack
            } else {
                Cmd::NavigateForward
            };
            signals.queue.borrow_mut().push(Notice::Key(cmd));
            signals.request_update();
            return 1;
        }
        WM_XBUTTONUP => return 1,
        WM_LBUTTONDOWN => {
            state.consumed.set(false);
            let alt = unsafe { GetKeyState(i32::from(VK_MENU)) } < 0;
            if wp & (CTRL | SHIFT) == CTRL
                && state.language.get()
                && let Some(point) = state.hit(hwnd, lp)
            {
                unsafe {
                    SetFocus(hwnd);
                }
                if state.highlighted() {
                    cursor(false);
                }
                state.clear(hwnd);
                state.consumed.set(true);
                signals.queue.borrow_mut().push(Notice::Navigate(
                    point,
                    if alt { "implementation" } else { "definition" },
                ));
                signals.request_update();
                return 0;
            }
            if alt
                && wp & (CTRL | SHIFT) == 0
                && unsafe {
                    SendMessageW(
                        hwnd,
                        SCI_POSITIONFROMPOINTCLOSE,
                        lp as u16 as usize,
                        lp >> 16,
                    )
                } >= 0
            {
                unsafe {
                    SetFocus(hwnd);
                    SetCapture(hwnd);
                }
                state.alt_down.set(Some(lp));
                return 0;
            }
        }
        WM_CAPTURECHANGED => state.alt_down.set(None),
        WM_LBUTTONUP => {
            if state.consumed.replace(false) {
                return 0;
            }
            if let Some(at) = state.alt_down.take() {
                unsafe {
                    ReleaseCapture();
                }
                let call = |m, w, l| unsafe { SendMessageW(hwnd, m, w, l) };
                let pos = call(SCI_POSITIONFROMPOINTCLOSE, at as u16 as usize, at >> 16);
                let count = call(SCI_GETSELECTIONS, 0, 0) as usize;
                if let Some(index) = (0..count).find(|&i| call(SCI_GETSELECTIONNCARET, i, 0) == pos)
                {
                    if count > 1 {
                        call(SCI_DROPSELECTIONN, index, 0);
                    }
                } else if pos >= 0 {
                    call(SCI_ADDSELECTION, pos as usize, pos);
                }
                return 0;
            }
        }
        WM_MOUSEMOVE => {
            if let Some(at) = state.alt_down.get() {
                if at == lp {
                    return 0;
                }
                state.alt_down.set(None);
                native(WM_LBUTTONDOWN, LEFT, at);
            }
            state.last.set(Some(lp));
            let result = native(msg, wp, lp);
            if wp & (CTRL | SHIFT | LEFT) == CTRL
                && state.language.get()
                && state.hit(hwnd, lp).is_some()
            {
                cursor(true);
            } else if state.highlighted() {
                state.clear(hwnd);
            }
            return result;
        }
        WM_KEYDOWN if wp == VK_CONTROL as usize && state.language.get() => {
            if let Some(at) = state.last.get()
                && state.hit(hwnd, at).is_some()
            {
                cursor(true);
            }
        }
        WM_KEYUP if wp == VK_CONTROL as usize && state.highlighted() => {
            state.clear(hwnd);
            cursor(false);
        }
        WM_SETCURSOR if state.highlighted() => {
            cursor(true);
            return 1;
        }
        WM_KILLFOCUS | WM_MOUSELEAVE | WM_MOUSEWHEEL => {
            state.last.set(None);
            state.clear(hwnd);
        }
        _ => {}
    }
    native(msg, wp, lp)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ctrl_hover_marks_only_the_word_until_release() {
        // 在窗口所属线程同步检查，避免隔离桌面真实指针不在窗口内产生的 WM_MOUSELEAVE。
        let parent = unsafe {
            CreateWindowExW(
                0,
                windows_sys::w!("STATIC"),
                std::ptr::null(),
                0,
                0,
                0,
                640,
                300,
                null_mut(),
                null_mut(),
                null_mut(),
                null_mut(),
            )
        };
        assert!(!parent.is_null());
        let mut view = Editor::new(parent, Waker::new(|| {}), vec![]).unwrap();
        view.arrange(Rect::new(0., 0., 640., 300.), 1.);
        view.install("foo.bar()", false, false);
        view.set_language("go");
        let x = view.call(SCI_POINTXFROMPOSITION, 0, 5) + 1;
        let y = view.call(SCI_POINTYFROMPOSITION, 0, 5) + 2;
        let point = x | (y << 16);
        let marked = || {
            (0..9)
                .filter(|&i| view.call(SCI_INDICATORVALUEAT, LINK, i) != 0)
                .collect::<Vec<_>>()
        };
        view.call(WM_MOUSEMOVE, CTRL, point);
        assert_eq!(marked(), [4, 5, 6]);
        view.call(WM_KEYUP, VK_CONTROL as usize, 0);
        assert!(marked().is_empty());
        drop(view);
        unsafe {
            DestroyWindow(parent);
        }
    }
}
