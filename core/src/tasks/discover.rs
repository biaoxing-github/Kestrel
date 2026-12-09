//! 按当前文件向上查找，不扫描工作区；Cargo 的包/target 身份来自 metadata。
use std::collections::{HashMap, HashSet};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::{
    Arc,
    atomic::{AtomicU64, Ordering},
};
use std::time::{Duration, Instant};

use anyhow::{Context, Result, bail};
use serde_json::Value;

use super::config::{self, ConfigError, Task, path_text, within};
use crate::process_tree::ProcessTree;

/// 仅工具/子进程为外部边界，纯识别测试手写这些输出，不替换被测规则。
pub trait Tools {
    fn find(&mut self, name: &str) -> Option<PathBuf>;
    fn python_candidates(&mut self) -> Vec<PathBuf>;
    fn java_candidates(&mut self) -> Vec<PathBuf>;
    fn output(&mut self, command: &[String], cwd: &Path, timeout: Duration) -> Result<ToolOutput> {
        self.output_env(command, cwd, &HashMap::new(), timeout)
    }
    /// 探测和最终任务使用相同子环境，不修改编辑器的环境。
    fn output_env(
        &mut self,
        command: &[String],
        cwd: &Path,
        env: &HashMap<String, String>,
        timeout: Duration,
    ) -> Result<ToolOutput>;
}

/// Java 版本在 stderr，Cargo/Python 的结构化结果仍只读取 stdout。
pub struct ToolOutput {
    pub stdout: String,
    pub stderr: String,
}

pub struct SystemTools {
    pub ticket: Arc<AtomicU64>,
    pub expected: u64,
}

/// 选择到的完整路径也用于启动；Windows 上跳过同名 POSIX 脚本后仍尝试命令包装器。
pub fn find_program(name: &str, cwd: &Path, env: &HashMap<String, String>) -> Option<PathBuf> {
    let value = Path::new(name);
    let probe = |path: PathBuf| {
        if path.is_file() {
            #[cfg(windows)]
            let windows_program = path.extension().is_some_and(|e| {
                ["exe", "com", "cmd", "bat"]
                    .iter()
                    .any(|v| e.eq_ignore_ascii_case(v))
            });
            #[cfg(not(windows))]
            let windows_program = true;
            if windows_program {
                return Some(path);
            }
        }
        if value.extension().is_none() {
            for extension in ["exe", "com", "cmd", "bat"] {
                let path = path.with_extension(extension);
                if path.is_file() {
                    return Some(path);
                }
            }
        }
        None
    };
    if value.is_absolute() {
        return probe(value.to_owned());
    }
    if name.contains(['/', '\\']) {
        return probe(cwd.join(value));
    }
    let path = env
        .iter()
        .find(|(key, _)| key.eq_ignore_ascii_case("PATH"))
        .map(|(_, v)| std::ffi::OsString::from(v))
        .or_else(|| std::env::var_os("PATH"))?;
    std::env::split_paths(&path).find_map(|dir| probe(dir.join(value)))
}

impl Tools for SystemTools {
    fn find(&mut self, name: &str) -> Option<PathBuf> {
        find_program(name, Path::new(""), &HashMap::new())
    }
    fn python_candidates(&mut self) -> Vec<PathBuf> {
        std::env::split_paths(&std::env::var_os("PATH").unwrap_or_default())
            .map(|dir| dir.join("python.exe"))
            .filter(|p| p.is_file())
            .collect()
    }
    fn java_candidates(&mut self) -> Vec<PathBuf> {
        std::env::var_os("JAVA_HOME")
            .map(|home| PathBuf::from(home).join("bin/java.exe"))
            .into_iter()
            .chain(self.find("java"))
            .collect()
    }
    fn output_env(
        &mut self,
        command: &[String],
        cwd: &Path,
        env: &HashMap<String, String>,
        timeout: Duration,
    ) -> Result<ToolOutput> {
        let unicode_cmd = command.get(2).is_some_and(|s| s == "/u");
        // cmd会把argv[0]里的正斜杠当选项，普通工具不受影响。
        let program = if unicode_cmd {
            command[0].replace('/', "\\")
        } else {
            command[0].clone()
        };
        let mut process = crate::proc::command(&program);
        if unicode_cmd {
            process.args(&command[1..command.len() - 1]);
            #[cfg(windows)]
            {
                use std::os::windows::process::CommandExt;
                process.raw_arg(command.last().expect("cmd脚本"));
            }
            #[cfg(not(windows))]
            process.arg(command.last().expect("cmd脚本"));
        } else {
            process.args(&command[1..]);
        }
        let mut child = process
            .envs(env)
            .current_dir(cwd)
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .with_context(|| format!("启动 {}", command[0]))?;
        let tree = ProcessTree::attach(&mut child)?;
        // 同时排空两条管道，metadata 再大也不因管道写满堵住取消。
        let read = |mut pipe: Box<dyn Read + Send>| {
            std::thread::spawn(move || {
                let mut bytes = Vec::new();
                pipe.read_to_end(&mut bytes).map(|_| bytes)
            })
        };
        let out = read(Box::new(child.stdout.take().expect("已配置 stdout")));
        let err = read(Box::new(child.stderr.take().expect("已配置 stderr")));
        let until = Instant::now() + timeout;
        let status = loop {
            if let Some(status) = child.try_wait()? {
                break Some(status);
            }
            if self.ticket.load(Ordering::Acquire) != self.expected || Instant::now() >= until {
                tree.terminate();
                let _ = child.kill();
                let _ = child.wait();
                break None;
            }
            std::thread::sleep(Duration::from_millis(5));
        };
        tree.terminate();
        let stdout = out.join().expect("stdout 读取线程")?;
        let stderr = err.join().expect("stderr 读取线程")?;
        let Some(status) = status else {
            bail!("工具探测已取消或超时：{}", command[0]);
        };
        anyhow::ensure!(
            status.success(),
            "{} 退出 {status}：{}",
            command[0],
            String::from_utf8_lossy(&stderr)
        );
        let stdout = if unicode_cmd {
            anyhow::ensure!(stdout.len() % 2 == 0, "cmd环境输出不是UTF-16LE");
            String::from_utf16(
                &stdout
                    .chunks_exact(2)
                    .map(|p| u16::from_le_bytes([p[0], p[1]]))
                    .collect::<Vec<_>>(),
            )
            .context("cmd环境输出不是UTF-16LE")?
        } else {
            String::from_utf8(stdout).context("工具输出不是 UTF-8")?
        };
        Ok(ToolOutput {
            stdout,
            stderr: String::from_utf8_lossy(&stderr).into_owned(),
        })
    }
}

#[derive(Default)]
pub struct Cache {
    files: HashMap<PathBuf, Option<String>>,
    markers: HashSet<PathBuf>,
    cargo: HashMap<PathBuf, Value>,
    python: HashMap<PathBuf, String>, // 仅缓存已通过能力探测的解释器；配置/文件变化统一失效。
    pub(super) java: Option<super::java::Jdk>,
    pub(super) cmake: HashMap<PathBuf, Vec<Task>>,
}

impl Cache {
    pub(super) fn read(&mut self, path: &Path) -> Result<Option<String>> {
        if let Some(value) = self.files.get(path) {
            return Ok(value.clone());
        }
        let value = if path.is_dir() {
            Some(String::new())
        } else {
            match std::fs::read(path) {
                Ok(bytes) => Some(String::from_utf8_lossy(&bytes).into_owned()),
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
                Err(e) => return Err(e).with_context(|| format!("读取 {}", path.display())),
            }
        };
        self.files.insert(path.to_owned(), value.clone());
        Ok(value)
    }
    /// 未出现的标记也已作为 None 记录；目录改名/创建覆盖其祖先时同样失效。
    pub fn invalidate(&mut self, batch: &Value) -> bool {
        if batch["rescan"].as_bool() == Some(true) {
            *self = Self::default();
            return true;
        }
        let mut changed = false;
        let mut reset = false;
        for change in batch["changes"].as_array().into_iter().flatten() {
            for name in ["path", "oldPath"] {
                let Some(path) = change[name].as_str().filter(|p| !p.is_empty()) else {
                    continue;
                };
                let path = Path::new(path);
                if self.markers.iter().any(|marker| within(marker, path)) {
                    reset = true;
                }
                let marker = path.file_name().is_some_and(|name| {
                    [
                        "Cargo.toml",
                        "Cargo.lock",
                        "go.mod",
                        "go.work",
                        "pyproject.toml",
                        "setup.py",
                        "setup.cfg",
                        "requirements.txt",
                        "pytest.ini",
                        ".pytest.ini",
                        "tox.ini",
                        "conftest.py",
                        "manage.py",
                        ".venv",
                        "pom.xml",
                        "mvnw.cmd",
                        "build.gradle",
                        "build.gradle.kts",
                        "settings.gradle",
                        "settings.gradle.kts",
                        "gradlew.bat",
                        "CMakeLists.txt",
                        "CMakePresets.json",
                        "CMakeUserPresets.json",
                        "CMakeCache.txt",
                    ]
                    .iter()
                    .any(|marker| name.eq_ignore_ascii_case(marker))
                });
                if marker {
                    reset = true;
                    continue;
                }
                let tasks_config = path
                    .file_name()
                    .is_some_and(|name| name.eq_ignore_ascii_case("tasks.json"))
                    && path
                        .parent()
                        .and_then(Path::file_name)
                        .is_some_and(|name| name.eq_ignore_ascii_case(".kestrel"));
                if tasks_config {
                    // 自定义任务只影响自己的文件快照，不重新探测Cargo/CMake/JDK等项目环境。
                    changed = true;
                    self.files.remove(path);
                    continue;
                }
                if self
                    .files
                    .keys()
                    .any(|file| within(file, path) || within(path, file))
                {
                    reset = true;
                }
            }
        }
        if reset {
            *self = Self::default();
            true
        } else {
            changed
        }
    }
}

fn directories(workspace: &Path, file: &Path) -> Vec<PathBuf> {
    let start = if file.as_os_str().is_empty() {
        workspace
    } else {
        file.parent().expect("文件绝对路径")
    };
    if workspace.as_os_str().is_empty() || !within(start, workspace) {
        return Vec::new();
    }
    start
        .ancestors()
        .take_while(|p| within(p, workspace))
        .map(Path::to_owned)
        .collect()
}

pub(super) fn nearest(
    cache: &mut Cache,
    dirs: &[PathBuf],
    markers: &[&str],
) -> Result<Option<PathBuf>> {
    for dir in dirs {
        for marker in markers {
            let path = dir.join(marker);
            cache.markers.insert(path.clone());
            if path.exists() {
                return Ok(Some(dir.clone()));
            }
        }
    }
    Ok(None)
}

// 数据字段逐项对应载荷，避免为一次构造再引入 builder。
#[allow(clippy::too_many_arguments)]
pub(super) fn auto(
    workspace: &Path,
    root: &Path,
    language: &str,
    action: &str,
    target: &str,
    label: String,
    group: &str,
    command: Vec<String>,
    cwd: &Path,
    reason: &str,
) -> Task {
    let relative = root
        .strip_prefix(workspace)
        .map(path_text)
        .unwrap_or_else(|_| path_text(root));
    Task {
        id: format!("auto:{language}:{relative}:{action}:{target}"),
        label,
        source: "auto".into(),
        group: group.into(),
        project_root: path_text(root),
        command,
        cwd: path_text(cwd),
        env: HashMap::new(),
        enabled: reason.is_empty(),
        reason: reason.into(),
        batch: false,
        cmake: None,
    }
}

/// Go 文件的第一个真实词法声明；构建标签和注释里的 package 不参与判断。
fn package_main(text: &str) -> bool {
    let mut rest = text.trim_start_matches('\u{feff}');
    let mut tokens = Vec::new();
    while tokens.len() < 2 {
        rest = rest.trim_start();
        if let Some(tail) = rest.strip_prefix("//") {
            rest = tail.find('\n').map_or("", |end| &tail[end + 1..]);
            continue;
        }
        if let Some(tail) = rest.strip_prefix("/*") {
            let Some(end) = tail.find("*/") else {
                return false;
            };
            rest = &tail[end + 2..];
            continue;
        }
        let end = rest
            .find(|c: char| !(c.is_alphanumeric() || c == '_'))
            .unwrap_or(rest.len());
        if end == 0 {
            return false;
        }
        tokens.push(&rest[..end]);
        rest = &rest[end..];
    }
    tokens == ["package", "main"]
}

fn go(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    file: &Path,
    dirs: &[PathBuf],
) -> Result<Vec<Task>> {
    let Some(root) = nearest(cache, dirs, &["go.mod"])? else {
        return Ok(Vec::new());
    };
    let executable = tools.find("go");
    let reason = if executable.is_some() {
        ""
    } else {
        "PATH 未找到 go"
    };
    let program = executable.map_or_else(|| "go".into(), |p| path_text(&p));
    let mut items = Vec::new();
    for (action, label, group) in [
        ("test", "Go：测试模块", "test"),
        ("build", "Go：构建模块", "build"),
    ] {
        items.push(auto(
            workspace,
            &root,
            "go",
            action,
            "module",
            label.into(),
            group,
            vec![program.clone(), action.into(), "./...".into()],
            &root,
            reason,
        ));
    }
    if file.extension().is_some_and(|e| e == "go") {
        let cwd = file.parent().expect("Go 文件目录");
        let package = path_text(cwd.strip_prefix(&root).expect("向上找到模块"));
        items.push(auto(
            workspace,
            &root,
            "go",
            "test",
            &package,
            "Go：测试当前包".into(),
            "test",
            vec![program.clone(), "test".into(), ".".into()],
            cwd,
            reason,
        ));
        if package_main(&cache.read(file)?.unwrap_or_default()) {
            items.push(auto(
                workspace,
                &root,
                "go",
                "run",
                &package,
                "Go：运行当前包".into(),
                "run",
                vec![program, "run".into(), ".".into()],
                cwd,
                reason,
            ));
        }
    }
    Ok(items)
}

fn python(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    file: &Path,
    dirs: &[PathBuf],
    options: &Value,
) -> Result<Vec<Task>> {
    if file.extension().is_none_or(|e| e != "py") || dirs.is_empty() {
        return Ok(Vec::new());
    }
    let markers: Vec<_> = options["roots"]
        .as_array()
        .expect("门面提供 Python roots")
        .iter()
        .map(|v| v.as_str().expect("设置已校验"))
        .collect();
    let root = nearest(cache, dirs, &markers)?
        .or(nearest(cache, dirs, &[".git"])?)
        .unwrap_or_else(|| workspace.to_owned());
    let venv = root.join(".venv");
    let explicit = options["pythonPath"].as_str().unwrap_or("");
    let venv_python = venv.join("Scripts/python.exe");
    let (program, reason) = if venv.is_dir() {
        let program = path_text(&venv_python);
        if venv_python.is_file() && venv.join("pyvenv.cfg").is_file() {
            (program, String::new())
        } else {
            (
                program,
                "项目 .venv 缺少 Scripts/python.exe 或 pyvenv.cfg".into(),
            )
        }
    } else if let Some(program) = cache.python.get(&root) {
        (program.clone(), String::new())
    } else {
        let candidates = if !explicit.is_empty() {
            vec![PathBuf::from(explicit)]
        } else {
            tools.python_candidates()
        };
        // 显式解释器失败不偷换环境；PATH 可继续寻找真正可执行的解释器。
        let strict = !explicit.is_empty();
        let mut reason = "PATH 未找到可用 python.exe".to_string();
        let mut program = "python.exe".to_string();
        for candidate in candidates {
            program = path_text(&candidate);
            match tools.output(
                &[
                    program.clone(),
                    "-X".into(),
                    "utf8".into(),
                    "-S".into(),
                    "-c".into(),
                    "import sys; print(sys.executable)".into(),
                ],
                &root,
                Duration::from_secs(3),
            ) {
                Ok(out) if !out.stdout.trim().is_empty() => {
                    reason.clear();
                    break;
                }
                Ok(_) => reason = format!("解释器没有返回 sys.executable：{program}"),
                Err(e) => reason = format!("{e:#}"),
            }
            log::warn!("Python 任务探测：{program}：{reason}");
            if strict {
                break;
            }
        }
        if reason.is_empty() {
            cache.python.insert(root.clone(), program.clone());
        }
        (program, reason)
    };
    let mut items = vec![auto(
        workspace,
        &root,
        "python",
        "run",
        &path_text(file.strip_prefix(&root).unwrap_or(file)),
        "Python：运行当前文件".into(),
        "run",
        vec![program.clone(), path_text(file)],
        file.parent().expect("Python 文件目录"),
        &reason,
    )];
    let mut pytest = false;
    let mut django = None;
    for dir in dirs.iter().take_while(|p| within(p, &root)) {
        for marker in ["pytest.ini", ".pytest.ini", "conftest.py"] {
            pytest |= cache.read(&dir.join(marker))?.is_some();
        }
        for (marker, section) in [
            ("pyproject.toml", "[tool.pytest.ini_options]"),
            ("tox.ini", "[pytest]"),
            ("setup.cfg", "[pytest]"),
        ] {
            if let Some(text) = cache.read(&dir.join(marker))? {
                pytest |= text.lines().any(|line| line.trim() == section);
            }
        }
        if cache.read(&dir.join("manage.py"))?.is_some() && django.is_none() {
            django = Some(dir);
        }
    }
    if pytest {
        items.push(auto(
            workspace,
            &root,
            "python",
            "test",
            "pytest",
            "Python：pytest".into(),
            "test",
            vec![program.clone(), "-m".into(), "pytest".into()],
            &root,
            &reason,
        ));
    }
    if let Some(cwd) = django {
        items.push(auto(
            workspace,
            &root,
            "python",
            "runserver",
            "django",
            "Python：Django runserver".into(),
            "run",
            vec![program, "manage.py".into(), "runserver".into()],
            cwd,
            &reason,
        ));
    }
    Ok(items)
}

fn rust(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    file: &Path,
    dirs: &[PathBuf],
) -> Result<Vec<Task>> {
    let Some(project) = nearest(cache, dirs, &["Cargo.toml"])? else {
        return Ok(Vec::new());
    };
    let program = tools
        .find("cargo")
        .context("PATH 未找到 cargo，无法读取包和 target")?;
    let program = path_text(&program);
    let manifest = project.join("Cargo.toml");
    let metadata = if let Some(value) = cache.cargo.get(&manifest) {
        value.clone()
    } else {
        let probe_directory = std::env::temp_dir().join("Kestrel/tasks");
        std::fs::create_dir_all(&probe_directory).context("创建任务工具探测目录")?;
        let output = tools.output_env(
            &[
                program.clone(),
                "metadata".into(),
                "--no-deps".into(),
                "--format-version=1".into(),
                "--manifest-path".into(),
                path_text(&manifest),
            ],
            &probe_directory,
            &HashMap::from([("RUSTUP_AUTO_INSTALL".into(), "0".into())]),
            Duration::from_secs(15),
        )?;
        let metadata: Value =
            serde_json::from_str(&output.stdout).context("Cargo metadata JSON 无效")?;
        cache.cargo.insert(manifest.clone(), metadata.clone());
        metadata
    };
    let root = Path::new(
        metadata["workspace_root"]
            .as_str()
            .context("Cargo metadata 缺 workspace_root")?,
    );
    cache.read(&root.join("Cargo.toml"))?;
    let members: HashSet<_> = metadata["workspace_members"]
        .as_array()
        .context("Cargo metadata 缺 workspace_members")?
        .iter()
        .filter_map(Value::as_str)
        .collect();
    let packages: Vec<_> = metadata["packages"]
        .as_array()
        .context("Cargo metadata 缺 packages")?
        .iter()
        .filter(|p| p["id"].as_str().is_some_and(|id| members.contains(id)))
        .collect();
    let mut selected = None;
    for package in &packages {
        let manifest = Path::new(
            package["manifest_path"]
                .as_str()
                .context("包缺 manifest_path")?,
        );
        cache.read(manifest)?;
        let directory = manifest.parent().expect("Cargo 清单目录");
        // Cargo隐式目标也来自这些目录；新增bin/集成测试不一定修改清单。
        for relative in [
            "src/bin",
            "src/main.rs",
            "src/lib.rs",
            "tests",
            "examples",
            "benches",
            ".cargo/config",
            ".cargo/config.toml",
        ] {
            cache.files.entry(directory.join(relative)).or_insert(None);
        }
        if !file.as_os_str().is_empty()
            && within(file, directory)
            && selected.is_none_or(|(_, length)| path_text(directory).len() > length)
        {
            selected = Some((*package, path_text(directory).len()));
        }
    }
    let mut items = Vec::new();
    let scope = selected.map(|(p, _)| p);
    let name = scope
        .and_then(|p| p["name"].as_str())
        .unwrap_or("workspace");
    let project_root = scope
        .and_then(|p| p["manifest_path"].as_str())
        .map(Path::new)
        .and_then(Path::parent)
        .unwrap_or(root);
    let mut base = vec!["--manifest-path".into(), path_text(&manifest)];
    if scope.is_some() {
        base.extend(["-p".into(), name.into()]);
    } else {
        base.push("--workspace".into());
    }
    for (action, label, group) in [
        ("test", "测试", "test"),
        ("build", "构建", "build"),
        ("check", "检查", "build"),
    ] {
        let mut command = vec![program.clone(), action.into()];
        command.extend(base.clone());
        items.push(auto(
            workspace,
            project_root,
            "rust",
            action,
            name,
            format!("Rust：{label} {name}"),
            group,
            command,
            root,
            "",
        ));
    }
    for package in packages
        .into_iter()
        .filter(|p| scope.is_none_or(|selected| std::ptr::eq(*p, selected)))
    {
        let name = package["name"].as_str().context("包缺 name")?;
        let package_root = Path::new(
            package["manifest_path"]
                .as_str()
                .context("包缺 manifest_path")?,
        )
        .parent()
        .expect("包目录");
        for target in package["targets"].as_array().context("包缺 targets")? {
            let kinds = target["kind"].as_array().context("target 缺 kind")?;
            let (action, flag, group, title) = if kinds.iter().any(|v| v == "bin") {
                ("run", "--bin", "run", "运行")
            } else if scope.is_some() && kinds.iter().any(|v| v == "test") {
                ("test", "--test", "test", "测试")
            } else {
                continue;
            };
            let target = target["name"].as_str().context("target 缺 name")?;
            let command = vec![
                program.clone(),
                action.into(),
                "--manifest-path".into(),
                path_text(&manifest),
                "-p".into(),
                name.into(),
                flag.into(),
                target.into(),
            ];
            items.push(auto(
                workspace,
                package_root,
                "rust",
                action,
                &format!("{name}:{target}"),
                format!("Rust：{title} {name}/{target}"),
                group,
                command,
                root,
                "",
            ));
        }
    }
    Ok(items)
}

/// 单次完整交付，自动识别中的一个生态失败不掩盖其余生态/自定义任务。
pub fn discover(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    tasks_file: &Path,
    file: &Path,
    python_options: &Value,
) -> (Vec<Task>, Vec<ConfigError>) {
    let dirs = directories(workspace, file);
    let mut items = Vec::new();
    let mut errors = Vec::new();
    match cache.read(tasks_file).and_then(|text| match text {
        Some(text) => config::parse(&text, tasks_file, workspace, file).map_err(anyhow::Error::new),
        None => Ok(Vec::new()),
    }) {
        Ok(tasks) => items.extend(tasks),
        Err(error) => {
            if let Some(error) = error.downcast_ref::<ConfigError>() {
                errors.push(error.clone());
            } else {
                errors.push(ConfigError {
                    path: path_text(tasks_file),
                    field: "$".into(),
                    message: format!("{error:#}"),
                });
            }
        }
    }
    for (language, result) in [
        ("Go", go(cache, tools, workspace, file, &dirs)),
        (
            "Python",
            python(cache, tools, workspace, file, &dirs, python_options),
        ),
        ("Rust", rust(cache, tools, workspace, file, &dirs)),
        (
            "Java",
            super::java::discover(cache, tools, workspace, file, &dirs),
        ),
        (
            "CMake",
            super::cmake::discover(cache, tools, workspace, &dirs),
        ),
    ] {
        match result {
            Ok(tasks) => {
                if let Some(task) = tasks
                    .iter()
                    .find(|task| task.enabled && !task.reason.is_empty())
                {
                    errors.push(ConfigError {
                        path: task.project_root.clone(),
                        field: language.into(),
                        message: task.reason.clone(),
                    });
                }
                items.extend(tasks);
            }
            Err(e) => errors.push(ConfigError {
                path: path_text(file),
                field: language.into(),
                message: format!("{e:#}"),
            }),
        }
    }
    // 自定义 cwd 能对应当前已识别的项目时，保存范围限定到该项目。
    let roots: Vec<_> = items
        .iter()
        .filter(|t| t.source == "auto")
        .map(|t| t.project_root.clone())
        .collect();
    for task in items.iter_mut().filter(|t| t.source == "user") {
        if let Some(root) = roots
            .iter()
            .filter(|r| within(Path::new(&task.cwd), Path::new(r)))
            .max_by_key(|r| r.len())
        {
            task.project_root = root.clone();
        }
        // 交付列表时就保存实际入口；命令预览和最终启动使用同一份解析结果。
        let cwd = Path::new(&task.cwd);
        if let Some(program) = find_program(&task.command[0], cwd, &task.env) {
            task.command[0] = path_text(&program);
        } else {
            task.enabled = false;
            task.reason = format!("找不到程序 {}", task.command[0]);
        }
    }
    // 自动 wrapper 与用户批处理走同一个启动边界，列表展示最终的实际 argv。
    for task in &mut items {
        if Path::new(&task.command[0])
            .extension()
            .is_some_and(|ext| ext.eq_ignore_ascii_case("cmd") || ext.eq_ignore_ascii_case("bat"))
        {
            let interpreter = std::env::var("COMSPEC")
                .ok()
                .map(PathBuf::from)
                .or_else(|| tools.find("cmd"));
            match interpreter
                .context("未找到 COMSPEC/cmd.exe")
                .and_then(|program| {
                    super::windows_command::batch(&task.command, &path_text(&program))
                }) {
                Ok(command) => {
                    task.command = command;
                    task.batch = true;
                }
                Err(error) => {
                    task.enabled = false;
                    task.reason = format!("{error:#}");
                }
            }
        }
    }
    (items, errors)
}

impl std::fmt::Display for ConfigError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}：{}：{}", self.path, self.field, self.message)
    }
}
impl std::error::Error for ConfigError {}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    struct Fixture(PathBuf);
    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }
    struct FakeTools {
        metadata: Value,
        calls: Vec<Vec<String>>,
        call_cwds: Vec<PathBuf>,
        call_envs: Vec<HashMap<String, String>>,
    }
    impl Tools for FakeTools {
        fn find(&mut self, name: &str) -> Option<PathBuf> {
            Some(PathBuf::from(format!(
                "C:/tools/{}",
                if name.contains('.') {
                    name.into()
                } else {
                    format!("{name}.exe")
                }
            )))
        }
        fn python_candidates(&mut self) -> Vec<PathBuf> {
            vec!["C:/alias/python.exe".into(), "C:/real/python.exe".into()]
        }
        fn java_candidates(&mut self) -> Vec<PathBuf> {
            vec![
                "C:/old-jdk/bin/java.exe".into(),
                "C:/jdk/bin/java.exe".into(),
            ]
        }
        fn output_env(
            &mut self,
            command: &[String],
            cwd: &Path,
            env: &HashMap<String, String>,
            _: Duration,
        ) -> Result<ToolOutput> {
            self.calls.push(command.to_vec());
            self.call_cwds.push(cwd.to_owned());
            self.call_envs.push(env.clone());
            if command[0].ends_with("missing-cmake.exe") {
                bail!("找不到程序");
            }
            if command[0].ends_with("vswhere.exe") {
                return Ok(ToolOutput {
                    stdout: path_text(&cwd.join("vs")),
                    stderr: String::new(),
                });
            }
            if command.iter().any(|arg| arg == "/u") {
                return Ok(ToolOutput {
                    stdout: format!(
                        "提示\r\nKESTREL_CMAKE_ENV_BEGIN\r\nPATH={}\r\nINCLUDE=include\r\nWindowsSdkDir=sdk\r\n",
                        cwd.join("tools").display()
                    ),
                    stderr: String::new(),
                });
            }
            if command[0].ends_with("cmake.exe") {
                if std::fs::read_to_string(cwd.join("CMakePresets.json"))
                    .unwrap()
                    .contains("Ninja")
                {
                    assert_eq!(
                        env.get("INCLUDE").map(String::as_str),
                        Some("include"),
                        "清单探测必须携带开发环境"
                    );
                }
                return Ok(ToolOutput {
                    stdout: "Available presets:\n  \"dev\" - 手写条件后的清单\n  \"other\"\n"
                        .into(),
                    stderr: String::new(),
                });
            }
            if command[0].ends_with("cargo.exe") {
                return Ok(ToolOutput {
                    stdout: self.metadata.to_string(),
                    stderr: String::new(),
                });
            }
            if command[0].contains("alias") {
                bail!("exit 9009");
            }
            if command[0].contains("old-jdk") {
                return Ok(ToolOutput {
                    stdout: String::new(),
                    stderr: "java.home = C:/old-jdk\njava.version = 17.0.9".into(),
                });
            }
            Ok(ToolOutput {
                stdout: command[0].clone(),
                stderr: "java.home = C:/jdk\njava.version = 21.0.9".into(),
            })
        }
    }
    #[test]
    fn discovery_rules_table() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(
            std::env::temp_dir().join(format!("kestrel-tasks-{:x}", u64::from_le_bytes(random))),
        );
        for (index, kind) in [
            "go-main",
            "go-library",
            "boundary",
            "python-venv",
            "python-explicit",
            "python-path",
            "rust-nested",
            "rust-workspace",
            "rust-lib",
            "maven",
            "maven-boot-parent",
            "maven-boot-plugin",
            "maven-multimodule",
            "maven-empty-relative",
            "maven-parent-outside",
            "maven-path",
            "java-single",
            "gradle-groovy",
            "gradle-kotlin",
            "gradle-multimodule",
            "gradle-projectdir",
            "gradle-dynamic",
            "gradle-comments",
            "gradle-conditional",
            "gradle-apply-false",
            "cmake-vs",
            "cmake-ninja",
            "cmake-inherit-user",
            "cmake-condition",
            "cmake-non-msvc",
            "cmake-version",
            "cmake-multi",
            "cmake-missing-tool",
        ]
        .iter()
        .enumerate()
        {
            let workspace = fixture.0.join(index.to_string()).join("repo");
            std::fs::create_dir_all(&workspace).unwrap();
            let write = |name: &str, text: &str| {
                let path = workspace.join(name);
                std::fs::create_dir_all(path.parent().unwrap()).unwrap();
                std::fs::write(path, text).unwrap();
            };
            let mut metadata = json!({});
            let mut python = json!({"roots":["pyproject.toml","setup.py","setup.cfg","requirements.txt"],"pythonPath":""});
            let mut expected: Vec<(String, Vec<String>, String)> = Vec::new();
            let mut expect = |group: &str, args: Vec<String>, cwd: &Path| {
                expected.push((group.into(), args, path_text(cwd)))
            };
            let file = match *kind {
                "cmake-vs" | "cmake-ninja" | "cmake-inherit-user" | "cmake-condition"
                | "cmake-non-msvc" | "cmake-version" | "cmake-multi" | "cmake-missing-tool" => {
                    let ninja = *kind == "cmake-ninja";
                    let generator = if ninja {
                        "Ninja"
                    } else {
                        "Visual Studio 17 2022"
                    };
                    write("CMakeLists.txt", "project(fixture LANGUAGES CXX)");
                    write("src/nested/CMakeLists.txt", "# 不能截断上层preset项目");
                    write("src/nested/test.cpp", "int value;");
                    write("tools/cl.exe", "fixture");
                    write("tools/ninja.exe", "fixture");
                    let base = json!({"name":"base","hidden":true,"generator":generator,"binaryDir":"${sourceDir}/build/${presetName}","cacheVariables":{"CMAKE_CXX_COMPILER":"cl"},"environment":{"FROM_BASE":"1"}});
                    let config = json!({"name":"dev","inherits":"base"});
                    let mut presets = json!({"version":6,"configurePresets":[base.clone(),config.clone()],"buildPresets":[{"name":"dev","configurePreset":"dev"}],"testPresets":[{"name":"dev","configurePreset":"dev"}]});
                    if *kind == "cmake-inherit-user" {
                        write(
                            "included/base.json",
                            &json!({"version":6,"configurePresets":[base]}).to_string(),
                        );
                        presets["include"] = json!(["included/base.json"]);
                        presets["configurePresets"] = json!([]);
                        write("CMakeUserPresets.json", &json!({"version":6,"configurePresets":[{"name":"dev","inherits":"base","environment":{"FROM_BASE":null},"binaryDir":"${fileDir}/build/${presetName}"}]}).to_string());
                    } else if *kind == "cmake-condition" {
                        presets["configurePresets"].as_array_mut().unwrap().push(
                            json!({"name":"hidden-by-cmake","inherits":"base","condition":false}),
                        );
                    } else if *kind == "cmake-non-msvc" {
                        presets["configurePresets"][0]["cacheVariables"]["CMAKE_CXX_COMPILER"] =
                            json!("clang-cl");
                    } else if *kind == "cmake-version" {
                        presets["version"] = json!(11);
                    } else if *kind == "cmake-missing-tool" {
                        presets["configurePresets"][0]["cmakeExecutable"] =
                            json!("missing-cmake.exe");
                    } else if *kind == "cmake-multi" {
                        presets["configurePresets"]
                            .as_array_mut()
                            .unwrap()
                            .push(json!({"name":"other","inherits":"base"}));
                    }
                    write("CMakePresets.json", &presets.to_string());
                    write(
                        "build/dev/CMakeCache.txt",
                        &format!(
                            "CMAKE_HOME_DIRECTORY:INTERNAL={}\nCMAKE_GENERATOR:INTERNAL={generator}\nCMAKE_CACHE_MAJOR_VERSION:INTERNAL=3\nCMAKE_CACHE_MINOR_VERSION:INTERNAL=31\nCMAKE_CACHE_PATCH_VERSION:INTERNAL=6\n",
                            path_text(&workspace)
                        ),
                    );
                    write(
                        "build/dev/CMakeFiles/3.31.6-msvc6/CMakeCXXCompiler.cmake",
                        "set(CMAKE_CXX_COMPILER \"C:/tools/cl.exe\")\nset(CMAKE_CXX_COMPILER_ID \"MSVC\")\n",
                    );
                    for (group, command) in [
                        ("build", vec!["C:/tools/cmake.exe", "--preset", "dev"]),
                        (
                            "build",
                            vec!["C:/tools/cmake.exe", "--build", "--preset", "dev"],
                        ),
                        ("test", vec!["C:/tools/ctest.exe", "--preset", "dev"]),
                    ] {
                        if *kind == "cmake-version" {
                            continue;
                        }
                        if *kind == "cmake-multi" && command.len() == 4 {
                            expect(
                                "build",
                                vec![
                                    "C:/tools/cmake.exe".into(),
                                    "--preset".into(),
                                    "other".into(),
                                ],
                                &workspace,
                            );
                        }
                        expect(
                            group,
                            if *kind == "cmake-non-msvc" {
                                vec!["cmake".into()]
                            } else if *kind == "cmake-missing-tool" {
                                let executable = if group == "test" {
                                    workspace.join("ctest.exe")
                                } else {
                                    workspace.join("missing-cmake.exe")
                                };
                                std::iter::once(path_text(&executable))
                                    .chain(command.into_iter().skip(1).map(str::to_owned))
                                    .collect()
                            } else {
                                command.into_iter().map(str::to_owned).collect()
                            },
                            &workspace,
                        );
                    }
                    workspace.join("src/nested/test.cpp")
                }
                "go-main" | "go-library" | "boundary" => {
                    let source = if *kind == "go-library" {
                        "/* package main */\npackage utility\nconst note=\"package main\""
                    } else {
                        "//go:build windows\n/* package wrong */\npackage /* 注释 */ main\n"
                    };
                    write("cmd/app/main.go", source);
                    if *kind == "boundary" {
                        std::fs::write(
                            workspace.parent().unwrap().join("go.mod"),
                            "module outside",
                        )
                        .unwrap();
                    } else {
                        write("go.mod", "module example.test/tool");
                        expect(
                            "test",
                            vec!["C:/tools/go.exe".into(), "test".into(), "./...".into()],
                            &workspace,
                        );
                        expect(
                            "build",
                            vec!["C:/tools/go.exe".into(), "build".into(), "./...".into()],
                            &workspace,
                        );
                        expect(
                            "test",
                            vec!["C:/tools/go.exe".into(), "test".into(), ".".into()],
                            &workspace.join("cmd/app"),
                        );
                        if *kind == "go-main" {
                            expect(
                                "run",
                                vec!["C:/tools/go.exe".into(), "run".into(), ".".into()],
                                &workspace.join("cmd/app"),
                            );
                        }
                    }
                    workspace.join("cmd/app/main.go")
                }
                "python-venv" | "python-explicit" | "python-path" => {
                    write(
                        "pyproject.toml",
                        "[project]\nname='demo'\n[tool.pytest.ini_options]\n",
                    );
                    write("src/app.py", "print('ok')");
                    write("manage.py", "# django");
                    python["pythonPath"] = json!("C:/chosen/python.exe");
                    let program = match *kind {
                        "python-venv" => {
                            write(".venv/Scripts/python.exe", "fixture");
                            write(".venv/pyvenv.cfg", "home = python");
                            path_text(&workspace.join(".venv/Scripts/python.exe"))
                        }
                        "python-explicit" => "C:/chosen/python.exe".into(),
                        _ => {
                            python["pythonPath"] = json!("");
                            "C:/real/python.exe".into()
                        }
                    };
                    expect(
                        "run",
                        vec![program.clone(), path_text(&workspace.join("src/app.py"))],
                        &workspace.join("src"),
                    );
                    expect(
                        "test",
                        vec![program.clone(), "-m".into(), "pytest".into()],
                        &workspace,
                    );
                    expect(
                        "run",
                        vec![program, "manage.py".into(), "runserver".into()],
                        &workspace,
                    );
                    workspace.join("src/app.py")
                }
                "maven"
                | "maven-boot-parent"
                | "maven-boot-plugin"
                | "maven-multimodule"
                | "maven-empty-relative"
                | "maven-parent-outside"
                | "maven-path" => {
                    let parent = "<project><build><pluginManagement><plugins><plugin><artifactId>spring-boot-maven-plugin</artifactId></plugin></plugins></pluginManagement></build></project>";
                    let multi = matches!(*kind, "maven-multimodule" | "maven-empty-relative");
                    let module = if multi {
                        workspace.join("child")
                    } else {
                        workspace.clone()
                    };
                    let xml = match *kind {
                        "maven-boot-parent" => {
                            "<project><parent><artifactId>spring-boot-starter-parent</artifactId><relativePath/></parent></project>"
                        }
                        "maven-boot-plugin" => {
                            "<m:project xmlns:m='http://maven.apache.org/POM/4.0.0'><m:build><m:plugins><m:plugin><m:artifactId>spring-boot-maven-plugin</m:artifactId></m:plugin></m:plugins></m:build></m:project>"
                        }
                        "maven-multimodule" | "maven-parent-outside" => {
                            "<project><parent><artifactId>base</artifactId></parent></project>"
                        }
                        "maven-empty-relative" => {
                            "<project><parent><artifactId>base</artifactId><relativePath/></parent></project>"
                        }
                        _ => {
                            "<project><!-- <parent><artifactId>spring-boot-starter-parent</artifactId></parent> --><dependencies><dependency><artifactId>spring-boot-maven-plugin</artifactId></dependency></dependencies></project>"
                        }
                    };
                    if multi {
                        write("pom.xml", parent);
                    }
                    if *kind == "maven-parent-outside" {
                        std::fs::write(workspace.parent().unwrap().join("pom.xml"), parent)
                            .unwrap();
                    }
                    write(if multi { "child/pom.xml" } else { "pom.xml" }, xml);
                    write(
                        if multi {
                            "child/src/Foo.java"
                        } else {
                            "src/Foo.java"
                        },
                        "class Foo {}",
                    );
                    if *kind != "maven-path" {
                        write("mvnw.cmd", "@echo off\n");
                    }
                    // 手写 Windows 批处理 argv，避免用被测 batch 编码器生成期望。
                    let mut actions =
                        vec![("compile", "build"), ("test", "test"), ("package", "build")];
                    if matches!(
                        *kind,
                        "maven-boot-parent" | "maven-boot-plugin" | "maven-multimodule"
                    ) {
                        actions.push(("spring-boot:run", "run"));
                    }
                    for (action, group) in actions {
                        let wrapper = if *kind == "maven-path" {
                            "C:\\tools\\mvn.cmd".into()
                        } else {
                            path_text(&workspace.join("mvnw.cmd")).replace('/', "\\")
                        };
                        let args = if action == "package" {
                            "\"package\" \"-DskipTests\"".into()
                        } else {
                            format!("\"{action}\"")
                        };
                        expect(
                            group,
                            vec![
                                std::env::var("COMSPEC")
                                    .unwrap_or("C:/tools/cmd.exe".into())
                                    .replace('\\', "/"),
                                "/d".into(),
                                "/s".into(),
                                "/e:ON".into(),
                                "/v:OFF".into(),
                                "/c".into(),
                                format!("\"\"{wrapper}\" {args}\""),
                            ],
                            &module,
                        );
                    }
                    module.join("src/Foo.java")
                }
                "gradle-groovy" | "gradle-kotlin" | "gradle-multimodule" | "gradle-projectdir"
                | "gradle-dynamic" | "gradle-comments" | "gradle-conditional"
                | "gradle-apply-false" => {
                    let nested = matches!(
                        *kind,
                        "gradle-multimodule"
                            | "gradle-projectdir"
                            | "gradle-dynamic"
                            | "gradle-conditional"
                    );
                    let module = if *kind == "gradle-projectdir" {
                        "components/app"
                    } else if nested {
                        "app"
                    } else {
                        ""
                    };
                    let source = match *kind {
                        "gradle-groovy" => {
                            "plugins { id 'org.springframework.boot' version '4.0.0' }"
                        }
                        "gradle-kotlin" => {
                            "plugins { id(\"org.springframework.boot\") version \"4.0.0\" }"
                        }
                        "gradle-multimodule" => "apply plugin: 'org.springframework.boot'",
                        "gradle-projectdir" => "apply(plugin = \"org.springframework.boot\")",
                        "gradle-dynamic" => "plugins { id('org.springframework.boot') }",
                        "gradle-conditional" => "plugins { id('org.springframework.boot') }",
                        "gradle-apply-false" => {
                            "plugins { id(\"org.springframework.boot\").version(\"4.0.0\").apply(false) }"
                        }
                        _ => {
                            "// id 'org.springframework.boot'\n/* apply plugin: 'org.springframework.boot' */\nval note = \"org.springframework.boot\"\nplugins { id(\"org.springframework.boot\") version \"4.0.0\" apply false }"
                        }
                    };
                    if nested {
                        write(
                            "settings.gradle.kts",
                            match *kind {
                                "gradle-projectdir" => {
                                    "include(\"app\", \":lib\")\nproject(\":app\").projectDir = file(\"components/app\")"
                                }
                                "gradle-dynamic" => "include(projectName)",
                                "gradle-conditional" => "if (flag) { include(\"app\") }",
                                _ => "include(\n\":app\",\n\"lib\"\n)",
                            },
                        );
                        write("build.gradle.kts", "plugins { java }");
                    }
                    let project = workspace.join(module);
                    write(
                        &path_text(&Path::new(module).join(if *kind == "gradle-groovy" {
                            "build.gradle"
                        } else {
                            "build.gradle.kts"
                        })),
                        source,
                    );
                    write(
                        &path_text(&Path::new(module).join("src/Foo.java")),
                        "class Foo {}",
                    );
                    write("gradlew.bat", "@echo off\n");
                    let boot = !matches!(
                        *kind,
                        "gradle-dynamic"
                            | "gradle-comments"
                            | "gradle-conditional"
                            | "gradle-apply-false"
                    );
                    let mut actions = vec![("build", "build"), ("test", "test")];
                    if boot {
                        actions.push(("bootRun", "run"));
                    }
                    for (action, group) in actions {
                        let goal = if matches!(*kind, "gradle-dynamic" | "gradle-conditional") {
                            format!(":{action}")
                        } else if nested {
                            format!(":app:{action}")
                        } else {
                            action.into()
                        };
                        let wrapper = path_text(&workspace.join("gradlew.bat")).replace('/', "\\");
                        expect(
                            group,
                            vec![
                                std::env::var("COMSPEC")
                                    .unwrap_or("C:/tools/cmd.exe".into())
                                    .replace('\\', "/"),
                                "/d".into(),
                                "/s".into(),
                                "/e:ON".into(),
                                "/v:OFF".into(),
                                "/c".into(),
                                format!("\"\"{wrapper}\" \"{goal}\" \"--no-daemon\"\""),
                            ],
                            &workspace,
                        );
                    }
                    project.join("src/Foo.java")
                }
                "java-single" => {
                    write(
                        "src/Foo.java",
                        "class Foo { public static void main(String[] args) {} }",
                    );
                    expect(
                        "run",
                        vec![
                            "C:/jdk/bin/java.exe".into(),
                            path_text(&workspace.join("src/Foo.java")),
                        ],
                        &workspace.join("src"),
                    );
                    workspace.join("src/Foo.java")
                }
                _ => {
                    write("Cargo.toml", "[workspace]\nmembers=['core']");
                    write(
                        "core/Cargo.toml",
                        "[package]\nname='core_demo'\nversion='0.1.0'",
                    );
                    write("core/src/lib.rs", "pub fn demo() {}");
                    let targets = if *kind == "rust-lib" {
                        json!([{"name":"core_demo","kind":["lib"]}])
                    } else {
                        json!([
                        {"name":"one","kind":["bin"]},{"name":"two","kind":["bin"]},{"name":"integration","kind":["test"]}])
                    };
                    metadata = json!({"workspace_root":path_text(&workspace),"workspace_members":["core-id"],"packages":[{"id":"core-id","name":"core_demo","manifest_path":path_text(&workspace.join("core/Cargo.toml")),"targets":targets}]});
                    let virtual_root = *kind == "rust-workspace";
                    let manifest = path_text(&workspace.join(if virtual_root {
                        "Cargo.toml"
                    } else {
                        "core/Cargo.toml"
                    }));
                    for (action, group) in
                        [("test", "test"), ("build", "build"), ("check", "build")]
                    {
                        let mut args = vec![
                            "C:/tools/cargo.exe".into(),
                            action.into(),
                            "--manifest-path".into(),
                            manifest.clone(),
                        ];
                        if virtual_root {
                            args.push("--workspace".into());
                        } else {
                            args.extend(["-p".into(), "core_demo".into()]);
                        }
                        expect(group, args, &workspace);
                    }
                    if *kind != "rust-lib" {
                        for (action, flag, target, group) in [
                            ("run", "--bin", "one", "run"),
                            ("run", "--bin", "two", "run"),
                            ("test", "--test", "integration", "test"),
                        ] {
                            if virtual_root && flag == "--test" {
                                continue;
                            }
                            expect(
                                group,
                                vec![
                                    "C:/tools/cargo.exe".into(),
                                    action.into(),
                                    "--manifest-path".into(),
                                    manifest.clone(),
                                    "-p".into(),
                                    "core_demo".into(),
                                    flag.into(),
                                    target.into(),
                                ],
                                &workspace,
                            );
                        }
                    }
                    workspace.join(if virtual_root {
                        "Cargo.toml"
                    } else {
                        "core/src/lib.rs"
                    })
                }
            };
            let mut tools = FakeTools {
                metadata,
                calls: Vec::new(),
                call_cwds: Vec::new(),
                call_envs: Vec::new(),
            };
            let mut cache = Cache::default();
            let (tasks, errors) = discover(
                &mut cache,
                &mut tools,
                &workspace,
                &workspace.join(".kestrel/tasks.json"),
                &file,
                &python,
            );
            if *kind == "cmake-version" {
                assert!(
                    errors.len() == 1 && errors[0].message.contains("schema2–10"),
                    "{errors:?}"
                );
            } else if matches!(*kind, "gradle-dynamic" | "gradle-conditional") {
                assert!(
                    errors.len() == 1
                        && errors[0].message
                            == "无法静态确定 Gradle 模块映射，仅列根任务；可在 tasks.json 自定义模块命令",
                    "{errors:?}"
                );
            } else {
                assert!(errors.is_empty(), "{kind}: {errors:?}");
            }
            assert_eq!(
                tasks
                    .iter()
                    .map(|t| (t.group.clone(), t.command.clone(), t.cwd.clone()))
                    .collect::<Vec<_>>(),
                expected,
                "{kind}"
            );
            if *kind == "cmake-multi" {
                assert_eq!(
                    tasks
                        .iter()
                        .filter_map(|t| t.cmake.as_ref().map(|c| c.binary_dir.clone()))
                        .collect::<Vec<_>>(),
                    [
                        path_text(&workspace.join("build/dev")),
                        path_text(&workspace.join("build/other"))
                    ]
                );
            }
            assert!(
                tasks
                    .iter()
                    .all(|t| t.enabled == (*kind != "cmake-non-msvc")
                        && if kind.starts_with("maven")
                            || kind.starts_with("gradle")
                            || *kind == "java-single"
                        {
                            t.env.get("JAVA_HOME").map(String::as_str) == Some("C:/jdk")
                                && std::env::split_paths(std::ffi::OsStr::new(&t.env["PATH"]))
                                    .next()
                                    == Some(PathBuf::from("C:/jdk/bin"))
                        } else if *kind == "cmake-ninja" {
                            t.env.get("INCLUDE").map(String::as_str) == Some("include")
                        } else {
                            t.env.is_empty()
                        }),
                "{kind}"
            );
            if kind.starts_with("rust")
                || kind.starts_with("python")
                || kind.starts_with("maven")
                || kind.starts_with("gradle")
                || *kind == "java-single"
                || kind.starts_with("cmake")
            {
                let calls = tools.calls.len();
                let _ = discover(
                    &mut cache,
                    &mut tools,
                    &workspace,
                    &workspace.join(".kestrel/tasks.json"),
                    &file,
                    &python,
                );
                assert_eq!(
                    tools.calls.len(),
                    calls,
                    "同一上下文缓存 metadata/已验证解释器"
                );
                let marker = if kind.starts_with("cmake") {
                    "CMakePresets.json"
                } else if kind.starts_with("gradle") {
                    "settings.gradle.kts"
                } else if kind.starts_with("maven") || *kind == "java-single" {
                    "pom.xml"
                } else {
                    "Cargo.toml"
                };
                assert!(
                    cache.invalidate(
                        &json!({"changes":[{"path":path_text(&workspace.join(marker))}]})
                    )
                );
            }
        }
    }

    #[test]
    fn discovery_never_runs_project_selected_executables() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(
            std::env::temp_dir().join(format!("kestrel-probe-{:x}", u64::from_le_bytes(random))),
        );
        let root = fixture.0.join("repo");
        std::fs::create_dir_all(root.join(".venv/Scripts")).unwrap();
        std::fs::create_dir_all(root.join("tools")).unwrap();
        let write = |name: &str, text: &str| {
            let path = root.join(name);
            std::fs::create_dir_all(path.parent().unwrap()).unwrap();
            std::fs::write(path, text).unwrap();
        };
        write("Cargo.toml", "[package]\nname='fixture'\nversion='0.1.0'");
        write("pyproject.toml", "[project]\nname='fixture'");
        write("app.py", "print('ok')");
        write(".venv/Scripts/python.exe", "must-not-run");
        write(".venv/pyvenv.cfg", "home = python");
        write("CMakeLists.txt", "project(fixture LANGUAGES CXX)");
        write(
            "CMakePresets.json",
            &json!({"version":6,"configurePresets":[{"name":"dev","generator":"Visual Studio 17 2022","binaryDir":"${sourceDir}/build","cmakeExecutable":"${sourceDir}/tools/marker.exe"}]}).to_string(),
        );
        write("tools/marker.exe", "must-not-run");
        let mut tools = FakeTools {
            metadata: json!({"workspace_root":path_text(&root),"workspace_members":[],"packages":[]}),
            calls: Vec::new(),
            call_cwds: Vec::new(),
            call_envs: Vec::new(),
        };
        let mut cache = Cache::default();
        let (tasks, errors) = discover(
            &mut cache,
            &mut tools,
            &root,
            &root.join(".kestrel/tasks.json"),
            &root.join("app.py"),
            &json!({"roots":["pyproject.toml"],"pythonPath":""}),
        );
        let cmake_path = path_text(&root.join("tools/marker.exe"));
        let python_path = path_text(&root.join(".venv/Scripts/python.exe"));
        let cargo = tools
            .calls
            .iter()
            .position(|call| call.get(1).is_some_and(|arg| arg == "metadata"));
        let cargo_safe = cargo.is_some_and(|index| {
            !super::super::config::within(&tools.call_cwds[index], &root)
                && tools.call_envs[index]
                    .get("RUSTUP_AUTO_INSTALL")
                    .map(String::as_str)
                    == Some("0")
        });
        let configured_cmake_is_deferred = tasks
            .iter()
            .any(|task| task.command.first() == Some(&cmake_path));
        assert!(
            errors.is_empty() && cargo_safe,
            "Cargo探测不得在仓库内选择工具链或自动安装：{errors:?}, {:?}",
            tools.call_cwds
        );
        assert!(
            tools.calls.iter().all(|call| call[0] != cmake_path) && configured_cmake_is_deferred,
            "项目cmakeExecutable只能进入待运行命令，不得在识别阶段启动：{:?}",
            tools.calls
        );
        assert!(
            tools.calls.iter().all(|call| call[0] != python_path)
                && tasks
                    .iter()
                    .any(|task| task.enabled && task.command[0] == python_path),
            "项目.venv解释器只检查文件，不得在识别阶段启动：{:?}",
            tools.calls
        );
    }

    #[test]
    fn invalid_encoded_marker_files_remain_discoverable() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(
            std::env::temp_dir().join(format!("kestrel-marker-{:x}", u64::from_le_bytes(random))),
        );
        std::fs::create_dir_all(&fixture.0).unwrap();
        // 手工构造带 BOM 的 UTF-16LE requirements.txt；识别只需要存在性。
        std::fs::write(
            fixture.0.join("requirements.txt"),
            [0xff, 0xfe, b'a', 0, b'b', 0],
        )
        .unwrap();
        let mut cache = Cache::default();
        let found = nearest(
            &mut cache,
            std::slice::from_ref(&fixture.0),
            &["requirements.txt"],
        );
        assert!(
            found.is_ok_and(|root| root.as_ref() == Some(&fixture.0))
                && cache
                    .read(&fixture.0.join("requirements.txt"))
                    .is_ok_and(|text| text.is_some()),
            "存在但非 UTF-8 的标记文件不能让识别失败"
        );
    }

    #[test]
    fn nearest_custom_marker_creation_invalidates_discovery() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(std::env::temp_dir().join(format!(
            "kestrel-custom-marker-{:x}",
            u64::from_le_bytes(random)
        )));
        for marker_name in [".git", "custom-python-root.marker"] {
            let root = fixture.0.join(marker_name.replace('.', "_"));
            std::fs::create_dir_all(&root).unwrap();
            let mut cache = Cache::default();
            let before = nearest(&mut cache, std::slice::from_ref(&root), &[marker_name]);
            let marker = root.join(marker_name);
            if marker_name == ".git" {
                std::fs::create_dir(&marker).unwrap();
            } else {
                std::fs::write(&marker, []).unwrap();
            }
            let invalidated = cache.invalidate(&json!({"changes":[{"path":path_text(&marker)}]}));
            assert!(
                before.is_ok_and(|root| root.is_none()) && invalidated,
                "首次识别后新建的根标记必须使缓存失效：{marker_name}"
            );
        }
    }

    #[test]
    fn find_program_falls_through_invalid_extensionless_windows_script() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(
            std::env::temp_dir().join(format!("kestrel-path-{:x}", u64::from_le_bytes(random))),
        );
        std::fs::create_dir_all(&fixture.0).unwrap();
        std::fs::write(fixture.0.join("npm"), "#!/bin/sh\nexit 0\n").unwrap();
        std::fs::write(fixture.0.join("npm.cmd"), "@echo off\r\n").unwrap();
        let env = HashMap::from([("PATH".into(), path_text(&fixture.0))]);
        let result = find_program("npm", Path::new(""), &env);
        assert_eq!(result.as_deref(), Some(fixture.0.join("npm.cmd").as_path()));
    }

    #[test]
    fn python_and_java_probe_output_is_explicitly_utf8() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(
            std::env::temp_dir().join(format!("kestrel-utf8-{:x}", u64::from_le_bytes(random))),
        );
        let python_root = fixture.0.join("python");
        let java_root = fixture.0.join("java");
        std::fs::create_dir_all(&python_root).unwrap();
        std::fs::create_dir_all(&java_root).unwrap();
        std::fs::write(python_root.join("pyproject.toml"), "[project]").unwrap();
        std::fs::write(python_root.join("app.py"), "print('ok')").unwrap();
        std::fs::write(java_root.join("Foo.java"), "class Foo {}").unwrap();
        let mut python_tools = FakeTools {
            metadata: json!({}),
            calls: Vec::new(),
            call_cwds: Vec::new(),
            call_envs: Vec::new(),
        };
        let _ = discover(
            &mut Cache::default(),
            &mut python_tools,
            &python_root,
            &python_root.join("tasks.json"),
            &python_root.join("app.py"),
            &json!({"roots":["pyproject.toml"],"pythonPath":""}),
        );
        let mut java_tools = FakeTools {
            metadata: json!({}),
            calls: Vec::new(),
            call_cwds: Vec::new(),
            call_envs: Vec::new(),
        };
        let _ = discover(
            &mut Cache::default(),
            &mut java_tools,
            &java_root,
            &java_root.join("tasks.json"),
            &java_root.join("Foo.java"),
            &json!({"roots":[],"pythonPath":""}),
        );
        let python_utf8 = python_tools
            .calls
            .iter()
            .any(|call| call.windows(2).any(|args| args == ["-X", "utf8"]));
        let java_utf8 = java_tools
            .calls
            .iter()
            .filter(|call| call.first().is_some_and(|program| program.contains("jdk")))
            .all(|call| {
                call.iter().any(|arg| arg == "-Dstdout.encoding=UTF-8")
                    && call.iter().any(|arg| arg == "-Dstderr.encoding=UTF-8")
            });
        assert!(
            python_utf8 && java_utf8,
            "Python和Java探测命令都应令管道输出为UTF-8"
        );
    }

    #[test]
    fn cmake_missing_generator_disables_only_its_preset() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let fixture = Fixture(std::env::temp_dir().join(format!(
            "kestrel-cmake-presets-{:x}",
            u64::from_le_bytes(random)
        )));
        std::fs::create_dir_all(&fixture.0).unwrap();
        std::fs::write(fixture.0.join("CMakeLists.txt"), "project(fixture)").unwrap();
        std::fs::write(
            fixture.0.join("CMakePresets.json"),
            json!({"version":6,"configurePresets":[
                {"name":"dev","generator":"Visual Studio 17 2022","binaryDir":"${sourceDir}/build/dev"},
                {"name":"broken","binaryDir":"${sourceDir}/build/broken"}
            ]}).to_string(),
        )
        .unwrap();
        let result = super::super::cmake::discover(
            &mut Cache::default(),
            &mut FakeTools {
                metadata: json!({}),
                calls: Vec::new(),
                call_cwds: Vec::new(),
                call_envs: Vec::new(),
            },
            &fixture.0,
            std::slice::from_ref(&fixture.0),
        );
        assert!(
            result.is_ok_and(|tasks| {
                tasks
                    .iter()
                    .any(|task| task.id.contains(":configure:dev") && task.enabled)
                    && tasks.iter().any(|task| {
                        task.id.contains(":configure:broken")
                            && !task.enabled
                            && task.reason.contains("broken")
                    })
            }),
            "缺 generator 的 preset 只能禁用自身，原因要指出 preset 名"
        );
    }
}
