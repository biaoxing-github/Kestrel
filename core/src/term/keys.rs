//! Qt 键值 → VT 序列。按 xterm/DEC 约定实现，不复制外部项目代码。
//! 修饰位：Shift=1、Alt=2、Ctrl=4；Qt 特殊键值由 TerminalView 原样传入。

use alacritty_terminal::term::TermMode;

/// 根据终端当前 APP_CURSOR 模式编码一次按键；空结果表示没有终端输入。
pub fn encode(key: u32, mods: u8, text: &str, mode: TermMode) -> Vec<u8> {
    let modifier = 1 + (mods & 7);
    let sequence = match key {
        0x01000000 => Some("\x1b".to_owned()),
        0x01000001 if mods & 1 == 0 => Some("\t".to_owned()),
        0x01000001 | 0x01000002 => Some("\x1b[Z".to_owned()),
        0x01000003 => Some("\x7f".to_owned()),
        0x01000004 | 0x01000005 => Some("\r".to_owned()),
        0x01000010..=0x01000015 => {
            let suffix = ['H', 'F', 'D', 'A', 'C', 'B'][(key - 0x01000010) as usize];
            Some(if modifier > 1 {
                format!("\x1b[1;{modifier}{suffix}")
            } else if mode.contains(TermMode::APP_CURSOR) {
                format!("\x1bO{suffix}")
            } else {
                format!("\x1b[{suffix}")
            })
        }
        0x01000030..=0x01000033 => {
            let suffix = (b'P' + (key - 0x01000030) as u8) as char;
            Some(if modifier > 1 {
                format!("\x1b[1;{modifier}{suffix}")
            } else {
                format!("\x1bO{suffix}")
            })
        }
        0x01000006 | 0x01000007 | 0x01000016 | 0x01000017 | 0x01000034..=0x0100003b => {
            let number = match key {
                0x01000006 => 2,
                0x01000007 => 3,
                0x01000016 => 5,
                0x01000017 => 6,
                _ => [15, 17, 18, 19, 20, 21, 23, 24][(key - 0x01000034) as usize],
            };
            Some(if modifier > 1 {
                format!("\x1b[{number};{modifier}~")
            } else {
                format!("\x1b[{number}~")
            })
        }
        _ => None,
    };
    if let Some(s) = sequence {
        // 导航键已经在 CSI 中编码修饰位；普通控制键的 Alt 使用 ESC 前缀。
        return if mods & 2 != 0 && key < 0x01000006 {
            [b"\x1b".as_slice(), s.as_bytes()].concat()
        } else {
            s.into_bytes()
        };
    }
    // Windows 把 AltGr 报成 Ctrl+Alt；此时系统已给出可打印字符（如德语布局 AltGr+Q = @），原样发送。
    if mods & 6 == 6 && text.chars().next().is_some_and(|c| !c.is_control()) {
        return text.as_bytes().to_vec();
    }
    let mut bytes = if mods & 4 != 0 {
        match key {
            0x41..=0x5a => vec![(key - 0x40) as u8],
            0x20 | 0x40 => vec![0],
            0x5b..=0x5f => vec![(key - 0x40) as u8],
            0x3f => vec![0x7f],
            _ => text.as_bytes().to_vec(),
        }
    } else {
        text.as_bytes().to_vec()
    };
    if mods & 2 != 0 && !bytes.is_empty() {
        bytes.insert(0, 0x1b);
    }
    bytes
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cursor_and_modifiers() {
        assert_eq!(encode(0x01000013, 0, "", TermMode::empty()), b"\x1b[A");
        assert_eq!(encode(0x01000013, 0, "", TermMode::APP_CURSOR), b"\x1bOA");
        assert_eq!(
            encode(0x01000012, 4, "", TermMode::APP_CURSOR),
            b"\x1b[1;5D"
        );
        assert_eq!(encode(0x01000010, 1, "", TermMode::empty()), b"\x1b[1;2H");
        assert_eq!(encode(0x01000017, 0, "", TermMode::empty()), b"\x1b[6~");
    }

    #[test]
    fn function_keys_and_controls() {
        for (key, expected) in [
            (0x01000030, "\x1bOP"),
            (0x01000034, "\x1b[15~"),
            (0x0100003b, "\x1b[24~"),
            (0x01000003, "\x7f"),
            (0x01000004, "\r"),
            (0x01000002, "\x1b[Z"),
        ] {
            assert_eq!(encode(key, 0, "", TermMode::empty()), expected.as_bytes());
        }
        assert_eq!(encode(b'C' as u32, 4, "c", TermMode::empty()), b"\x03");
        assert_eq!(encode(b'X' as u32, 2, "x", TermMode::empty()), b"\x1bx");
        assert_eq!(encode(b'@' as u32, 6, "@", TermMode::empty()), b"@"); // AltGr
        assert_eq!(
            encode(b'C' as u32, 6, "\x03", TermMode::empty()),
            b"\x1b\x03"
        ); // 真 Ctrl+Alt+C
        assert_eq!(encode(0, 0, "中文", TermMode::empty()), "中文".as_bytes());
        assert!(encode(0x01000020, 1, "", TermMode::empty()).is_empty());
    }
}
