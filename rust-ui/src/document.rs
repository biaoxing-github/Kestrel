//! 磁盘与编辑器契约；正文、撤销和选区由 Scintilla 持有。
use anyhow::{Context, Result, bail};
use kestrel_core::textio;
use serde_json::{Value, json};
use std::{
    fs,
    path::{Path, PathBuf},
    time::SystemTime,
};

pub(crate) fn path_text(path: &Path) -> String {
    path.to_string_lossy().replace('\\', "/")
}

/// 规范化入口路径，避免为同一文件创建两个标签，也不把 Win32 前缀交给子进程。
pub(crate) fn real_path(path: &Path) -> Result<PathBuf> {
    let result = path.canonicalize()?;
    let shown = result.to_string_lossy();
    if let Some(name) = shown.strip_prefix(r"\\?\UNC\") {
        Ok(PathBuf::from(format!(r"\\{name}")))
    } else if let Some(name) = shown.strip_prefix(r"\\?\") {
        Ok(PathBuf::from(name))
    } else {
        Ok(result)
    }
}

pub(crate) fn label(path: &Path) -> String {
    path.file_name()
        .unwrap_or(path.as_os_str())
        .to_string_lossy()
        .into_owned()
}

/// 监听事件的大小写和分隔符可能与打开文件时不同；只重映射完整路径段。
pub(crate) fn moved_path(path: &Path, old: &Path, new: &Path) -> Option<PathBuf> {
    let mut parts = path.components();
    for prefix in old.components() {
        let part = parts.next()?;
        if part != prefix
            && part.as_os_str().to_string_lossy().to_lowercase()
                != prefix.as_os_str().to_string_lossy().to_lowercase()
        {
            return None;
        }
    }
    let suffix = parts.as_path();
    Some(if suffix.as_os_str().is_empty() {
        new.to_owned()
    } else {
        new.join(suffix)
    })
}

pub(crate) fn lsp_position(line: usize, prefix: &str) -> Value {
    json!({"line":line, "character":prefix.encode_utf16().count()})
}

/// 拒绝越界或落在 UTF-16 代理对中间的服务端位置。
pub(crate) fn utf16_byte_offset(text: &str, offset: usize) -> Option<usize> {
    let mut remaining = offset;
    for (byte, ch) in text.char_indices() {
        if remaining == 0 {
            return Some(byte);
        }
        remaining = remaining.checked_sub(ch.len_utf16())?;
    }
    (remaining == 0).then_some(text.len())
}

#[derive(Clone, Copy, serde::Serialize, serde::Deserialize)]
pub(crate) enum Ending {
    Lf,
    CrLf,
    Cr,
}

impl Ending {
    pub fn detect(value: &str) -> Self {
        match value.find(['\n', '\r']) {
            Some(at) if value[at..].starts_with("\r\n") => Self::CrLf,
            Some(at) if value[at..].starts_with('\r') => Self::Cr,
            _ => Self::Lf,
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            Self::Lf => "LF",
            Self::CrLf => "CRLF",
            Self::Cr => "CR",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub(crate) struct Stamp {
    pub len: u64,
    pub(crate) modified: SystemTime,
}

impl Stamp {
    pub fn read(path: &Path) -> Result<Self> {
        let info = fs::metadata(path).with_context(|| format!("读取 {} 失败", path.display()))?;
        Ok(Self {
            len: info.len(),
            modified: info.modified()?,
        })
    }
}

pub(crate) struct DiskFile {
    pub text: String,
    pub snapshot: Option<kestrel_core::disk_snapshot::DiskSnapshot>,
    pub encoding: String,
    pub bom: bool,
    pub readonly: bool,
    pub large: bool,
    pub stamp: Stamp,
}

pub(crate) const PLAIN_TEXT_BYTES: u64 = 10 * 1024 * 1024;

impl DiskFile {
    /// 大文件转成固定 UTF-8 快照；正文由编辑控件按可见区域读取。
    pub fn read(path: &Path, stamp: Stamp, force_readonly: bool) -> Result<Self> {
        let large = stamp.len > PLAIN_TEXT_BYTES;
        if large {
            let snapshot = kestrel_core::disk_snapshot::read(&path_text(path))?;
            return Ok(Self {
                stamp,
                text: String::new(),
                encoding: snapshot.encoding.clone(),
                bom: snapshot.bom,
                readonly: snapshot.lossy || force_readonly,
                large,
                snapshot: Some(snapshot),
            });
        }
        let loaded = textio::read(&path_text(path))?;
        if loaded.binary {
            bail!("二进制文件不按文本打开：{}", path.display());
        }
        Ok(Self {
            stamp,
            text: loaded.text,
            encoding: loaded.encoding,
            bom: loaded.bom,
            readonly: loaded.lossy || force_readonly,
            large,
            snapshot: None,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn columns_match_utf16_and_reject_partial_surrogates() {
        let text = "a🐦测试";
        assert_eq!(utf16_byte_offset(text, 2), None);
        assert_eq!(utf16_byte_offset(text, 4), Some(8));
        assert_eq!(utf16_byte_offset(text, 6), None);
        assert_eq!(lsp_position(7, &text[..8]), json!({"line":7,"character":4}));
    }

    #[test]
    fn first_eol_determines_new_lines_without_changing_disk_bytes() {
        let text = "a\r\n测试\nother\r";
        assert_eq!(Ending::detect(text).label(), "CRLF");
    }
}
