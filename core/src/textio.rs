//! 文本文件往返：BOM → 合法 UTF-8 → chardetng；不改变换行。
//! 带 UTF-16 BOM 的文本允许 NUL；其他文件仅检查前 8 KiB 的 NUL。

use std::fs;

use anyhow::{Context, Result, bail, ensure};
use chardetng::{EncodingDetector, Iso2022JpDetection, Utf8Detection};
use encoding_rs::{Encoding, UTF_8, UTF_16BE, UTF_16LE};

/// 只把 UTF-8 解码结果交给 Scintilla；编码/BOM 元数据由 EditorView 保存。
pub struct LoadedFile {
    pub text: String,
    pub encoding: String,
    pub bom: bool,
    pub lossy: bool,
    pub binary: bool,
}

/// 读取不做换行归一化；I/O 错误保留路径上下文，由用户动作入口显示。
pub fn read(path: &str) -> Result<LoadedFile> {
    let bytes = fs::read(path).with_context(|| format!("读取 {path} 失败"))?;
    Ok(decode(bytes))
}

fn decode(mut bytes: Vec<u8>) -> LoadedFile {
    let detected_bom = Encoding::for_bom(&bytes);
    let utf16 = detected_bom.is_some_and(|(enc, _)| enc == UTF_16LE || enc == UTF_16BE);
    let binary = is_binary(&bytes, utf16);
    if binary {
        return LoadedFile {
            text: String::new(),
            encoding: String::new(),
            bom: false,
            lossy: false,
            binary: true,
        };
    }
    // 合法 UTF-8 直接转移 Vec 所有权；BOM 和非法 UTF-8 仍按原判定解码。
    if detected_bom.is_none_or(|(encoding, _)| encoding == UTF_8) {
        let skip = detected_bom.map_or(0, |(_, skip)| skip);
        bytes = match String::from_utf8(bytes) {
            Ok(mut text) => {
                text.drain(..skip);
                return LoadedFile {
                    text,
                    encoding: UTF_8.name().into(),
                    bom: skip != 0,
                    lossy: false,
                    binary: false,
                };
            }
            Err(error) => error.into_bytes(),
        };
    }
    let (encoding, skip) = detected_bom.unwrap_or_else(|| {
        let mut detector = EncodingDetector::new(Iso2022JpDetection::Allow);
        detector.feed(&bytes, true);
        (detector.guess(None, Utf8Detection::Deny), 0)
    });
    decode_as(&bytes, encoding, skip, false)
}

/// 自动探测和 Git 显式编码共用相同的字节判定及解码结果构造。
fn is_binary(bytes: &[u8], utf16: bool) -> bool {
    !utf16 && bytes[..bytes.len().min(8192)].contains(&0)
}

fn decode_as(bytes: &[u8], encoding: &'static Encoding, skip: usize, binary: bool) -> LoadedFile {
    let (text, lossy) = if binary {
        (std::borrow::Cow::Borrowed(""), false)
    } else {
        encoding.decode_without_bom_handling(&bytes[skip..])
    };
    LoadedFile {
        text: text.into_owned(),
        encoding: encoding.name().to_owned(),
        bom: skip != 0,
        lossy,
        binary,
    }
}

/// Git 已按工作树过滤输出字节；这里沿用文档编码，不能再自动探测另一种编码。
pub(crate) fn decode_with_encoding(bytes: &[u8], encoding: &str) -> Result<LoadedFile> {
    let encoding = Encoding::for_label(encoding.as_bytes()).context("未知文档编码")?;
    let bom = Encoding::for_bom(bytes);
    ensure!(
        bom.is_none_or(|(enc, _)| enc == encoding),
        "基准 BOM 与文档编码不一致"
    );
    let skip = bom.map_or(0, |(_, skip)| skip);
    let utf16 = encoding == UTF_16LE || encoding == UTF_16BE;
    let decoded = decode_as(bytes, encoding, skip, is_binary(bytes, utf16));
    ensure!(!decoded.lossy, "基准无法按 {} 无损解码", encoding.name());
    Ok(decoded)
}

/// 编码全部成功后才落盘；已有文件安全替换，新文件直接写入，错误由保存入口显示。
pub fn write(path: &str, utf8: &[u8], encoding: &str, bom: bool) -> Result<String> {
    let bytes = encode(utf8, encoding, bom)?;
    save_windows::write(path, &bytes).with_context(|| format!("写入 {path} 失败"))
}

// Win32 资源和失败恢复只属于文件写入，不暴露新的跨语言接口。
mod save_windows {
    use anyhow::{Context, Result, bail, ensure};
    use std::ffi::OsString;
    use std::fs::{self, File};
    use std::io::{self, Write};
    use std::os::windows::ffi::{OsStrExt, OsStringExt};
    use std::os::windows::io::AsRawHandle;
    use std::path::{Path, PathBuf};
    use std::ptr;
    use std::time::{SystemTime, UNIX_EPOCH};
    use windows_sys::Win32::Foundation::ERROR_UNABLE_TO_MOVE_REPLACEMENT_2;
    use windows_sys::Win32::Storage::FileSystem::{
        BY_HANDLE_FILE_INFORMATION, FlushFileBuffers, GetFileInformationByHandle,
        GetFinalPathNameByHandleW, MoveFileExW, ReplaceFileW,
    };

    fn wide(path: &Path) -> Vec<u16> {
        path.as_os_str().encode_wide().chain(Some(0)).collect()
    }

    // 句柄跟随符号链接；最终路径及链接数从同一目标获取，替换前关闭句柄。
    fn final_target(file: &File) -> Result<PathBuf> {
        let mut info = BY_HANDLE_FILE_INFORMATION::default();
        let handle = file.as_raw_handle();
        if unsafe { GetFileInformationByHandle(handle, &mut info) } == 0 {
            return Err(io::Error::last_os_error()).context("读取文件链接数失败");
        }
        ensure!(
            info.nNumberOfLinks <= 1,
            "该文件有多个硬链接，安全保存会断开链接，已取消保存"
        );
        let capacity = unsafe { GetFinalPathNameByHandleW(handle, ptr::null_mut(), 0, 0) };
        if capacity == 0 {
            return Err(io::Error::last_os_error()).context("解析最终文件路径失败");
        }
        let mut buffer = vec![0u16; capacity as usize];
        let length = unsafe { GetFinalPathNameByHandleW(handle, buffer.as_mut_ptr(), capacity, 0) };
        if length == 0 {
            return Err(io::Error::last_os_error()).context("解析最终文件路径失败");
        }
        ensure!(length < capacity, "解析最终文件路径期间路径发生变化");
        buffer.truncate(length as usize);
        Ok(OsString::from_wide(&buffer).into())
    }

    // 清理失败同样保留原始保存错误，并给出残留文件位置，不吞掉错误。
    fn cleanup(temp: &Path, error: anyhow::Error) -> anyhow::Error {
        match fs::remove_file(temp) {
            Ok(()) => error,
            Err(cleanup_error) => error.context(format!(
                "清理临时文件 {} 失败：{cleanup_error}",
                temp.display()
            )),
        }
    }

    pub(super) fn write(path: &str, bytes: &[u8]) -> Result<String> {
        let file = match File::open(path) {
            Ok(file) => file,
            Err(error) if error.kind() == io::ErrorKind::NotFound => {
                fs::write(path, bytes).context("写入新文件失败")?;
                return Ok(String::new());
            }
            Err(error) => return Err(error).context("打开保存目标失败"),
        };
        let target = final_target(&file)?;
        drop(file);
        let parent = target.parent().expect("最终文件路径为绝对路径");
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("Windows 系统时间晚于 Unix 纪元")
            .as_nanos();
        let stem = format!(".kestrel-save-{}-{nonce}", std::process::id());
        let temp = parent.join(format!("{stem}.tmp"));
        let backup = parent.join(format!("{stem}.bak"));
        let mut replacement = File::create_new(&temp)
            .with_context(|| format!("创建同目录临时文件 {} 失败", temp.display()))?;
        let written = (|| -> Result<()> {
            replacement.write_all(bytes).context("写入临时文件失败")?;
            if unsafe { FlushFileBuffers(replacement.as_raw_handle()) } == 0 {
                return Err(io::Error::last_os_error()).context("刷新临时文件失败");
            }
            Ok(())
        })();
        // ReplaceFileW 需要独占打开 replacement，写入句柄必须先关闭。
        drop(replacement);
        if let Err(error) = written {
            return Err(cleanup(&temp, error));
        }
        let target_w = wide(&target);
        let backup_w = wide(&backup);
        if unsafe {
            ReplaceFileW(
                target_w.as_ptr(),
                wide(&temp).as_ptr(),
                backup_w.as_ptr(),
                0,
                ptr::null(),
                ptr::null(),
            )
        } == 0
        {
            let error = io::Error::last_os_error();
            // 总传备份名：1176/其他失败原文件保留；1177 原文件已移动到 backup。
            if error.raw_os_error() == Some(ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 as i32)
                && unsafe { MoveFileExW(backup_w.as_ptr(), target_w.as_ptr(), 0) } == 0
            {
                let restore_error = io::Error::last_os_error();
                bail!(
                    "ReplaceFileW 失败：{error}；恢复原文件失败：{restore_error}；备份路径：{}；保留全部文件",
                    backup.display()
                );
            }
            return Err(cleanup(
                &temp,
                anyhow::Error::new(error).context("ReplaceFileW 替换失败"),
            ));
        }
        // ReplaceFileW已经提交新正文，备份清理失败不能将已保存的文档误报为失败。
        Ok(match fs::remove_file(&backup) {
            Ok(()) => String::new(),
            Err(error) => format!(
                "文件已保存，但删除备份失败：{error}；残留备份：{}",
                backup.display()
            ),
        })
    }
}

fn encode(utf8: &[u8], encoding: &str, bom: bool) -> Result<Vec<u8>> {
    let text = std::str::from_utf8(utf8).context("编辑缓冲不是合法 UTF-8")?;
    let Some(encoding) = Encoding::for_label(encoding.as_bytes()) else {
        bail!("不支持的编码：{encoding}");
    };
    let mut bytes = Vec::new();
    if bom {
        if encoding == UTF_8 {
            bytes.extend_from_slice(b"\xef\xbb\xbf");
        } else if encoding == UTF_16LE {
            bytes.extend_from_slice(b"\xff\xfe");
        } else if encoding == UTF_16BE {
            bytes.extend_from_slice(b"\xfe\xff");
        } else {
            bail!("{} 没有 BOM", encoding.name());
        }
    }
    if encoding == UTF_16LE || encoding == UTF_16BE {
        // encoding_rs 的 UTF-16 编码器会输出 UTF-8，必须显式输出对应字节序的 u16。
        for unit in text.encode_utf16() {
            bytes.extend_from_slice(&if encoding == UTF_16LE {
                unit.to_le_bytes()
            } else {
                unit.to_be_bytes()
            });
        }
    } else {
        let (encoded, _, errors) = encoding.encode(text);
        ensure!(!errors, "文本包含 {} 无法表示的字符", encoding.name());
        bytes.extend_from_slice(&encoded);
    }
    Ok(bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn explicit_document_encoding() {
        for (bytes, encoding, expected) in [
            (b"\xef\xbb\xbfhello\r\n".as_slice(), "UTF-8", "hello\r\n"),
            (b"\xd6\xd0\xce\xc4".as_slice(), "GBK", "中文"),
            (b"\xff\xfe\x2d\x4e\x87\x65".as_slice(), "UTF-16LE", "中文"),
            (b"\x4e\x2d\x65\x87".as_slice(), "UTF-16BE", "中文"),
        ] {
            let decoded = decode_with_encoding(bytes, encoding).unwrap();
            assert_eq!(decoded.text, expected);
            assert!(!decoded.binary && !decoded.lossy);
        }
        assert!(decode_with_encoding(b"\xff\xfea\0", "UTF-8").is_err());
        assert!(decode_with_encoding(b"\xff", "UTF-8").is_err());
        assert!(decode_with_encoding(b"a\0b", "UTF-8").unwrap().binary);
    }
    use encoding_rs::GBK;

    const TEXT: &str = "中文编码往返测试：你好，世界！\r\n第二行 CRLF 保持不变。\r\n";

    #[test]
    fn round_trips_are_byte_identical() {
        // 样例独立构造（标准库 / GBK 编码表），不用被测 encode 生成期望值；含代理对和 CRLF。
        let text = format!("{TEXT}😀");
        let gbk = GBK.encode(TEXT).0.into_owned();
        let le = [0xff, 0xfe]
            .into_iter()
            .chain(text.encode_utf16().flat_map(u16::to_le_bytes))
            .collect::<Vec<_>>();
        let be = [0xfe, 0xff]
            .into_iter()
            .chain(text.encode_utf16().flat_map(u16::to_be_bytes))
            .collect::<Vec<_>>();
        let utf8_bom = [b"\xef\xbb\xbf".as_slice(), text.as_bytes()].concat();
        for (bytes, encoding, bom) in [
            (text.as_bytes(), "UTF-8", false),
            (&utf8_bom[..], "UTF-8", true),
            (&gbk[..], "GBK", false),
            (&le[..], "UTF-16LE", true),
            (&be[..], "UTF-16BE", true),
        ] {
            let loaded = decode(bytes.to_vec());
            assert_eq!(
                (loaded.encoding.as_str(), loaded.bom, loaded.lossy),
                (encoding, bom, false)
            );
            let back = encode(loaded.text.as_bytes(), &loaded.encoding, loaded.bom).unwrap();
            assert_eq!(back, bytes, "{encoding}");
        }
    }

    #[test]
    fn binary_probe_is_limited_to_first_8k() {
        assert!(decode(b"abc\0def".to_vec()).binary);
        let mut bytes = vec![b'a'; 8192];
        bytes.push(0);
        let size = bytes.len();
        let loaded = decode(bytes);
        assert!(!loaded.binary);
        assert_eq!(loaded.text.len(), size);
    }

    #[test]
    fn malformed_bom_text_reports_lossy() {
        assert!(decode(b"\xef\xbb\xbf\xff".to_vec()).lossy);
        assert!(decode(b"\xff\xfe\x00\xd8".to_vec()).lossy);
    }

    #[test]
    fn empty_and_mixed_eol_are_unchanged() {
        for bytes in [b"".as_slice(), b"a\r\nb\nc\r"] {
            let file = decode(bytes.to_vec());
            assert_eq!(
                encode(file.text.as_bytes(), &file.encoding, file.bom).unwrap(),
                bytes
            );
        }
    }

    #[test]
    fn invalid_save_inputs_are_errors() {
        assert!(encode(b"\xff", "UTF-8", false).is_err());
        assert!(encode(b"abc", "not-an-encoding", false).is_err());
        assert!(encode("😀".as_bytes(), "GBK", false).is_err());
    }
}
