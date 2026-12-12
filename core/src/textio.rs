//! 文本文件往返：BOM → 合法 UTF-8 → chardetng；不改变换行。
//! 带 UTF-16 BOM 的文本允许 NUL；其他文件仅检查前 8 KiB 的 NUL。

use std::fs;

use anyhow::{Context, Result, bail, ensure};
use chardetng::{EncodingDetector, Iso2022JpDetection, Utf8Detection};
use encoding_rs::{EncoderResult, Encoding, UTF_8, UTF_16BE, UTF_16LE};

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

/// 按 UTF-8 块增量编码后原子保存，编辑器可直接把磁盘文档分段写入。
pub fn write_chunks<I, S>(path: &str, chunks: I, encoding: &str, bom: bool) -> Result<String>
where
    I: IntoIterator<Item = S>,
    S: AsRef<str>,
{
    (|| {
        let mut writer = TextWriter::begin(path, encoding, bom)?;
        for chunk in chunks {
            writer.write_chunk(chunk.as_ref())?;
        }
        writer.finish()
    })()
    .with_context(|| format!("写入 {path} 失败"))
}

/// 持有一次保存的原子写入状态与跨块编码器。
pub struct TextWriter {
    encoding: &'static Encoding,
    output: Option<save_windows::StreamFile>,
    encoder: Option<encoding_rs::Encoder>,
}

impl TextWriter {
    pub fn begin(path: &str, label: &str, bom: bool) -> Result<Self> {
        let encoding = Encoding::for_label(label.as_bytes())
            .with_context(|| format!("不支持的编码：{label}"))?;
        let preamble: &[u8] = if !bom {
            &[]
        } else if encoding == UTF_8 {
            b"\xef\xbb\xbf"
        } else if encoding == UTF_16LE {
            b"\xff\xfe"
        } else if encoding == UTF_16BE {
            b"\xfe\xff"
        } else {
            bail!("{} 没有 BOM", encoding.name());
        };
        let mut output = save_windows::StreamFile::create(path)?;
        output.write(preamble)?;
        let encoder = (encoding != UTF_8 && encoding != UTF_16LE && encoding != UTF_16BE)
            .then(|| encoding.new_encoder());
        Ok(Self {
            encoding,
            output: Some(output),
            encoder,
        })
    }

    /// 把一个完整 UTF-8 文本块写入同一目标编码器。
    pub fn write_chunk(&mut self, text: &str) -> Result<()> {
        let output = self.output.as_mut().expect("写入流仍打开");
        if self.encoding == UTF_8 {
            return output.write(text.as_bytes());
        }
        if self.encoding == UTF_16LE || self.encoding == UTF_16BE {
            let mut bytes = Vec::with_capacity(text.len() * 2);
            for unit in text.encode_utf16() {
                bytes.extend_from_slice(&if self.encoding == UTF_16LE {
                    unit.to_le_bytes()
                } else {
                    unit.to_be_bytes()
                });
            }
            return output.write(&bytes);
        }
        let encoder = self.encoder.as_mut().expect("非 UTF 编码保留流式编码器");
        let mut encoded = Vec::with_capacity(
            encoder
                .max_buffer_length_from_utf8_without_replacement(text.len())
                .context("文本块超出编码器容量")?,
        );
        let (status, read) =
            encoder.encode_from_utf8_to_vec_without_replacement(text, &mut encoded, false);
        match status {
            EncoderResult::InputEmpty => {
                debug_assert_eq!(read, text.len());
                output.write(&encoded)
            }
            EncoderResult::Unmappable(ch) => {
                bail!("文本包含 {} 无法表示的字符：{ch}", self.encoding.name());
            }
            EncoderResult::OutputFull => unreachable!("已按编码器给出的最大长度分配缓冲"),
        }
    }

    /// 在 C++ 桥接边界验证编辑器提供的 UTF-8 字节。
    pub fn text_writer_chunk(&mut self, bytes: &[u8]) -> Result<()> {
        std::str::from_utf8(bytes)
            .context("编辑缓冲不是合法 UTF-8")
            .and_then(|text| self.write_chunk(text))
            .map_err(|error| anyhow::anyhow!("{error:#}"))
    }

    /// CXX 只传最外层的 Display；展开错误链以显示底层 Windows 错误。
    pub fn text_writer_finish(&mut self) -> Result<String> {
        self.finish().map_err(|error| anyhow::anyhow!("{error:#}"))
    }

    fn finish(&mut self) -> Result<String> {
        if let Some(encoder) = self.encoder.as_mut() {
            let mut encoded = Vec::with_capacity(64);
            let (status, read) =
                encoder.encode_from_utf8_to_vec_without_replacement("", &mut encoded, true);
            ensure!(read == 0, "{} 编码器消费了空输入", self.encoding.name());
            ensure!(
                status == EncoderResult::InputEmpty,
                "{} 编码结束失败",
                self.encoding.name()
            );
            self.output
                .as_mut()
                .expect("写入流仍打开")
                .write(&encoded)?;
        }
        self.encoder = None;
        self.output.take().expect("写入流只完成一次").finish()
    }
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

    enum Destination {
        New(PathBuf),
        Replace {
            target: PathBuf,
            temp: PathBuf,
            backup: PathBuf,
        },
    }

    pub(super) struct StreamFile {
        file: Option<File>,
        destination: Destination,
        preserve_on_drop: bool,
    }

    impl StreamFile {
        pub(super) fn create(path: &str) -> Result<Self> {
            match File::open(path) {
                Ok(file) => {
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
                    let file = File::create_new(&temp)
                        .with_context(|| format!("创建同目录临时文件 {} 失败", temp.display()))?;
                    Ok(Self {
                        file: Some(file),
                        destination: Destination::Replace {
                            target,
                            temp,
                            backup,
                        },
                        preserve_on_drop: false,
                    })
                }
                Err(error) if error.kind() == io::ErrorKind::NotFound => {
                    let target = PathBuf::from(path);
                    let file = File::options()
                        .write(true)
                        .create_new(true)
                        .open(&target)
                        .with_context(|| format!("创建新文件 {} 失败", target.display()))?;
                    Ok(Self {
                        file: Some(file),
                        destination: Destination::New(target),
                        preserve_on_drop: false,
                    })
                }
                Err(error) => Err(error).context("打开保存目标失败"),
            }
        }

        pub(super) fn write(&mut self, bytes: &[u8]) -> Result<()> {
            self.file
                .as_mut()
                .expect("尚未完成原子写入")
                .write_all(bytes)
                .context("写入临时文件失败")
        }

        pub(super) fn finish(mut self) -> Result<String> {
            let file = self.file.take().expect("尚未完成原子写入");
            if unsafe { FlushFileBuffers(file.as_raw_handle()) } == 0 {
                let error =
                    anyhow::Error::new(io::Error::last_os_error()).context("刷新临时文件失败");
                drop(file);
                return Err(self.cleanup(error));
            }
            drop(file);
            match &self.destination {
                Destination::New(_) => {
                    self.preserve_on_drop = true;
                    Ok(String::new())
                }
                Destination::Replace {
                    target,
                    temp,
                    backup,
                } => {
                    let target_w = wide(target);
                    let backup_w = wide(backup);
                    if unsafe {
                        ReplaceFileW(
                            target_w.as_ptr(),
                            wide(temp).as_ptr(),
                            backup_w.as_ptr(),
                            0,
                            ptr::null(),
                            ptr::null(),
                        )
                    } == 0
                    {
                        let error = io::Error::last_os_error();
                        if error.raw_os_error() == Some(ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 as i32)
                            && unsafe { MoveFileExW(backup_w.as_ptr(), target_w.as_ptr(), 0) } == 0
                        {
                            let restore_error = io::Error::last_os_error();
                            self.preserve_on_drop = true;
                            bail!(
                                "ReplaceFileW 失败：{error}；恢复原文件失败：{restore_error}；备份路径：{}；保留全部文件",
                                backup.display()
                            );
                        }
                        return Err(self
                            .cleanup(anyhow::Error::new(error).context("ReplaceFileW 替换失败")));
                    }
                    self.preserve_on_drop = true;
                    Ok(match fs::remove_file(backup) {
                        Ok(()) => String::new(),
                        Err(error) => format!(
                            "文件已保存，但删除备份失败：{error}；残留备份：{}",
                            backup.display()
                        ),
                    })
                }
            }
        }

        fn cleanup(&mut self, error: anyhow::Error) -> anyhow::Error {
            let path = match &self.destination {
                Destination::New(path) => path,
                Destination::Replace { temp, .. } => temp,
            };
            self.preserve_on_drop = true;
            cleanup(path, error)
        }
    }

    impl Drop for StreamFile {
        fn drop(&mut self) {
            if self.preserve_on_drop {
                return;
            }
            let path = match &self.destination {
                Destination::New(path) => path,
                Destination::Replace { temp, .. } => temp,
            };
            // 先关闭本次写入的句柄，再清理未提交的临时文件。
            drop(self.file.take());
            let _ = fs::remove_file(path);
        }
    }

    pub(super) fn write(path: &str, bytes: &[u8]) -> Result<String> {
        let mut output = StreamFile::create(path)?;
        output.write(bytes)?;
        output.finish()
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

    #[test]
    fn chunked_saves_match_all_document_encodings_and_keep_old_target_on_error() {
        let directory = tempfile::tempdir().unwrap();
        let text = "中文编码往返\r\n第二行🐦";
        let utf8 = directory.path().join("utf8.txt");
        write_chunks(
            &utf8.to_string_lossy(),
            ["中文", "编码往返\r\n", "第二行🐦"],
            "UTF-8",
            true,
        )
        .unwrap();
        assert_eq!(
            fs::read(&utf8).unwrap(),
            [b"\xef\xbb\xbf".as_slice(), text.as_bytes()].concat()
        );

        let le = directory.path().join("utf16le.txt");
        write_chunks(
            &le.to_string_lossy(),
            ["中文编码", "往返\r\n第二行🐦"],
            "UTF-16LE",
            true,
        )
        .unwrap();
        let expected_le = [
            b"\xff\xfe".as_slice(),
            &text
                .encode_utf16()
                .flat_map(u16::to_le_bytes)
                .collect::<Vec<_>>(),
        ]
        .concat();
        assert_eq!(fs::read(&le).unwrap(), expected_le);

        let gbk = directory.path().join("gbk.txt");
        write_chunks(&gbk.to_string_lossy(), ["中", "文"], "GBK", false).unwrap();
        assert_eq!(fs::read(&gbk).unwrap(), [0xd6, 0xd0, 0xce, 0xc4]);

        let iso_text = "日本語を分割して保存します";
        let expected_iso = encode(iso_text.as_bytes(), "ISO-2022-JP", false).unwrap();
        let iso = directory.path().join("stateful.txt");
        write_chunks(
            &iso.to_string_lossy(),
            ["日本", "語を", "分割して", "保存します"],
            "ISO-2022-JP",
            false,
        )
        .unwrap();
        assert_eq!(fs::read(&iso).unwrap(), expected_iso);

        fs::write(&gbk, b"keep existing bytes").unwrap();
        assert!(write_chunks(&gbk.to_string_lossy(), ["中文", "😀"], "GBK", false).is_err());
        assert_eq!(fs::read(&gbk).unwrap(), b"keep existing bytes");
    }
}
