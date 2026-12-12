//! 不可变 UTF-8 磁盘快照；扫描和解码只保留固定大小缓冲，原文件外改不污染编辑内容。
use anyhow::{Context, Result, ensure};
use chardetng::{EncodingDetector, Iso2022JpDetection, Utf8Detection};
use encoding_rs::{CoderResult, Encoding, UTF_16BE, UTF_16LE};
use std::{
    fs::File,
    io::{Read, Seek, SeekFrom, Write},
};

/// 合并连续读写；Scintilla 仍在块内每 64 KiB 建字节检查点。
const SNAPSHOT_CHUNK: usize = 512 * 1024;

/// 快照所有权留在加载调用栈；Scintilla 打开共享删除句柄后即可删除文件名。
pub struct DiskSnapshot {
    pub file: tempfile::TempPath,
    path: String,
    skip: u64,
    pub encoding: String,
    pub bom: bool,
    pub lossy: bool,
    pub eol: u32,
}
impl DiskSnapshot {
    /// 跨语言只借用路径及编码，快照生命周期由调用方持有。
    pub fn snapshot_path(&self) -> &str {
        &self.path
    }
    pub fn snapshot_skip(&self) -> u64 {
        self.skip
    }
    pub fn snapshot_encoding(&self) -> &str {
        &self.encoding
    }
    pub fn snapshot_bom(&self) -> bool {
        self.bom
    }
    pub fn snapshot_lossy(&self) -> bool {
        self.lossy
    }
    pub fn snapshot_eol(&self) -> u32 {
        self.eol
    }

    /// 返回解码后 UTF-8 长度，供编辑器恢复字节偏移光标。
    pub fn utf8_len(&self) -> Result<u64> {
        Ok(std::fs::metadata(&self.file)?.len() - self.skip)
    }

    /// 检查偏移是否落在 UTF-8 字符边界；读取单字节，不把快照装入内存。
    pub fn is_utf8_boundary(&self, position: u64) -> Result<bool> {
        let length = self.utf8_len()?;
        if position > length {
            return Ok(false);
        }
        if position == length {
            return Ok(true);
        }
        let mut file = File::open(&self.file)?;
        file.seek(SeekFrom::Start(position + self.skip))?;
        let mut byte = [0u8; 1];
        file.read_exact(&mut byte)?;
        Ok(byte[0] & 0xc0 != 0x80)
    }
}

/// 只在无 BOM 且 UTF-8 校验失败时探测旧编码；始终读取同一份不可变快照。
fn detect_legacy(file: &mut File, bytes: &mut [u8]) -> Result<&'static Encoding> {
    file.rewind()?;
    let mut detector = EncodingDetector::new(Iso2022JpDetection::Allow);
    loop {
        let n = file.read(bytes)?;
        detector.feed(&bytes[..n], n == 0);
        if n == 0 {
            return Ok(detector.guess(None, Utf8Detection::Deny));
        }
    }
}

/// 复制源文件时校验 UTF-8 和换行，常见文本不再同时运行旧编码探测器。
pub fn read(path: &str) -> Result<DiskSnapshot> {
    read_indexed(path, |_: &mut (), _| Ok(())).map(|(snapshot, ())| snapshot)
}

/// 将快照正文按原顺序借给索引器。若 UTF-8 校验中途失败，丢弃试建索引，
/// 改为索引最终转码字节；文件前缀的 BOM 不占用编辑器中的偏移。
pub fn read_indexed<T: Default>(
    path: &str,
    mut append: impl FnMut(&mut T, &[u8]) -> Result<()>,
) -> Result<(DiskSnapshot, T)> {
    let mut source = File::open(path).with_context(|| format!("打开 {path} 失败"))?;
    let mut raw = tempfile::NamedTempFile::new()?;
    let file = raw.as_file_mut();
    let mut bytes = vec![0u8; SNAPSHOT_CHUNK];
    let mut prefix = Vec::with_capacity(8192);
    Read::by_ref(&mut source)
        .take(8192)
        .read_to_end(&mut prefix)?;
    let detected = Encoding::for_bom(&prefix);
    let utf16 = detected.is_some_and(|(enc, _)| enc == UTF_16LE || enc == UTF_16BE);
    ensure!(
        utf16 || !prefix.contains(&0),
        "二进制文件不按文本打开：{path}"
    );
    let mut utf8_valid = !utf16;
    let mut index = T::default();
    let mut bom_bytes = detected.map_or(0, |(_, size)| size);
    let mut utf8_pending = Vec::with_capacity(4);
    let mut joined = Vec::new();
    let mut raw_eol = None;
    let mut raw_pending_cr = false;
    let mut source = std::io::Cursor::new(prefix).chain(source);
    loop {
        let n = source.read(&mut bytes)?;
        let chunk = &bytes[..n];
        if n == 0 {
            break;
        }
        file.write_all(chunk)?;
        if utf8_valid {
            let input = if utf8_pending.is_empty() {
                chunk
            } else {
                joined.clear();
                joined.extend_from_slice(&utf8_pending);
                joined.extend_from_slice(chunk);
                &joined
            };
            match std::str::from_utf8(input) {
                Ok(_) => utf8_pending.clear(),
                Err(error) if error.error_len().is_none() => {
                    utf8_pending.clear();
                    utf8_pending.extend_from_slice(&input[error.valid_up_to()..]);
                }
                Err(_) => {
                    utf8_valid = false;
                    utf8_pending.clear();
                }
            }
            if utf8_valid {
                // 首块来自已读好的文件前缀，包含完整 BOM。
                append(&mut index, &chunk[bom_bytes..])?;
                bom_bytes = 0;
            }
        }
        if raw_eol.is_none() {
            for &ch in chunk {
                if raw_pending_cr {
                    raw_eol = Some(if ch == b'\n' { 0 } else { 1 });
                    break;
                }
                if ch == b'\r' {
                    raw_pending_cr = true;
                } else if ch == b'\n' {
                    raw_eol = Some(2);
                    break;
                }
            }
        }
    }
    // 与小文件相同：BOM 优先，否则完整 UTF-8 优先，再采用同一探测器。
    let valid_utf8 = utf8_valid && utf8_pending.is_empty();
    let (encoding, skip) = match detected {
        Some(bom) => bom,
        None if valid_utf8 => (encoding_rs::UTF_8, 0),
        None => (detect_legacy(file, &mut bytes)?, 0),
    };
    if encoding == encoding_rs::UTF_8 && valid_utf8 {
        let file = raw.into_temp_path();
        let path = file.to_str().context("快照路径不是 Unicode")?.to_owned();
        let snapshot = DiskSnapshot {
            file,
            path,
            skip: skip as u64,
            encoding: encoding.name().into(),
            bom: skip != 0,
            lossy: false,
            eol: raw_eol.unwrap_or(if raw_pending_cr { 1 } else { 2 }),
        };
        return Ok((snapshot, index));
    }
    index = T::default();
    let mut decoder = encoding.new_decoder_without_bom_handling();
    file.seek(SeekFrom::Start(skip as u64))?;
    let mut decoded = tempfile::NamedTempFile::new()?;
    let mut output = vec![0u8; 262144];
    let mut lossy = false;
    let mut eol = None;
    let mut pending_cr = false;
    loop {
        let n = file.read(&mut bytes)?;
        let mut input = &bytes[..n];
        loop {
            let (status, read, written, errors) =
                decoder.decode_to_utf8(input, &mut output, n == 0);
            lossy |= errors;
            let text = &output[..written];
            if eol.is_none() {
                for &ch in text {
                    if pending_cr {
                        eol = Some(if ch == b'\n' { 0 } else { 1 });
                        break;
                    }
                    if ch == b'\r' {
                        pending_cr = true;
                    } else if ch == b'\n' {
                        eol = Some(2);
                        break;
                    }
                }
            }
            decoded.write_all(text)?;
            if !text.is_empty() {
                append(&mut index, text)?;
            }
            input = &input[read..];
            if status == CoderResult::InputEmpty {
                break;
            }
        }
        if n == 0 {
            break;
        }
    }
    decoded.flush()?;
    let file = decoded.into_temp_path();
    let path = file.to_str().context("快照路径不是 Unicode")?.to_owned();
    let snapshot = DiskSnapshot {
        file,
        path,
        skip: 0,
        encoding: encoding.name().into(),
        bom: skip != 0,
        lossy,
        eol: eol.unwrap_or(if pending_cr { 1 } else { 2 }),
    };
    Ok((snapshot, index))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    #[test]
    fn disk_snapshots_match_text_loading_across_decoder_boundaries() {
        let directory = tempfile::tempdir().unwrap();
        // 前 8 KiB 单独检查二进制标记，覆盖后续块末的不完整字符与换行。
        let mut split_utf8 = vec![b'a'; 8192 + SNAPSHOT_CHUNK - 1];
        split_utf8.extend_from_slice("😀\r\n".as_bytes());
        let mut split_crlf = vec![b'x'; 8192 + SNAPSHOT_CHUNK - 1];
        split_crlf.extend_from_slice(b"\r\nlast\r");
        let mut utf16le = b"\xff\xfe".to_vec();
        utf16le.extend("中文🐦\r\n".encode_utf16().flat_map(u16::to_le_bytes));
        let mut utf16be = b"\xfe\xff".to_vec();
        utf16be.extend("中文🐦\r\n".encode_utf16().flat_map(u16::to_be_bytes));
        for (name, bytes) in [
            ("utf8", split_utf8),
            ("crlf", split_crlf),
            (
                "utf8bom",
                [b"\xef\xbb\xbf".as_slice(), "带 BOM 的 UTF-8".as_bytes()].concat(),
            ),
            ("utf16le", utf16le),
            ("utf16be", utf16be),
            ("legacy", b"\xd6\xd0\xce\xc4\xd6\xd0\xce\xc4".to_vec()),
            (
                "late-invalid",
                [vec![b'a'; 75_000], vec![0xe4, 0xb8]].concat(),
            ),
            ("lossy", b"\xef\xbb\xbfvalid\xff".to_vec()),
            ("ascii", b"plain ascii text\r\n".to_vec()),
            ("ascii-escape", b"\x1b$B$3$s$K$A$O\x1b(B\n".to_vec()),
            ("late-nul", [vec![b'a'; 8192], vec![0, b'b']].concat()),
        ] {
            let source = directory.path().join(format!("{name}.txt"));
            fs::write(&source, &bytes).unwrap();
            let ordinary = crate::textio::read(source.to_str().unwrap()).unwrap();
            let (snapshot, indexed) =
                read_indexed(source.to_str().unwrap(), |seen: &mut Vec<u8>, chunk| {
                    seen.extend_from_slice(chunk);
                    Ok(())
                })
                .unwrap();
            assert_eq!(indexed, ordinary.text.as_bytes(), "{name} indexed bytes");
            assert_eq!(snapshot.encoding, ordinary.encoding, "{name} encoding");
            assert_eq!(snapshot.bom, ordinary.bom, "{name} BOM");
            assert_eq!(snapshot.lossy, ordinary.lossy, "{name} lossy state");
            assert_eq!(snapshot.eol, ordinary_eol(&ordinary.text), "{name} EOL");
            assert_eq!(
                snapshot_bytes(&snapshot),
                ordinary.text.as_bytes(),
                "{name} UTF-8 bytes"
            );
            fs::write(&source, b"replaced after snapshot").unwrap();
            assert_eq!(
                snapshot_bytes(&snapshot),
                ordinary.text.as_bytes(),
                "{name} snapshot immutability"
            );
        }
    }

    fn snapshot_bytes(snapshot: &DiskSnapshot) -> Vec<u8> {
        let mut file = File::open(snapshot.snapshot_path()).unwrap();
        file.seek(SeekFrom::Start(snapshot.snapshot_skip()))
            .unwrap();
        let mut bytes = Vec::new();
        file.read_to_end(&mut bytes).unwrap();
        bytes
    }

    fn ordinary_eol(text: &str) -> u32 {
        match text.find(['\r', '\n']) {
            Some(at) if text[at..].starts_with("\r\n") => 0,
            Some(at) if text[at..].starts_with('\r') => 1,
            _ => 2,
        }
    }
}
