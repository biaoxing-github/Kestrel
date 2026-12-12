//! Rust 桌面工作台和其启动入口。
/// 与 CPUI 自带阶段日志配合使用；只在显式诊断构建中采集。
macro_rules! startup_mark {
    ($step:literal) => {
        #[cfg(feature = "startup-trace")]
        crate::startup::mark($step);
    };
}
mod backup;
mod commands;
mod document;
mod editor;
mod fonts;
mod icons;
mod instance;
mod panels;
mod preferences;
mod profile;
mod services;
#[cfg(feature = "startup-trace")]
mod startup;
mod ui;
mod workbench;
mod workspace;

/// 运行桌面事件循环。
pub fn run() -> anyhow::Result<()> {
    startup_mark!("entry");
    let mut args = std::env::args_os().skip(1);
    let mut data = None;
    let mut target = None;
    let mut welcome = false;
    let mut workspace = None;
    while let Some(arg) = args.next() {
        if arg == "--data-dir" {
            data = Some(std::path::PathBuf::from(
                args.next()
                    .ok_or_else(|| anyhow::anyhow!("--data-dir 需要目录"))?,
            ));
        } else if arg == "--new-window" {
            welcome = true;
        } else if arg == "--workspace" {
            workspace =
                Some(std::path::PathBuf::from(args.next().ok_or_else(|| {
                    anyhow::anyhow!("--workspace 需要项目文件夹")
                })?));
        } else if !arg.to_string_lossy().starts_with('-') {
            target = Some(std::path::PathBuf::from(arg));
        } else {
            anyhow::bail!("未知参数：{}", arg.to_string_lossy());
        }
    }
    let (directory, servers) = match data {
        Some(data) => {
            let servers = data.join("servers");
            (data, servers)
        }
        None => {
            let local = std::path::PathBuf::from(
                std::env::var_os("LOCALAPPDATA")
                    .ok_or_else(|| anyhow::anyhow!("找不到 LOCALAPPDATA"))?,
            );
            let roaming = std::env::var_os("APPDATA").map(std::path::PathBuf::from);
            let directory = local.join("Kestrel Rust");
            let qt = local.join("Kestrel");
            profile::prepare(&directory, &qt, roaming.as_deref())?;
            // Qt 和 Rust 使用同一后台及下载锁；原位升级继续使用已安装的语言服务。
            (directory, qt.join("servers"))
        }
    };
    std::fs::create_dir_all(&directory)?;
    let directory = document::real_path(&directory)?;
    let previous = if !welcome && workspace.is_none() && target.is_none() {
        let _lock = instance::lock_profile(&directory)?;
        workspace::Session::open(&directory).ok()
    } else {
        None
    };
    let recent = previous
        .as_ref()
        .and_then(|s| s.recent.first())
        .map(|p| p.as_path());
    let instance::Launch::Primary(instance, file) =
        instance::Instance::start(&directory, workspace, target, welcome, recent)?
    else {
        return Ok(());
    };
    startup_mark!("profile and instance ready");
    let app = workbench::Workbench::new(directory, servers, instance, file)?;
    startup_mark!("preferences and session ready");
    let _keyboard = editor::KeyboardRouter::install()?;
    startup_mark!("cpui run");
    cpui::run(app.prefs.options(), app)?;
    Ok(())
}
