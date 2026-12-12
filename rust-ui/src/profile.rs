//! 首次启用 Rust 时只读迁入 Qt 资料；状态和崩溃正文一起提交，不覆盖旧版或已存在的 Rust 资料。
use crate::{
    document::{Ending, Stamp, path_text},
    workbench::{Backup, backup_file_name},
    workspace::{Project, Session, Tab},
};
use anyhow::{Context, Result, ensure};
use serde::Deserialize;
use serde_json::Value;
use std::{
    collections::HashMap,
    fs, io, mem,
    os::windows::io::{FromRawHandle, OwnedHandle},
    path::{Path, PathBuf},
    ptr,
    time::{Duration, UNIX_EPOCH},
};
use windows_sys::Win32::{
    Foundation::LocalFree,
    Security::{
        Authorization::ConvertSidToStringSidW,
        Cryptography::{BCRYPT_SHA1_ALG_HANDLE, BCryptHash},
        GetTokenInformation, TOKEN_QUERY, TOKEN_USER, TokenUser,
    },
    System::{
        RemoteDesktop::ProcessIdToSessionId,
        Threading::{GetCurrentProcess, OpenProcessToken},
    },
};

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct QtBackup {
    schema: u32,
    backup_id: String,
    workspace: String,
    path: PathBuf,
    encoding: String,
    bom: bool,
    eol: String,
    disk: QtDisk,
    cursor: usize,
    first_line: usize,
    text_bytes: usize,
}
#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct QtDisk {
    exists: bool,
    mtime_ms: Option<i64>,
    size: i64,
}

fn project_key(root: &str) -> String {
    if root.is_empty() {
        "welcome:".into()
    } else {
        format!("project:{}", path_text(Path::new(root)).to_lowercase())
    }
}

/// 与 Qt 的 SingleInstance::serverName + BackupStore::instanceDirectory 使用同一身份。
fn default_backup_root(qt: &Path) -> Result<PathBuf> {
    let mut token = ptr::null_mut();
    let mut session = 0;
    let sid = unsafe {
        if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
            return Err(io::Error::last_os_error()).context("读取 Qt 备份的用户身份");
        }
        let _token = OwnedHandle::from_raw_handle(token);
        let mut bytes = 0;
        GetTokenInformation(token, TokenUser, ptr::null_mut(), 0, &mut bytes);
        if bytes == 0 {
            return Err(io::Error::last_os_error()).context("读取 Qt 备份的用户身份长度");
        }
        // TOKEN_USER 包含指针；按它的对齐分配，SID 指针在该缓冲区有效。
        let mut user = Vec::<mem::MaybeUninit<TOKEN_USER>>::with_capacity(
            (bytes as usize).div_ceil(mem::size_of::<TOKEN_USER>()),
        );
        if GetTokenInformation(
            token,
            TokenUser,
            user.as_mut_ptr().cast(),
            bytes,
            &mut bytes,
        ) == 0
        {
            return Err(io::Error::last_os_error()).context("读取 Qt 备份的用户 SID");
        }
        let mut sid = ptr::null_mut();
        if ConvertSidToStringSidW((*user.as_ptr().cast::<TOKEN_USER>()).User.Sid, &mut sid) == 0 {
            return Err(io::Error::last_os_error()).context("转换 Qt 备份的用户 SID");
        }
        let len = (0..).take_while(|i| *sid.add(*i) != 0).count();
        let result = String::from_utf16_lossy(std::slice::from_raw_parts(sid, len));
        LocalFree(sid.cast());
        if ProcessIdToSessionId(std::process::id(), &mut session) == 0 {
            return Err(io::Error::last_os_error()).context("读取 Qt 备份的 Windows 登录会话");
        }
        result
    };
    let identity = format!("Kestrel-u{sid}-s{session}-default").to_ascii_lowercase();
    Ok(qt
        .join("backup")
        .join("instances")
        .join(qt_sha1(&identity)?))
}

fn qt_sha1(value: &str) -> Result<String> {
    let mut hash = [0u8; 20];
    let result = unsafe {
        BCryptHash(
            BCRYPT_SHA1_ALG_HANDLE,
            ptr::null(),
            0,
            value.as_ptr(),
            value.len() as u32,
            hash.as_mut_ptr(),
            hash.len() as u32,
        )
    };
    ensure!(result == 0, "计算 Qt 资料标识失败：NTSTATUS {result:#x}");
    Ok(hash.iter().map(|byte| format!("{byte:02x}")).collect())
}

/// 只在全新 Rust 资料目录迁移；目录已存在时仍由现有加载入口报告错误，绝不覆盖。
pub(crate) fn prepare(target: &Path, qt_local: &Path, roaming: Option<&Path>) -> Result<()> {
    let qt_roaming = roaming.map(|p| p.join("Kestrel"));
    if target.exists() || (!qt_local.is_dir() && !qt_roaming.as_ref().is_some_and(|p| p.is_dir())) {
        return Ok(());
    }
    let Some(parent) = target.parent() else {
        anyhow::bail!("Rust 资料目录缺少父目录")
    };
    let staged = parent.join(format!("Kestrel-Rust-import-{}", std::process::id()));
    fs::create_dir(&staged).context("创建 Rust 资料迁入目录失败")?;
    let result = import(&staged, qt_local, qt_roaming.as_deref())
        .and_then(|()| fs::rename(&staged, target).context("提交 Rust 资料迁移失败"));
    if result.is_err() {
        // staged 是本次 create_dir 成功独占的目录，清理不接触源目录和已有 Rust 资料。
        fs::remove_dir_all(&staged).context("清理未提交的 Rust 迁入资料失败")?;
    }
    if target.is_dir() { Ok(()) } else { result }
}

fn import(target: &Path, qt: &Path, roaming: Option<&Path>) -> Result<()> {
    let state_path = qt.join("state.json");
    let qt_state: Value = match fs::read(&state_path) {
        Ok(bytes) => serde_json::from_slice(&bytes).context("Qt 会话 JSON 无效，原资料保留")?,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Value::Null,
        Err(e) => return Err(e).context("读取 Qt 会话失败"),
    };
    let mut session = Session::default();
    let mut skipped_tabs = 0;
    if let Some(items) = qt_state["workspace.recent"].as_array() {
        session.recent = items
            .iter()
            .map(|v| serde_json::from_value(v.clone()))
            .collect::<std::result::Result<_, _>>()?;
    }

    let layout = session.recent.first().and_then(|root| {
        qt_state["windows.layout"]
            .as_object()?
            .iter()
            .find(|(name, _)| project_key(name) == project_key(&path_text(root)))
            .map(|(_, layout)| layout)
    });
    session.sidebar = layout
        .and_then(|v| v["sidebarWidth"].as_f64())
        .or_else(|| qt_state["layout.sidebarWidth"].as_f64())
        .unwrap_or_default() as f32;
    session.drawer = layout
        .and_then(|v| v["drawerHeight"].as_f64())
        .or_else(|| qt_state["layout.drawerHeight"].as_f64())
        .unwrap_or_default() as f32;
    if let Some(projects) = qt_state["workspace.tabs"].as_object() {
        for (root, entry) in projects {
            let mut project = Project::default();
            let active = entry["active"].as_u64();
            if let Some(tabs) = entry["tabs"].as_array() {
                for (index, tab) in tabs.iter().enumerate() {
                    let Ok(path) = serde_json::from_value::<PathBuf>(tab["path"].clone()) else {
                        skipped_tabs += 1;
                        continue;
                    };
                    if path.as_os_str().is_empty() {
                        skipped_tabs += 1;
                        continue;
                    }
                    if active == Some(index as u64) {
                        project.active = Some(path.clone());
                    }
                    project.tabs.push(Tab {
                        path,
                        caret: tab["cursor"].as_u64().unwrap_or_default() as usize,
                        first_line: tab["firstLine"].as_u64().unwrap_or_default() as usize,
                    });
                }
            }
            session.projects.insert(project_key(root), project);
        }
    }
    if let Some(projects) = qt_state["workspace.lastTask"].as_object() {
        for (root, task) in projects {
            if let Some(id) = task["id"].as_str() {
                session
                    .projects
                    .entry(project_key(root))
                    .or_default()
                    .last_task = id.into();
            }
        }
    }
    // 优先 Qt 的漫游位置，兼容便携配置仅在本地位置存在的实际布局。
    for name in ["settings.json", "themes"] {
        let source = roaming
            .map(|p| p.join(name))
            .filter(|p| p.exists())
            .unwrap_or_else(|| qt.join(name));
        if source.is_dir() {
            fs::create_dir(target.join(name))?;
            for item in fs::read_dir(source)? {
                let item = item?;
                if item.file_type()?.is_file() {
                    fs::copy(item.path(), target.join(name).join(item.file_name()))?;
                }
            }
        } else if source.is_file() {
            fs::copy(source, target.join(name))?;
        }
    }
    // 不扫描兄弟实例或旧版未隔离目录，避免把其他会话的未保存正文放进默认项目。
    let mut snapshots = Vec::new();
    let backup_root = qt.join("backup");
    if backup_root.join("instances").is_dir() {
        collect_backups(&default_backup_root(qt)?, &mut snapshots)?;
    }
    let mut backups = HashMap::<String, Vec<(String, Backup)>>::new();
    let mut skipped_invalid = 0;
    for path in snapshots {
        match read_qt_backup(&path) {
            Ok((key, snapshot)) => {
                let name = backup_file_name(&key, &snapshot.path);
                backups.entry(name).or_default().push((key, snapshot));
            }
            Err(_) => skipped_invalid += 1,
        }
    }
    let mut skipped = 0;
    if !backups.is_empty() {
        fs::create_dir(target.join("backup"))?;
        for (name, mut candidates) in backups {
            // 同一文档有多份未保存正文时不猜测；Qt 源资料完整保留，可回 Qt 恢复。
            if candidates.len() != 1 {
                skipped += 1;
                continue;
            }
            let (key, snapshot) = candidates.pop().expect("唯一恢复副本");
            let project = session.projects.entry(key).or_default();
            if !project.tabs.iter().any(|t| {
                path_text(&t.path).to_lowercase() == path_text(&snapshot.path).to_lowercase()
            }) {
                project.tabs.push(Tab {
                    path: snapshot.path.clone(),
                    caret: snapshot.caret,
                    first_line: snapshot.first_line,
                });
            }
            fs::write(
                target.join("backup").join(name),
                serde_json::to_vec(&snapshot)?,
            )?;
        }
    }
    session.theme = theme_id(target, qt_state["theme.current"].as_str());
    session.last_dark_theme = theme_id(target, qt_state["theme.lastDark"].as_str());
    session.last_light_theme = theme_id(target, qt_state["theme.lastLight"].as_str());
    fs::write(
        target.join("state.json"),
        serde_json::to_vec_pretty(&session)?,
    )?;
    fs::write(
        target.join("QT-IMPORT.txt"),
        format!(
            "已只读迁入 Qt 设置、主题和会话。只恢复当前登录会话的 Qt 默认实例中唯一的副本。\n\
         因存在多个副本未自动接管的文档数：{skipped}。跳过无效备份：{skipped_invalid}；跳过无效标签：{skipped_tabs}。其他实例、旧版未隔离目录及原备份不变。\n\
         如需找回未迁移的副本，请在原 Qt 实例打开对应项目。备份位置：{}\n",
            backup_root.display()
        ),
    )?;
    Ok(())
}

/// 独立解析一份恢复副本；损坏不会阻断同一会话的其他文件迁入。
fn read_qt_backup(path: &Path) -> Result<(String, Backup)> {
    let bytes = fs::read(path)?;
    let split = bytes
        .iter()
        .position(|b| *b == b'\n')
        .context("Qt 备份缺少元数据换行")?;
    let meta: QtBackup = serde_json::from_slice(&bytes[..split])?;
    let text = String::from_utf8(bytes[split + 1..].to_vec()).context("Qt 备份正文不是 UTF-8")?;
    ensure!(
        meta.schema == 1
            && !meta.path.as_os_str().is_empty()
            && meta.text_bytes == text.len()
            && path
                .file_stem()
                .is_some_and(|name| name == meta.backup_id.as_str()),
        "Qt 备份版本、编号或正文长度无效：{}",
        path.display()
    );
    let disk = if meta.disk.exists {
        let len = u64::try_from(meta.disk.size).context("Qt 备份磁盘长度无效")?;
        let millis = meta.disk.mtime_ms.context("Qt 备份缺少磁盘时间")?;
        // Qt 只记录毫秒；磁盘仍匹配该基线时，使用 Rust 原生精度避免误报外改。
        let span = Duration::from_millis(millis.unsigned_abs());
        let modified = if millis < 0 {
            UNIX_EPOCH - span
        } else {
            UNIX_EPOCH + span
        };
        let exact = Stamp::read(&meta.path).ok().filter(|current| {
            current.len == len
                && current.modified >= modified
                && current
                    .modified
                    .duration_since(modified)
                    .is_ok_and(|since| since < Duration::from_millis(1))
        });
        Some(exact.unwrap_or(Stamp { len, modified }))
    } else {
        None
    };
    let ending = match meta.eol.as_str() {
        "LF" => Ending::Lf,
        "CRLF" => Ending::CrLf,
        "CR" => Ending::Cr,
        _ => anyhow::bail!("Qt 备份换行格式无效"),
    };
    Ok((
        project_key(&meta.workspace),
        Backup {
            path: meta.path,
            encoding: meta.encoding,
            bom: meta.bom,
            ending,
            disk,
            caret: meta.cursor,
            first_line: meta.first_line,
            text,
        },
    ))
}

fn theme_id(target: &Path, id: Option<&str>) -> String {
    let Some(id) = id else { return String::new() };
    if let Some(builtin) = id.strip_prefix("builtin:") {
        return builtin.into();
    }
    if let Some(custom) = id.strip_prefix("user:") {
        let custom = Path::new(custom);
        if custom.file_name() == Some(custom.as_os_str()) {
            for ext in ["json", "jsonc"] {
                let file = format!("{}.{ext}", custom.display());
                if target.join("themes").join(&file).is_file() {
                    return format!("imported:{file}");
                }
            }
        }
        return String::new();
    }
    id.into()
}

fn collect_backups(directory: &Path, output: &mut Vec<PathBuf>) -> Result<()> {
    let entries = match fs::read_dir(directory) {
        Ok(entries) => entries,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(e) => return Err(e.into()),
    };
    for item in entries {
        let item = item?;
        let kind = item.file_type()?;
        if kind.is_dir() {
            collect_backups(&item.path(), output)?;
        } else if kind.is_file() && item.path().extension().is_some_and(|ext| ext == "bak") {
            output.push(item.path());
        }
    }
    Ok(())
}
