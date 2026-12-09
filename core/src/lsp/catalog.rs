//! 固定服务清单与查找顺序；默认命令不冒充用户显式配置。
use anyhow::{Context, Result, bail, ensure};
use serde::Deserialize;
use serde_json::{Value, json};
use std::path::{Path, PathBuf};

#[derive(Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum Method {
    GoInstall,
    Wheels,
    Zip,
    TarGz,
}
#[derive(Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum Archive {
    Zip,
    TarGz,
}
#[derive(Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Download {
    pub url: Option<String>,
    pub local_file: Option<PathBuf>,
    pub sha256: String,
    pub bytes: Option<u64>,
    pub archive: Archive,
    #[serde(default)]
    pub redirect_hosts: Vec<String>,
}
#[derive(Clone, Deserialize)]
pub struct Prerequisite {
    pub tool: String,
    pub major: u32,
    pub minor: u32,
}
#[derive(Clone, Deserialize)]
pub struct Entry {
    pub name: String,
    pub language: String,
    #[serde(default, rename = "languageAliases")]
    pub language_aliases: Vec<String>,
    pub version: String,
    pub method: Method,
    pub module: Option<String>,
    pub prerequisite: Option<Prerequisite>,
    pub command: Vec<String>,
    pub downloads: Vec<Download>,
}
impl Entry {
    /// 安装身份与LSP语言身份分开；C和C++共享一份包。
    pub fn languages(&self) -> Vec<&str> {
        let mut languages: Vec<_> = std::iter::once(self.language.as_str())
            .chain(self.language_aliases.iter().map(String::as_str))
            .collect();
        languages.sort_unstable();
        languages
    }
    pub fn install_key(&self) -> String {
        format!("{}@{}", self.name, self.version)
    }
}
pub struct Catalog {
    pub entries: Vec<Entry>,
    pub directory: PathBuf,
}
pub struct Resolved {
    pub command: Option<Vec<String>>,
    pub source: Option<&'static str>,
    pub prerequisite: Option<String>,
    pub message: String,
    pub installable: bool,
}
impl Catalog {
    pub fn new(directory: PathBuf, manifest: &str) -> Result<Self> {
        let entries: Vec<Entry> = serde_json::from_str(if manifest.is_empty() {
            include_str!("servers.json")
        } else {
            manifest
        })
        .context("语言服务清单JSON")?;
        let mut languages = std::collections::HashSet::new();
        for entry in &entries {
            for language in entry.languages() {
                ensure!(
                    matches!(language, "go" | "python" | "java" | "c" | "cpp")
                        && languages.insert(language),
                    "清单语言无效或重复：{language}"
                );
            }
            for component in [&entry.name, &entry.version] {
                ensure!(
                    !component.is_empty()
                        && component != "."
                        && component != ".."
                        && !component.contains(['/', '\\', ':']),
                    "清单目录无效：{component}"
                );
            }
            ensure!(
                !entry.command.is_empty() && entry.command.iter().all(|s| !s.is_empty()),
                "清单命令为空：{}",
                entry.name
            );
            match entry.method {
                Method::GoInstall => {
                    ensure!(
                        entry.module.as_ref().is_some_and(|s| !s.is_empty())
                            && entry.downloads.is_empty(),
                        "goInstall缺少固定module"
                    );
                }
                _ => ensure!(!entry.downloads.is_empty(), "清单缺少下载项"),
            }
            for item in &entry.downloads {
                ensure!(
                    item.sha256.len() == 64 && item.sha256.bytes().all(|b| b.is_ascii_hexdigit()),
                    "无效SHA256：{}",
                    entry.name
                );
                ensure!(
                    matches!((&item.url, &item.local_file), (Some(url), None) if url.starts_with("https://"))
                        || matches!((&item.url, &item.local_file), (None, Some(path)) if path.is_absolute()),
                    "下载项必须为HTTPS或显式绝对localFile"
                );
            }
        }
        Ok(Self { entries, directory })
    }
    pub fn entry(&self, language: &str) -> Result<&Entry> {
        self.entries
            .iter()
            .find(|e| e.languages().contains(&language))
            .with_context(|| format!("未知语言：{language}"))
    }
    pub fn install_dir(&self, entry: &Entry) -> PathBuf {
        self.directory.join(&entry.name).join(&entry.version)
    }
    pub fn resolve(&self, entry: &Entry, settings: &Value) -> Result<Resolved> {
        let mut configured: Vec<String> =
            serde_json::from_value(settings["command"].clone()).context("缺少LSP command")?;
        ensure!(!configured.is_empty(), "LSP command不能为空");
        let explicit = settings["commandExplicit"] == true;
        let executable = find_program(&configured[0]);
        if let Some(source) = selected_source(explicit, executable.is_some(), self.installed(entry))
        {
            if source != "managed" {
                // 保留实际命中的扩展名和路径，启动端不再用裸名称重新查找。
                configured[0] = executable
                    .expect("外部来源已找到入口")
                    .to_string_lossy()
                    .into_owned();
                return Ok(Resolved {
                    command: Some(configured),
                    source: Some(source),
                    prerequisite: None,
                    message: String::new(),
                    installable: false,
                });
            }
            match self.prerequisite(entry) {
                Ok(tool) => {
                    return Ok(Resolved {
                        command: Some(self.command(
                            entry,
                            &self.install_dir(entry),
                            tool.as_deref(),
                        )),
                        source: Some(source),
                        prerequisite: None,
                        message: String::new(),
                        installable: false,
                    });
                }
                Err(error) => {
                    return Ok(Resolved {
                        command: None,
                        source: None,
                        prerequisite: entry.prerequisite.as_ref().map(|p| p.tool.clone()),
                        message: format!("{error:#}"),
                        installable: false,
                    });
                }
            }
        }
        if explicit {
            return Ok(Resolved {
                command: None,
                source: None,
                prerequisite: None,
                message: format!("找不到显式配置的语言服务：{}", configured[0]),
                installable: false,
            });
        }
        let (prerequisite, message) = match self.prerequisite(entry) {
            Ok(_) => (
                None,
                format!("找不到{}，可按需安装{}", entry.name, entry.version),
            ),
            Err(error) => (
                entry.prerequisite.as_ref().map(|p| p.tool.clone()),
                format!("{error:#}"),
            ),
        };
        Ok(Resolved {
            command: None,
            source: None,
            installable: prerequisite.is_none(),
            prerequisite,
            message,
        })
    }
    pub fn installed(&self, entry: &Entry) -> bool {
        let directory = self.install_dir(entry);
        // 只检查清单中的本地入口，不扫描旧版本，也不把java.exe误当作安装内容。
        entry
            .command
            .iter()
            .filter(|arg| arg.contains("${installDir}"))
            .all(|arg| {
                Path::new(&arg.replace("${installDir}", &directory.to_string_lossy())).exists()
            })
            && directory.is_dir()
    }
    pub fn command(&self, entry: &Entry, directory: &Path, tool: Option<&Path>) -> Vec<String> {
        entry
            .command
            .iter()
            .map(|arg| {
                arg.replace("${installDir}", &directory.to_string_lossy())
                    .replace(
                        "${java}",
                        &tool
                            .map(|p| p.to_string_lossy().into_owned())
                            .unwrap_or_default(),
                    )
            })
            .collect()
    }
    pub fn prerequisite(&self, entry: &Entry) -> Result<Option<PathBuf>> {
        let Some(required) = &entry.prerequisite else {
            return Ok(None);
        };
        let mut candidates = Vec::new();
        if required.tool == "java"
            && let Some(home) = std::env::var_os("JAVA_HOME")
        {
            candidates.push(PathBuf::from(home).join("bin/java.exe"));
        }
        if let Some(path) = find_program(&required.tool) {
            candidates.push(path);
        }
        let mut actual = String::from("未在JAVA_HOME或PATH找到");
        for path in candidates {
            let mut command = crate::proc::command(&path.to_string_lossy());
            if required.tool == "go" {
                command.env("GOTOOLCHAIN", "local");
            }
            let output = command
                .arg(if required.tool == "go" {
                    "version"
                } else {
                    "-version"
                })
                .output();
            if let Ok(output) = output {
                actual = format!(
                    "{} {}",
                    String::from_utf8_lossy(&output.stdout),
                    String::from_utf8_lossy(&output.stderr)
                );
                let version = actual.split_whitespace().find_map(|s| {
                    let s = s
                        .trim_matches('"')
                        .strip_prefix("go")
                        .unwrap_or(s.trim_matches('"'));
                    if !s.as_bytes().first().is_some_and(u8::is_ascii_digit) {
                        return None;
                    }
                    let mut digits = s.split('.');
                    Some((
                        digits.next()?.parse::<u32>().ok()?,
                        digits.next().unwrap_or("0").parse::<u32>().ok()?,
                    ))
                });
                if output.status.success()
                    && version.is_some_and(|v| v >= (required.major, required.minor))
                {
                    return Ok(Some(path));
                }
            }
        }
        bail!(
            "{}需要{}≥{}.{}；{}",
            entry.name,
            required.tool,
            required.major,
            required.minor,
            actual.trim()
        )
    }
    pub fn status(&self, entry: &Entry, settings: &Value, installing: bool) -> Result<Value> {
        let resolved = self.resolve(entry, settings)?;
        Ok(
            json!({"language":entry.language,"languages":entry.languages(),"name":entry.name,"version":entry.version,
            "state":if resolved.command.is_some(){"installed"}else if resolved.prerequisite.is_some(){"missingPrerequisite"}else{"notInstalled"},
            "source":resolved.source,"installing":installing,"installable":resolved.installable,"missingPrerequisite":resolved.prerequisite,"message":resolved.message}),
        )
    }
}
fn selected_source(explicit: bool, external: bool, managed: bool) -> Option<&'static str> {
    if explicit {
        external.then_some("explicit")
    } else if external {
        Some("path")
    } else {
        managed.then_some("managed")
    }
}
fn find_program(name: &str) -> Option<PathBuf> {
    let path = Path::new(name);
    let extensions = std::env::var("PATHEXT").unwrap_or_else(|_| ".EXE;.CMD;.BAT;.COM".into());
    let probe = |path: PathBuf| {
        #[cfg(windows)]
        let launchable = |extension: &str| {
            ["exe", "cmd", "bat", "com"]
                .iter()
                .any(|item| item.eq_ignore_ascii_case(extension))
        };
        // npm同目录也生成无扩展名的POSIX脚本；Windows必须选可启动的包装入口。
        #[cfg(windows)]
        if let Some(extension) = path.extension() {
            return (launchable(&extension.to_string_lossy()) && path.is_file()).then_some(path);
        }
        #[cfg(not(windows))]
        if path.is_file() {
            return Some(path);
        }
        if path.extension().is_none() {
            for extension in extensions.split(';') {
                #[cfg(windows)]
                if !launchable(extension.trim_start_matches('.')) {
                    continue;
                }
                let p = path.with_extension(extension.trim_start_matches('.'));
                if p.is_file() {
                    return Some(p);
                }
            }
        }
        None
    };
    if path.is_absolute() || name.contains(['/', '\\']) {
        return probe(path.to_owned());
    }
    std::env::split_paths(&std::env::var_os("PATH")?).find_map(|dir| probe(dir.join(path)))
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn manifest_and_lookup_precedence() {
        let catalog = Catalog::new(PathBuf::from("servers"), "").unwrap();
        assert_eq!(
            catalog
                .entries
                .iter()
                .map(|e| (e.name.as_str(), e.version.as_str()))
                .collect::<Vec<_>>(),
            [
                ("gopls", "v0.24.0"),
                ("basedpyright", "1.40.2"),
                ("jdtls", "1.61.0"),
                ("clangd", "23.1.0")
            ]
        );
        assert_eq!(catalog.entry("c").unwrap().languages(), ["c", "cpp"]);
        for (explicit, external, managed, expected) in [
            (true, true, true, Some("explicit")),
            (true, false, true, None),
            (false, true, true, Some("path")),
            (false, false, true, Some("managed")),
            (false, false, false, None),
        ] {
            assert_eq!(selected_source(explicit, external, managed), expected);
        }
        for manifest in [r#"[{"name":"../bad"}]"#, r#"[]garbage"#] {
            assert!(Catalog::new(PathBuf::new(), manifest).is_err());
        }
    }
}
