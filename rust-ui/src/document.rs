//! 磁盘与编辑器契约；正文、撤销和选区由 Scintilla 持有。
use crate::editor::DiskIndex;
use anyhow::{Context, Result, bail};
use kestrel_core::textio;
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

/// 行后位置按 LSP 截到行末，代理对中间不是有效的字节位置。
pub(crate) fn utf16_byte_offset(text: &str, offset: usize) -> Option<usize> {
    let mut remaining = offset;
    for (byte, ch) in text.char_indices() {
        if remaining == 0 {
            return Some(byte);
        }
        remaining = remaining.checked_sub(ch.len_utf16())?;
    }
    Some(text.len())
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
    /// 索引与其来源快照一起交付，避免切换文件或重载时错配。
    pub snapshot: Option<(kestrel_core::disk_snapshot::DiskSnapshot, DiskIndex)>,
    pub encoding: String,
    pub bom: bool,
    pub readonly: bool,
    pub large: bool,
    pub stamp: Stamp,
}

pub(crate) const PLAIN_TEXT_BYTES: u64 = 10 * 1024 * 1024;

/// 存储策略与服务阈值分开：中等纯文本不必同时持有控件正文、逐字节样式和后台镜像。
fn use_snapshot(path: &Path, size: u64) -> bool {
    size > PLAIN_TEXT_BYTES
        || (size >= 4 * 1024 * 1024 && crate::editor::language(path) == "plaintext")
}

/// 只提前准备启动时明确指定、无需确认的磁盘文档。结果只交给第一帧。
pub(crate) struct StartupRead {
    path: PathBuf,
    stamp: Stamp,
    worker: std::thread::JoinHandle<Result<DiskFile>>,
}

impl StartupRead {
    /// 预判失败时仍走正常打开入口，由它报告路径、权限和文件类型错误。
    pub fn start(path: &Path, limit: u64) -> Option<Self> {
        let info = fs::metadata(path).ok()?;
        if !info.is_file() || !use_snapshot(path, info.len()) || info.len() > limit {
            return None;
        }
        let stamp = Stamp {
            len: info.len(),
            modified: info.modified().ok()?,
        };
        let path = real_path(path).ok()?;
        let source = path.clone();
        let worker = std::thread::Builder::new()
            .name("startup-file".into())
            .spawn(move || {
                startup_mark!("snapshot start");
                let result = DiskFile::read(&source, stamp, false);
                startup_mark!("snapshot indexed");
                result
            })
            .expect("创建启动文件预读线程");
        Some(Self {
            path,
            stamp,
            worker,
        })
    }

    /// 启动过程中可能收到转发请求、切换目标或发生外部改写，旧结果不能装入新文档。
    pub fn take_for(self, path: &Path, stamp: Stamp) -> Option<Result<DiskFile>> {
        (self.path == path && self.stamp == stamp)
            .then(|| self.worker.join().expect("启动文件预读线程异常退出"))
    }
}

impl DiskFile {
    /// 大文件转成固定 UTF-8 快照；正文由编辑控件按可见区域读取。
    pub fn read(path: &Path, stamp: Stamp, force_readonly: bool) -> Result<Self> {
        let large = stamp.len > PLAIN_TEXT_BYTES;
        if use_snapshot(path, stamp.len) {
            // 转码回退时 read_indexed 会一起重置索引与镜像，不能再次读取可能已变化的源文件。
            let (snapshot, (index, bytes)) = kestrel_core::disk_snapshot::read_indexed(
                &path_text(path),
                |(index, bytes): &mut (DiskIndex, Vec<u8>), chunk| {
                    if !large && !force_readonly {
                        if bytes.is_empty() {
                            bytes.reserve_exact(stamp.len as usize);
                        }
                        bytes.extend_from_slice(chunk);
                    }
                    index.append(chunk)
                },
            )?;
            return Ok(Self {
                stamp,
                text: String::from_utf8(bytes).expect("快照已校验 UTF-8"),
                encoding: snapshot.encoding.clone(),
                bom: snapshot.bom,
                readonly: snapshot.lossy || force_readonly,
                large,
                snapshot: Some((snapshot, index)),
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
        assert_eq!(utf16_byte_offset(text, 6), Some(text.len()));
    }

    #[test]
    fn first_eol_determines_new_lines_without_changing_disk_bytes() {
        let text = "a\r\n测试\nother\r";
        assert_eq!(Ending::detect(text).label(), "CRLF");
    }
}
