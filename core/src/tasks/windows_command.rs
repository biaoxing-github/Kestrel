//! 批处理启动边界；普通程序仍由 alacritty 的 argv 引用处理。
//! 参数引用改写自 Rust 1.95.0 library/std/src/sys/args/windows.rs::append_bat_arg。
//! Copyright The Rust Project Contributors；MIT OR Apache-2.0。许可见 third_party/licenses/rust-1.95.0。
use anyhow::{Result, ensure};
use std::path::Path;

/// cmd 的双引号/%规则不同于 CRT，不能把 .cmd 当作普通 CreateProcess 可执行文件。
pub fn batch(command: &[String], interpreter: &str) -> Result<Vec<String>> {
    ensure!(
        !command[0].contains(['"', '\r', '\n']),
        "批处理路径包含无效字符"
    );
    let mut script = format!(
        "\"\"{}\"",
        Path::new(&command[0]).to_string_lossy().replace('/', "\\")
    );
    for arg in &command[1..] {
        ensure!(!arg.contains(['\r', '\n']), "批处理参数不能包含换行");
        script.push_str(" \"");
        let mut backslashes = 0;
        for ch in arg.chars() {
            if ch == '\\' {
                backslashes += 1;
            } else {
                if ch == '"' {
                    script.extend(std::iter::repeat_n('\\', backslashes));
                    script.push('"');
                } else if ch == '%' {
                    script.push_str("%%cd:~,");
                }
                backslashes = 0;
            }
            script.push(ch);
        }
        script.extend(std::iter::repeat_n('\\', backslashes));
        script.push('"');
    }
    script.push('"');
    Ok(vec![
        interpreter.into(),
        "/d".into(),
        "/s".into(),
        "/e:ON".into(),
        "/v:OFF".into(),
        "/c".into(),
        script,
    ])
}
