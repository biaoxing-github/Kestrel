//! CMake负责条件和合法preset校验；这里只投影任务、开发环境和成功配置身份。
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::time::Duration;

use anyhow::{Context as _, Result, bail, ensure};
use serde::Serialize;
use serde_json::Value;

mod presets;
mod result;
use presets::{Preset, Presets, expand, inherited, load, parent_env};
pub use result::{validate, validate_database_root};

use super::config::{Task, path_text};
use super::discover::{Cache, Tools, auto, find_program};

const TIMEOUT: Duration = Duration::from_secs(15);
const TYPES: [&str; 3] = ["configure", "build", "test"];
const ENV_MARKER: &str = "KESTREL_CMAKE_ENV_BEGIN";

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Context {
    pub project_root: String,
    pub configure_preset: String,
    pub binary_dir: String,
    #[serde(skip)]
    pub generator: String,
}

pub fn absolute(path: &Path, root: &Path) -> PathBuf {
    let path = if path.is_absolute() {
        path.to_owned()
    } else {
        root.join(path)
    };
    let mut clean = PathBuf::new();
    for part in path.components() {
        match part {
            std::path::Component::CurDir => {}
            std::path::Component::ParentDir => {
                clean.pop();
            }
            _ => clean.push(part),
        }
    }
    clean
}

fn scalar(value: &Value) -> Option<&str> {
    value.as_str().or_else(|| value["value"].as_str())
}
fn vs_install(tools: &mut impl Tools, root: &Path, preset: &Preset) -> Result<PathBuf> {
    ensure!(
        preset.value["vendor"]["microsoft.com/VisualStudioSettings/CMake/1.0"].is_null(),
        "VS vendor实例选择不在R3范围，请使用CMAKE_GENERATOR_INSTANCE或自定义任务"
    );
    let installer = std::env::var_os("ProgramFiles(x86)")
        .map(PathBuf::from)
        .map(|p| p.join("Microsoft Visual Studio/Installer/vswhere.exe"));
    let vswhere = installer
        .filter(|p| p.is_file())
        .or_else(|| tools.find("vswhere"))
        .context("未找到VS Installer/vswhere.exe或PATH vswhere；需要VC.Tools.x86.x64")?;
    let mut command = vec![
        path_text(&vswhere),
        "-latest".into(),
        "-products".into(),
        "*".into(),
        "-requires".into(),
        "Microsoft.VisualStudio.Component.VC.Tools.x86.x64".into(),
        "-property".into(),
        "installationPath".into(),
    ];
    let instance = scalar(&preset.value["cacheVariables"]["CMAKE_GENERATOR_INSTANCE"])
        .filter(|s| !s.is_empty())
        .map(|s| {
            expand(
                s,
                root,
                preset,
                preset.value["generator"].as_str().unwrap_or(""),
                &HashMap::new(),
                &mut Vec::new(),
            )
        })
        .transpose()?;
    if instance.is_some() {
        // vswhere没有-path筛选；枚举已安装实例后精确匹配，不退回latest。
        command.retain(|s| s != "-latest");
    }
    if let Some(major) = preset.value["generator"]
        .as_str()
        .and_then(|g| g.strip_prefix("Visual Studio "))
        .and_then(|s| s.split_whitespace().next())
        .and_then(|s| s.parse::<u32>().ok())
    {
        command.extend(["-version".into(), format!("[{major}.0,{}.0)", major + 1)]);
    }
    let result = tools.output(&command, root, TIMEOUT)?;
    let location = if let Some(instance) = &instance {
        result
            .stdout
            .lines()
            .map(str::trim)
            .find(|s| {
                s.replace('\\', "/")
                    .eq_ignore_ascii_case(&instance.replace('\\', "/"))
            })
            .context("指定VS实例不存在或未安装VC组件")?
    } else {
        result.stdout.trim()
    };
    ensure!(!location.is_empty(), "vswhere未找到所需VS/MSVC实例");
    Ok(PathBuf::from(location))
}

fn development(
    tools: &mut impl Tools,
    root: &Path,
    vs: &Path,
    preset: &Preset,
) -> Result<HashMap<String, String>> {
    let arch = scalar(&preset.value["architecture"]).unwrap_or("x64");
    let target = match arch {
        "x64" | "amd64" => "amd64",
        "x86" | "Win32" => "x86",
        "arm64" => "arm64",
        _ => bail!("VsDevCmd不支持architecture={arch}"),
    };
    // 从已匹配的DevShell启动时复用现有环境；再次调用VsDevCmd会重复追加INCLUDE/LIB。
    let inherited = HashMap::new();
    let installed = parent_env(&inherited, "VSINSTALLDIR").replace('\\', "/");
    let target_env = if target == "amd64" { "x64" } else { target };
    if preset.value["toolset"].is_null()
        && installed
            .trim_end_matches('/')
            .eq_ignore_ascii_case(path_text(vs).trim_end_matches('/'))
        && parent_env(&inherited, "VSCMD_ARG_TGT_ARCH") == target_env
        && parent_env(&inherited, "VSCMD_ARG_HOST_ARCH") == "x64"
        && find_program("cl", root, &inherited).is_some_and(|p| super::config::within(&p, vs))
        && !parent_env(&inherited, "INCLUDE").is_empty()
        && !parent_env(&inherited, "WindowsSdkDir").is_empty()
    {
        return Ok(inherited);
    }
    let mut flags = format!("-arch={target} -host_arch=amd64 -no_logo");
    if let Some(toolset) = scalar(&preset.value["toolset"]) {
        let explicit_version = toolset.split(',').any(|s| s.starts_with("version="));
        for field in toolset.split(',') {
            if let Some(version) = field.strip_prefix("version=") {
                ensure!(
                    version.bytes().all(|b| b.is_ascii_digit() || b == b'.'),
                    "无法表示toolset={toolset}"
                );
                flags += &format!(" -vcvars_ver={version}");
            } else if let Some(host) = field.strip_prefix("host=") {
                ensure!(host == "x64" || host == "x86", "无法表示host={host}");
                flags = flags.replace(
                    "-host_arch=amd64",
                    &format!("-host_arch={}", if host == "x64" { "amd64" } else { "x86" }),
                );
            } else {
                let version = match field {
                    "v143" => "14.3",
                    "v142" => "14.2",
                    "v141" => "14.1",
                    _ => bail!("无法表示toolset={toolset}"),
                };
                if !explicit_version {
                    flags += &format!(" -vcvars_ver={version}");
                }
            }
        }
    }
    let script = vs.join("Common7/Tools/VsDevCmd.bat");
    let cmd = std::env::var("COMSPEC")
        .ok()
        .map(PathBuf::from)
        .or_else(|| tools.find("cmd"))
        .context("未找到cmd.exe")?;
    let script = format!(
        "\"\"{}\" {flags} && echo {ENV_MARKER} && set\"",
        script.display()
    );
    let result = tools.output_env(
        &[
            path_text(&cmd),
            "/d".into(),
            "/u".into(),
            "/s".into(),
            "/c".into(),
            script,
        ],
        root,
        &HashMap::new(),
        TIMEOUT,
    )?;
    let (_, body) = result
        .stdout
        .split_once(ENV_MARKER)
        .context("VsDevCmd未输出环境标记")?;
    let mut env: HashMap<_, _> = body
        .lines()
        .filter_map(|line| line.trim_end().split_once('='))
        .filter(|(key, _)| !key.is_empty())
        .map(|(key, value)| (key.into(), value.into()))
        .collect();
    ensure!(
        find_program("cl", root, &env).is_some()
            && !parent_env(&env, "INCLUDE").is_empty()
            && !parent_env(&env, "WindowsSdkDir").is_empty(),
        "VsDevCmd缺cl/INCLUDE/Windows SDK，检查所选架构组件"
    );
    // 未变化的父环境由CreateProcess继承，不把整份父环境作为任务载荷传给界面。
    env.retain(|name, value| std::env::var(name).ok().as_ref() != Some(value));
    Ok(env)
}

fn add_path(env: &mut HashMap<String, String>, directory: &Path) {
    let path = format!("{};{}", directory.display(), parent_env(env, "PATH"));
    env.retain(|key, _| !key.eq_ignore_ascii_case("PATH"));
    env.insert("PATH".into(), path);
}

fn msvc_only(
    root: &Path,
    preset: &Preset,
    generator: &str,
    env: &HashMap<String, String>,
) -> Result<()> {
    ensure!(
        generator == "Ninja"
            || generator == "Ninja Multi-Config"
            || generator.starts_with("Visual Studio "),
        "R3仅支持MSVC+Ninja/Visual Studio，实际generator={generator}"
    );
    for value in [
        scalar(&preset.value["cacheVariables"]["CMAKE_C_COMPILER"]),
        scalar(&preset.value["cacheVariables"]["CMAKE_CXX_COMPILER"]),
        preset.value["environment"]["CC"].as_str(),
        preset.value["environment"]["CXX"].as_str(),
    ]
    .into_iter()
    .flatten()
    {
        let expanded = expand(value, root, preset, generator, env, &mut Vec::new())?;
        let name = Path::new(&expanded)
            .file_stem()
            .unwrap_or_default()
            .to_string_lossy();
        ensure!(
            name.eq_ignore_ascii_case("cl"),
            "R3仅支持MSVC，显式编译器={expanded}"
        );
    }
    for key in ["CC", "CXX"] {
        if preset.value["environment"]
            .as_object()
            .is_some_and(|env| env.contains_key(key))
        {
            continue;
        }
        let value = parent_env(env, key);
        if !value.is_empty() {
            ensure!(
                Path::new(&value)
                    .file_stem()
                    .is_some_and(|s| s.eq_ignore_ascii_case("cl")),
                "R3仅支持MSVC，环境{key}={value}"
            );
        }
    }
    if let Some(toolset) = scalar(&preset.value["toolset"]) {
        ensure!(
            !toolset.to_lowercase().contains("clang") && !toolset.to_lowercase().contains("mingw"),
            "R3不支持toolset={toolset}"
        );
    }
    Ok(())
}

/// 条件只读真实CMake的名称列表，不根据描述/行数猜结果。
fn listed(text: &str) -> HashSet<String> {
    text.lines()
        .filter_map(|line| {
            line.trim()
                .strip_prefix('"')
                .and_then(|s| s.split_once('"'))
                .map(|(name, _)| name.to_owned())
        })
        .collect()
}

pub fn discover(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    dirs: &[PathBuf],
) -> Result<Vec<Task>> {
    let mut root = None;
    for dir in dirs {
        if dir.join("CMakeLists.txt").is_file() {
            let project = dir.join("CMakePresets.json").is_file();
            let user = dir.join("CMakeUserPresets.json").is_file();
            if project || user {
                root = Some(dir.clone());
                break;
            }
        }
    }
    let Some(root) = root else {
        return Ok(Vec::new());
    };
    if let Some(items) = cache.cmake.get(&root) {
        return Ok(items.clone());
    }
    let mut all = Presets::new();
    let mut done = HashSet::new();
    for name in ["CMakePresets.json", "CMakeUserPresets.json"] {
        let path = root.join(name);
        if cache.read(&path)?.is_some() {
            load(
                cache,
                &root,
                &path,
                &mut all,
                &mut done,
                &mut HashSet::new(),
            )?;
        }
    }
    let mut items = Vec::new();
    // 不依赖HashMap次序；每类按名称稳定排列，与任务id相互独立。
    let mut keys: Vec<_> = all.keys().cloned().collect();
    keys.sort_by_key(|(kind, name)| {
        (
            TYPES.iter().position(|k| *k == kind).expect("类型"),
            name.clone(),
        )
    });
    let mut environments: HashMap<String, HashMap<String, String>> = HashMap::new();
    let mut installations: HashMap<String, PathBuf> = HashMap::new();
    let mut lists: HashMap<String, HashSet<String>> = HashMap::new();
    let mut list_failure = None;
    for (kind, name) in keys {
        let preset = inherited(&all, &kind, &name, &mut Vec::new())?;
        if preset.value["hidden"] == true {
            continue;
        }
        let config_name = if kind == "configure" {
            name.as_str()
        } else {
            preset.value["configurePreset"]
                .as_str()
                .context("build/test缺configurePreset")?
        };
        let configure = inherited(&all, "configure", config_name, &mut Vec::new())?;
        let mut task = auto(
            workspace,
            &root,
            "cmake",
            &kind,
            &name,
            format!(
                "CMake：{} {}{}",
                match kind.as_str() {
                    "configure" => "配置",
                    "build" => "构建",
                    _ => "测试",
                },
                preset.value["displayName"].as_str().unwrap_or(&name),
                if preset.value["displayName"].is_string() {
                    format!(" ({name})")
                } else {
                    String::new()
                }
            ),
            if kind == "test" { "test" } else { "build" },
            vec!["cmake".into()],
            &root,
            "",
        );
        let result = (|| -> Result<bool> {
            let generator = configure.value["generator"]
                .as_str()
                .context("自动任务需要显式generator")?;
            let ninja = generator.starts_with("Ninja");
            let configured_tool = scalar(&configure.value["cmakeExecutable"]);
            let path_tool = tools.find("cmake");
            let vs = if ninja || path_tool.is_none() {
                let key = format!(
                    "{generator}:{}:{}",
                    configure.value["cacheVariables"]["CMAKE_GENERATOR_INSTANCE"],
                    configure.value["vendor"]
                );
                if !installations.contains_key(&key) {
                    installations.insert(key.clone(), vs_install(tools, &root, &configure)?);
                }
                Some(installations[&key].clone())
            } else {
                None
            };
            let mut env = if ninja {
                let key = format!(
                    "{}:{}:{}",
                    vs.as_ref().expect("VS").display(),
                    configure.value["architecture"],
                    configure.value["toolset"]
                );
                if !environments.contains_key(&key) {
                    environments.insert(
                        key.clone(),
                        development(tools, &root, vs.as_ref().expect("VS"), &configure)?,
                    );
                }
                environments[&key].clone()
            } else {
                HashMap::new()
            };
            msvc_only(&root, &configure, generator, &env)?;
            let cmake = if let Some(tool) = configured_tool {
                absolute(
                    Path::new(&expand(
                        tool,
                        &root,
                        &configure,
                        generator,
                        &env,
                        &mut Vec::new(),
                    )?),
                    &root,
                )
            } else if let Some(tool) = &path_tool {
                tool.clone()
            } else {
                vs.as_ref()
                    .expect("已定位VS")
                    .join("Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
            };
            // Preset 可指定仓库内 cmakeExecutable，但识别阶段只运行 PATH 或 VS 自带的 CMake。
            let probe_cmake = path_tool.clone().unwrap_or_else(|| {
                vs.as_ref()
                    .expect("PATH没有CMake时已定位VS")
                    .join("Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
            });
            let mut effective = env.clone();
            if let Some(path) = configure.value["environment"]
                .as_object()
                .and_then(|v| v.get("PATH"))
                .and_then(Value::as_str)
            {
                let path = expand(path, &root, &configure, generator, &env, &mut Vec::new())?;
                effective.retain(|key, _| !key.eq_ignore_ascii_case("PATH"));
                effective.insert("PATH".into(), path);
            }
            if ninja && find_program("ninja", &root, &effective).is_none() {
                let directory = vs
                    .as_ref()
                    .expect("VS")
                    .join("Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja");
                ensure!(
                    directory.join("ninja.exe").is_file(),
                    "未找到Ninja：{}",
                    directory.display()
                );
                add_path(&mut env, &directory);
            }
            let binary = expand(
                configure.value["binaryDir"]
                    .as_str()
                    .context("自动任务需要显式binaryDir")?,
                &root,
                &configure,
                generator,
                &env,
                &mut Vec::new(),
            )?;
            ensure!(!binary.is_empty(), "binaryDir为空");
            let context = Context {
                project_root: path_text(&root),
                configure_preset: config_name.into(),
                binary_dir: path_text(&absolute(Path::new(&binary), &root)),
                generator: generator.into(),
            };
            let mut pairs: Vec<_> = env.iter().collect();
            pairs.sort();
            let list_key = format!("{}:{kind}:{pairs:?}", probe_cmake.display());
            if !lists.contains_key(&list_key) {
                let output = tools.output_env(
                    &[path_text(&probe_cmake), format!("--list-presets={kind}")],
                    &root,
                    &env,
                    TIMEOUT,
                );
                let output = match output {
                    Ok(output) => output,
                    Err(error) => {
                        list_failure =
                            Some(format!("{} {name}：{error:#}", configure.file.display()));
                        return Err(error);
                    }
                };
                lists.insert(list_key.clone(), listed(&output.stdout));
            }
            if !lists[&list_key].contains(&name) {
                return Ok(false);
            }
            task.command = match kind.as_str() {
                "configure" => vec![path_text(&cmake), "--preset".into(), name.clone()],
                "build" => vec![
                    path_text(&cmake),
                    "--build".into(),
                    "--preset".into(),
                    name.clone(),
                ],
                _ => vec![
                    path_text(&cmake.with_file_name("ctest.exe")),
                    "--preset".into(),
                    name.clone(),
                ],
            };
            task.env = env;
            if kind == "configure" {
                task.cmake = Some(context);
            } else {
                cache.read(&Path::new(&context.binary_dir).join("CMakeCache.txt"))?;
                validate(&context).with_context(|| format!("先运行配置 {config_name}"))?;
            }
            Ok(true)
        })();
        match result {
            Ok(false) => continue,
            Ok(true) => {}
            Err(error) => {
                task.enabled = false;
                task.reason = format!("{name}：{error:#}");
            }
        }
        if let Some(error) = list_failure {
            bail!("CMake清单失败，不交付旧任务：{error}");
        }
        items.push(task);
    }
    cache.cmake.insert(root, items.clone());
    Ok(items)
}
