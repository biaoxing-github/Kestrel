//! 一个服务一个安装事务；发布目录是唯一提交点，网络与解压不占用LSP管理线程。
use super::catalog::{Archive, Catalog, Entry, Method};
use crate::process_tree::ProcessTree;
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
use std::path::Path;
use std::process::Stdio;
use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};
use std::thread;
use std::time::{Duration, Instant};

#[derive(Debug)]
struct Failure {
    kind: &'static str,
    message: String,
}
type Result<T> = std::result::Result<T, Failure>;
fn failure(kind: &'static str, error: impl std::fmt::Display) -> Failure {
    Failure {
        kind,
        message: error.to_string(),
    }
}
fn disk<T>(value: std::io::Result<T>, path: &Path) -> Result<T> {
    value.map_err(|e| failure("disk", format!("{}：{e}", path.display())))
}

pub struct Task {
    cancel: Arc<AtomicBool>,
}
impl Task {
    pub fn cancel(&self) {
        self.cancel.store(true, Ordering::Relaxed);
    }
}
impl Drop for Task {
    fn drop(&mut self) {
        self.cancel();
    }
}
struct Progress<'a> {
    entry: &'a Entry,
    emit: Box<dyn Fn(Value) + Send>,
    cancel: Arc<AtomicBool>,
    downloaded: u64,
    total: Option<u64>,
    last: Instant,
}
// 失败原因与同一条终态事件一致，界面的“查看日志”不依赖收到信号的时机。
pub(super) fn log_failure(value: &Value) {
    if value["phase"] == "failed" {
        log::warn!(
            "LSP安装失败 language={} version={} kind={} message={}",
            value["language"].as_str().unwrap_or("未知"),
            value["version"].as_str().unwrap_or("未知"),
            value["error"]["kind"].as_str().unwrap_or("未知"),
            value["error"]["message"].as_str().unwrap_or("未知")
        );
    }
}
impl Progress<'_> {
    fn send(&mut self, phase: &str, message: &str, error: Option<&Failure>) {
        if phase == "downloading"
            && message.is_empty()
            && self.last.elapsed() < Duration::from_millis(100)
        {
            return;
        }
        self.last = Instant::now();
        let value = json!({"language":self.entry.language,"languages":self.entry.languages(),"name":self.entry.name,"version":self.entry.version,
            "phase":phase,"downloadedBytes":self.downloaded,"totalBytes":self.total,"message":message,
            "error":error.map(|e| json!({"kind":e.kind,"message":e.message}))});
        log_failure(&value);
        (self.emit)(value);
    }
    fn check(&self) -> Result<()> {
        if self.cancel.load(Ordering::Relaxed) {
            Err(failure("process", "安装已取消"))
        } else {
            Ok(())
        }
    }
}

/// 独占句柄放在servers根目录；持有期间同服务的staging不会被其他窗口清理。
fn lock(directory: &Path, name: &str) -> std::io::Result<File> {
    let mut options = OpenOptions::new();
    options.read(true).write(true).create(true).truncate(false);
    #[cfg(windows)]
    {
        use std::os::windows::fs::OpenOptionsExt;
        options.share_mode(0);
    }
    options.open(directory.join(format!(".install-{name}.lock")))
}
pub fn cleanup(catalog: &Catalog) -> anyhow::Result<()> {
    if !catalog.directory.exists() {
        return Ok(());
    }
    for item in fs::read_dir(&catalog.directory)? {
        let item = item?;
        let name = item.file_name().to_string_lossy().into_owned();
        let Some(entry) = catalog
            .entries
            .iter()
            .find(|entry| name.starts_with(&format!(".staging-{}-{}-", entry.name, entry.version)))
        else {
            continue;
        };
        match lock(&catalog.directory, &entry.install_key()) {
            Ok(_guard) => fs::remove_dir_all(item.path())
                .map_err(|e| anyhow::anyhow!("清理残留{}：{e}", item.path().display()))?,
            Err(error)
                if error.kind() == std::io::ErrorKind::PermissionDenied
                    || error.raw_os_error() == Some(32) => {}
            Err(error) => return Err(error.into()),
        }
    }
    Ok(())
}
pub fn spawn(
    catalog: Arc<Catalog>,
    entry: Entry,
    emit: impl Fn(Value) + Send + 'static,
) -> std::io::Result<Task> {
    let cancel = Arc::new(AtomicBool::new(false));
    let cancellation = cancel.clone();
    // 下载可能阻塞在系统读等待中；任务只持有取消令牌，不让退出join网络线程。
    // 工作者独占事务资源，恢复执行后清理；进程已退出的残留由下一次cleanup接管。
    thread::Builder::new()
        .name(format!("install-{}", entry.name))
        .spawn(move || {
            let total = if matches!(entry.method, Method::GoInstall) {
                None
            } else {
                entry.downloads.iter().try_fold(0u64, |sum, item| {
                    item.bytes.and_then(|n| sum.checked_add(n))
                })
            };
            let mut progress = Progress {
                entry: &entry,
                emit: Box::new(emit),
                cancel: cancellation,
                downloaded: 0,
                total,
                last: Instant::now(),
            };
            progress.send("preparing", "准备安装", None);
            match transaction(&catalog, &entry, &mut progress) {
                Ok(message) => progress.send("completed", &message, None),
                Err(error) => progress.send("failed", &error.message, Some(&error)),
            }
        })?;
    Ok(Task { cancel })
}
fn transaction(catalog: &Catalog, entry: &Entry, progress: &mut Progress<'_>) -> Result<String> {
    disk(fs::create_dir_all(&catalog.directory), &catalog.directory)?;
    let _guard = disk(
        lock(&catalog.directory, &entry.install_key()),
        &catalog.directory,
    )?;
    if catalog.installed(entry) {
        return Ok("该版本已经安装".into());
    }
    let tool = catalog
        .prerequisite(entry)
        .map_err(|e| failure("prerequisite", format!("{e:#}")))?;
    let mut random = [0u8; 12];
    getrandom::fill(&mut random).map_err(|e| failure("disk", e))?;
    let suffix = random
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect::<String>();
    let staging = catalog.directory.join(format!(
        ".staging-{}-{}-{suffix}",
        entry.name, entry.version
    ));
    let payload = staging.join("payload");
    let downloads = staging.join("downloads");
    let run = (|| {
        disk(fs::create_dir_all(&payload), &payload)?;
        disk(fs::create_dir(&downloads), &downloads)?;
        if matches!(entry.method, Method::GoInstall) {
            go_install(
                entry,
                tool.as_deref().expect("goInstall前提已确认"),
                &payload,
                &staging,
                progress,
            )?;
        } else {
            let agent: ureq::Agent = ureq::Agent::config_builder()
                .https_only(true)
                .max_redirects(0)
                .http_status_as_error(false)
                .timeout_connect(Some(Duration::from_secs(10)))
                .timeout_per_read(Some(Duration::from_secs(10)))
                .tls_config(
                    ureq::tls::TlsConfig::builder()
                        .provider(ureq::tls::TlsProvider::NativeTls)
                        .root_certs(ureq::tls::RootCerts::PlatformVerifier)
                        .build(),
                )
                .build()
                .into();
            for (index, item) in entry.downloads.iter().enumerate() {
                progress.check()?;
                let archive = downloads.join(index.to_string());
                progress.send(
                    "downloading",
                    item.url.as_deref().unwrap_or("本地资源"),
                    None,
                );
                let mut source: Box<dyn Read> = if let Some(path) = &item.local_file {
                    Box::new(disk(File::open(path), path)?)
                } else {
                    let url = item.url.as_deref().expect("清单保证唯一来源");
                    let mut response = agent
                        .get(url)
                        .call()
                        .map_err(|e| failure("network", format!("{url}：{e}")))?;
                    if matches!(response.status().as_u16(), 301 | 302 | 303 | 307 | 308) {
                        let location = response
                            .headers()
                            .get("location")
                            .and_then(|v| v.to_str().ok())
                            .unwrap_or("");
                        let uri = location
                            .parse::<ureq::http::Uri>()
                            .map_err(|_| failure("http", "下载重定向地址无效"))?;
                        if uri.scheme_str() != Some("https")
                            || !uri.host().is_some_and(|host| {
                                item.redirect_hosts
                                    .iter()
                                    .any(|allowed| allowed.eq_ignore_ascii_case(host))
                            })
                        {
                            return Err(failure("http", "下载重定向不在清单允许的HTTPS主机内"));
                        }
                        // 临时签名查询串只用于请求，不写入日志或失败载荷。
                        response = agent
                            .get(location)
                            .call()
                            .map_err(|_| failure("network", "连接清单指定的发布资源主机失败"))?;
                    }
                    if response.status() != 200 {
                        return Err(failure(
                            "http",
                            format!("{url}：HTTP {}", response.status()),
                        ));
                    }
                    Box::new(response.into_body().into_reader())
                };
                let mut output = disk(File::create(&archive), &archive)?;
                let mut buffer = [0u8; 64 * 1024];
                loop {
                    progress.check()?;
                    let n = source.read(&mut buffer).map_err(|e| {
                        failure(
                            if item.local_file.is_some() {
                                "disk"
                            } else {
                                "network"
                            },
                            format!("下载{}：{e}", item.url.as_deref().unwrap_or("本地资源")),
                        )
                    })?;
                    if n == 0 {
                        break;
                    }
                    disk(output.write_all(&buffer[..n]), &archive)?;
                    progress.downloaded += n as u64;
                    progress.send("downloading", "", None);
                }
                drop(output);
                drop(source);
                progress.send("verifying", &format!("校验下载项{}", index + 1), None);
                verify(&archive, &item.sha256, progress)?;
                progress.send("extracting", &format!("解压下载项{}", index + 1), None);
                extract(&archive, &payload, &item.archive, progress)?;
            }
        }
        progress.check()?;
        let command = catalog.command(entry, &payload, tool.as_deref());
        for arg in entry
            .command
            .iter()
            .zip(&command)
            .filter(|(template, _)| template.contains("${installDir}"))
        {
            if !Path::new(arg.1).exists() {
                return Err(failure("archive", format!("安装包缺少入口：{}", arg.1)));
            }
        }
        disk(fs::remove_dir_all(&downloads), &downloads)?;
        let destination = catalog.install_dir(entry);
        publish(&payload, &destination)?;
        Ok(())
    })();
    let cleanup = fs::remove_dir_all(&staging);
    match run {
        Ok(()) => Ok(match cleanup {
            Ok(()) => "安装完成".into(),
            Err(error) => format!("安装完成；残留{}：{error}", staging.display()),
        }),
        Err(mut error) => {
            if let Err(cleanup) = cleanup
                && cleanup.kind() != std::io::ErrorKind::NotFound
            {
                error.message += &format!("；残留{}：{cleanup}", staging.display());
            }
            Err(error)
        }
    }
}
fn publish(payload: &Path, destination: &Path) -> Result<()> {
    disk(
        fs::create_dir_all(destination.parent().expect("版本目录有父级")),
        destination,
    )?;
    disk(fs::rename(payload, destination), destination)
}
fn checksum(path: &Path, progress: &Progress<'_>) -> Result<String> {
    let mut input = disk(File::open(path), path)?;
    let mut hash = Sha256::new();
    let mut buffer = [0; 64 * 1024];
    loop {
        progress.check()?;
        let n = disk(input.read(&mut buffer), path)?;
        if n == 0 {
            break;
        }
        hash.update(&buffer[..n]);
    }
    Ok(hash
        .finalize()
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect())
}
fn verify(path: &Path, expected: &str, progress: &Progress<'_>) -> Result<()> {
    let digest = checksum(path, progress)?;
    if !digest.eq_ignore_ascii_case(expected) {
        return Err(failure(
            "checksum",
            format!(
                "{} SHA256不符：期望{expected}，实际{digest}",
                path.display()
            ),
        ));
    }
    Ok(())
}
/// 先按原始名拒绝任何父路径分量，再交归档库处理平台路径。
fn entry_path(name: &str) -> bool {
    let normalized = name.replace('\\', "/");
    !normalized.starts_with('/')
        && !normalized.contains(':')
        && !normalized.split('/').any(|part| part == "..")
}
fn extract(archive: &Path, payload: &Path, kind: &Archive, progress: &Progress<'_>) -> Result<()> {
    let input = disk(File::open(archive), archive)?;
    match kind {
        Archive::Zip => {
            let mut archive = zip::ZipArchive::new(input).map_err(|e| failure("archive", e))?;
            for index in 0..archive.len() {
                progress.check()?;
                let mut item = archive.by_index(index).map_err(|e| failure("archive", e))?;
                let name = item.name().map_err(|e| failure("archive", e))?.into_owned();
                if !entry_path(&name) || item.enclosed_name().is_none() || item.is_symlink() {
                    return Err(failure("archive", format!("不支持的归档条目：{name}")));
                }
                let path = payload.join(item.enclosed_name().expect("刚检查的路径"));
                if item.is_dir() {
                    disk(fs::create_dir_all(&path), &path)?;
                } else {
                    disk(
                        fs::create_dir_all(path.parent().expect("包内文件有父级")),
                        &path,
                    )?;
                    let mut output = disk(File::create(&path), &path)?;
                    // 归档读取错误与目标磁盘错误分别报告。
                    let mut buffer = [0; 64 * 1024];
                    loop {
                        progress.check()?;
                        let n = item.read(&mut buffer).map_err(|e| failure("archive", e))?;
                        if n == 0 {
                            break;
                        }
                        disk(output.write_all(&buffer[..n]), &path)?;
                    }
                }
            }
        }
        Archive::TarGz => {
            let mut archive = tar::Archive::new(flate2::read::GzDecoder::new(input));
            for item in archive.entries().map_err(|e| failure("archive", e))? {
                progress.check()?;
                let mut item = item.map_err(|e| failure("archive", e))?;
                let name = String::from_utf8_lossy(&item.path_bytes()).into_owned();
                if !entry_path(&name)
                    || !(item.header().entry_type().is_file()
                        || item.header().entry_type().is_dir())
                {
                    return Err(failure("archive", format!("不支持的归档条目：{name}")));
                }
                if !item
                    .unpack_in(payload)
                    .map_err(|e| failure("archive", format!("{name}：{e}")))?
                {
                    return Err(failure("archive", format!("条目未解压：{name}")));
                }
            }
        }
    }
    Ok(())
}
fn go_install(
    entry: &Entry,
    go: &Path,
    payload: &Path,
    staging: &Path,
    progress: &mut Progress<'_>,
) -> Result<()> {
    progress.send("preparing", "go install（由Go sumdb校验模块）", None);
    let stderr = staging.join("go.stderr");
    // 固定工具安装不继承用户项目的构建参数与工作区，代理等其余环境照常保留。
    let mut child = crate::proc::command(&go.to_string_lossy())
        .args(["install", entry.module.as_deref().expect("已校验module")])
        .current_dir(staging)
        .env("GOBIN", payload)
        .env_remove("GOFLAGS")
        .env_remove("GOWORK")
        .env("GOTOOLCHAIN", "local")
        .env("GOSUMDB", "sum.golang.org")
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::from(disk(File::create(&stderr), &stderr)?))
        .spawn()
        .map_err(|e| failure("process", e))?;
    let tree = ProcessTree::attach(&mut child).map_err(|e| failure("process", format!("{e:#}")))?;
    loop {
        if let Err(error) = progress.check() {
            tree.terminate();
            let _ = child.wait();
            return Err(error);
        }
        if let Some(status) = child.try_wait().map_err(|e| failure("process", e))? {
            if !status.success() {
                return Err(failure(
                    "process",
                    format!(
                        "go install {status}：{}",
                        fs::read_to_string(&stderr).unwrap_or_else(|e| e.to_string())
                    ),
                ));
            }
            return Ok(());
        }
        thread::sleep(Duration::from_millis(50));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn stopping_does_not_wait_for_a_blocked_installation() {
        use crate::hub::Hub;
        use crate::lsp::{Command, Manager};
        use std::sync::mpsc;
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, receiver) = mpsc::channel();
        let mut manager = Manager::new(hub, sender.clone(), std::path::PathBuf::new(), "[]");
        let stop_sender = sender.clone();
        let (release, blocked) = mpsc::channel();
        let cancel = Arc::new(AtomicBool::new(false));
        let thread = thread::spawn(move || {
            // 模拟外部下载读阻塞；用通道解除阻塞，修前失败也能完整回收夹具。
            blocked.recv().unwrap();
            let _ = sender.send(Command::InstallProgress(
                "java".into(),
                json!({"phase":"failed"}),
            ));
        });
        manager.installs.insert(
            "java".into(),
            Task {
                cancel: cancel.clone(),
            },
        );
        let (ended, completed) = mpsc::channel();
        let worker = thread::spawn(move || {
            manager.run(receiver);
            let _ = ended.send(());
        });
        // 通过正常管理命令退出，而不是只测Task的析构。
        stop_sender.send(Command::Stop).unwrap();
        let prompt = completed.recv_timeout(Duration::from_millis(900)).is_ok();
        release.send(()).unwrap();
        thread.join().unwrap();
        worker.join().unwrap();
        assert!(
            prompt && cancel.load(Ordering::Relaxed),
            "退出等待了阻塞中的下载"
        );
    }
    #[test]
    fn installation_failure_is_written_to_the_log() {
        struct Capture(std::sync::Mutex<Vec<String>>);
        impl log::Log for Capture {
            fn enabled(&self, _: &log::Metadata<'_>) -> bool {
                true
            }
            fn log(&self, record: &log::Record<'_>) {
                if record.level() == log::Level::Warn {
                    self.0.lock().unwrap().push(record.args().to_string());
                }
            }
            fn flush(&self) {}
        }
        static CAPTURE: Capture = Capture(std::sync::Mutex::new(Vec::new()));
        log::set_logger(&CAPTURE).unwrap();
        log::set_max_level(log::LevelFilter::Warn);
        let catalog = Catalog::new(std::path::PathBuf::new(), "").unwrap();
        let mut entry = catalog.entries[0].clone();
        entry.version = "audit-log-version".into();
        let mut progress = Progress {
            entry: &entry,
            emit: Box::new(|_| {}),
            cancel: Arc::new(AtomicBool::new(false)),
            downloaded: 0,
            total: None,
            last: Instant::now(),
        };
        let error = failure("checksum", "audit checksum mismatch");
        progress.send("failed", &error.message, Some(&error));
        assert!(
            CAPTURE
                .0
                .lock()
                .unwrap()
                .iter()
                .any(|message| message.contains(&entry.language)
                    && message.contains("audit-log-version")
                    && message.contains("checksum")
                    && message.contains("audit checksum mismatch"))
        );
    }
    #[test]
    fn archive_paths_and_digest() {
        for (path, valid) in [
            ("basedpyright/main.js", true),
            ("a\\b.txt", true),
            ("/root", false),
            ("C:/root", false),
            ("../outside", false),
            ("a/../b", false),
            ("a\\..\\b", false),
            ("//server/file", false),
        ] {
            assert_eq!(entry_path(path), valid, "{path}");
        }
    }
    #[test]
    fn staging_cleanup_and_atomic_publish() {
        let mut random = [0u8; 8];
        getrandom::fill(&mut random).unwrap();
        let directory =
            std::env::temp_dir().join(format!("kestrel-install-{:x}", u64::from_le_bytes(random)));
        let catalog = Catalog::new(directory.clone(), "").unwrap();
        fs::create_dir_all(&directory).unwrap();
        let entry = &catalog.entries[0];
        let progress = Progress {
            entry,
            emit: Box::new(|_| {}),
            cancel: Arc::new(AtomicBool::new(false)),
            downloaded: 0,
            total: None,
            last: Instant::now(),
        };
        let input = directory.join("digest");
        fs::write(&input, b"abc").unwrap();
        // NIST公开摘要和手工坏摘要，覆盖产品的文件读取、比较及错误分类。
        for (digest, valid) in [
            (
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                true,
            ),
            (
                "0000000000000000000000000000000000000000000000000000000000000000",
                false,
            ),
        ] {
            let result = verify(&input, digest, &progress);
            assert_eq!(result.is_ok(), valid);
            if let Err(error) = result {
                assert_eq!(error.kind, "checksum");
            }
        }
        let entry = &catalog.entries[0];
        let current_staging =
            directory.join(format!(".staging-{}-{}-old", entry.name, entry.version));
        let other_version = directory.join(format!(".staging-{}-0.0-audit-old", entry.name));
        for staging in [&current_staging, &other_version] {
            fs::create_dir_all(staging.join("payload")).unwrap();
            fs::write(staging.join("payload/entry"), b"ready").unwrap();
        }
        let keep = directory.join("keep");
        fs::create_dir_all(&keep).unwrap();
        cleanup(&catalog).unwrap();
        assert!(
            !current_staging.exists() && other_version.exists() && keep.exists(),
            "只清理本版本遗留的staging目录"
        );
        let payload = directory.join("next/payload");
        fs::create_dir_all(&payload).unwrap();
        fs::write(payload.join("entry"), b"ready").unwrap();
        let destination = directory.join("basedpyright/1.40.2");
        publish(&payload, &destination).unwrap();
        assert_eq!(fs::read(destination.join("entry")).unwrap(), b"ready");
        assert!(!payload.exists());
        fs::remove_dir_all(directory).unwrap();
    }
}
