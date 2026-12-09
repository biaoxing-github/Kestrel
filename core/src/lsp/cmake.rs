//! 编译数据库选择只在LSP工作线程读取；不枚举build目录，不解释.clangd。
use anyhow::{Context, Result, ensure};
use serde_json::Value;
use std::path::{Path, PathBuf};

use crate::tasks::cmake::{absolute, validate_database_root};
use crate::tasks::config::{path_text, within};

pub const MARKERS: [&str; 5] = [
    "CMakePresets.json",
    "CMakeUserPresets.json",
    "compile_commands.json",
    ".clangd",
    "CMakeLists.txt",
];

pub fn root(path: &Path, workspace: &str, markers: &[Value]) -> Option<String> {
    let parent = path.parent()?;
    let bounded = !workspace.is_empty() && within(parent, Path::new(workspace));
    let dirs: Vec<_> = parent
        .ancestors()
        .take_while(|p| !bounded || within(p, Path::new(workspace)))
        .collect();
    let defaults = markers.iter().filter_map(Value::as_str).eq(MARKERS);
    let find = |names: &[&str]| {
        dirs.iter()
            .find(|p| names.iter().any(|m| p.join(m).exists()))
            .map(|p| path_text(p))
    };
    let found = if defaults {
        find(&MARKERS[..4]).or_else(|| find(&["CMakeLists.txt"]))
    } else {
        find(&markers.iter().filter_map(Value::as_str).collect::<Vec<_>>())
    };
    found.or_else(|| find(&[".git"])).or_else(|| {
        Some(if workspace.is_empty() {
            path_text(parent)
        } else {
            workspace.into()
        })
    })
}

#[derive(PartialEq, Eq, Clone)]
pub struct Database {
    pub directory: Option<PathBuf>,
    pub valid: bool,
    pub message: String,
}

pub fn database(
    root: &str,
    settings: &Value,
    contexts: &Value,
    command: &[String],
) -> Result<Database> {
    let root = Path::new(root);
    let mut argument = None;
    for (i, arg) in command.iter().enumerate() {
        if let Some(path) = arg.strip_prefix("--compile-commands-dir=") {
            argument = Some(path);
        } else if arg == "--compile-commands-dir" {
            argument = Some(
                command
                    .get(i + 1)
                    .context("--compile-commands-dir缺目录")?
                    .as_str(),
            );
        }
    }
    let setting = settings["compileCommandsDir"]
        .as_str()
        .filter(|s| !s.is_empty());
    if let (Some(a), Some(b)) = (argument, setting) {
        ensure!(
            path_text(&absolute(Path::new(a), root))
                .eq_ignore_ascii_case(&path_text(&absolute(Path::new(b), root))),
            "command与compileCommandsDir指定了不同目录"
        );
    }
    let remembered = contexts.as_array().into_iter().flatten().find(|c| {
        c["projectRoot"]
            .as_str()
            .is_some_and(|p| path_text(Path::new(p)).eq_ignore_ascii_case(&path_text(root)))
    });
    let selected_from_context = argument.is_none() && setting.is_none() && remembered.is_some();
    let selected = argument
        .or(setting)
        .map(|p| absolute(Path::new(p), root))
        .or_else(|| {
            remembered
                .and_then(|c| c["binaryDir"].as_str())
                .map(PathBuf::from)
        });
    let selected = selected.or_else(|| {
        root.ancestors().find_map(|ancestor| {
            if ancestor.join("compile_commands.json").is_file() {
                Some(ancestor.to_owned())
            } else {
                let build = ancestor.join("build");
                build
                    .join("compile_commands.json")
                    .is_file()
                    .then_some(build)
            }
        })
    });
    let valid = if let Some(directory) = &selected {
        directory.join("compile_commands.json").is_file()
            && (!selected_from_context || validate_database_root(directory, root).is_ok())
    } else {
        false
    };
    let message = if valid {
        String::new()
    } else {
        format!(
            "未确认项目编译参数（{}）：在Ninja preset打开CMAKE_EXPORT_COMPILE_COMMANDS并运行配置；.clangd由clangd解析",
            selected
                .as_ref()
                .map(|p| path_text(p))
                .unwrap_or_else(|| path_text(root))
        )
    };
    Ok(Database {
        directory: selected,
        valid,
        message,
    })
}

pub fn apply(command: &mut Vec<String>, database: &Database) {
    if !command
        .iter()
        .any(|s| s == "--compile-commands-dir" || s.starts_with("--compile-commands-dir="))
        && let Some(directory) = &database.directory
    {
        command.push(format!("--compile-commands-dir={}", directory.display()));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    #[test]
    fn database_precedence_and_context_validity() {
        let root = std::env::temp_dir().join(format!("kestrel-cmake-db-{}", std::process::id()));
        let build = root.join("build/dev");
        std::fs::create_dir_all(&build).unwrap();
        std::fs::write(build.join("compile_commands.json"), b"[]").unwrap();
        let ancestor_build = root.join("build");
        std::fs::create_dir_all(&ancestor_build).unwrap();
        std::fs::write(ancestor_build.join("compile_commands.json"), b"[]").unwrap();
        std::fs::write(
            build.join("CMakeCache.txt"),
            format!("CMAKE_HOME_DIRECTORY:INTERNAL={}\n", root.display()),
        )
        .unwrap();
        std::fs::write(root.join("CMakePresets.json"), b"{}").unwrap();
        std::fs::create_dir_all(root.join("src/inner")).unwrap();
        std::fs::write(root.join("src/CMakeLists.txt"), b"# nested").unwrap();
        let contexts = json!([{"projectRoot":path_text(&root),"binaryDir":path_text(&build),"configurePreset":"dev"}]);
        let defaults: Vec<_> = MARKERS.into_iter().map(|s| json!(s)).collect();
        assert_eq!(
            super::root(&root.join("src/inner/a.cpp"), &path_text(&root), &defaults),
            Some(path_text(&root))
        );
        for (settings, arguments, records, expected, valid) in [
            (
                json!({}),
                vec!["clangd".into()],
                contexts.clone(),
                Some(build.clone()),
                true,
            ),
            (
                json!({"compileCommandsDir":"other"}),
                vec!["clangd".into()],
                contexts.clone(),
                Some(root.join("other")),
                false,
            ),
            (
                json!({}),
                vec!["clangd".into(), "--compile-commands-dir=build/dev".into()],
                json!([]),
                Some(build.clone()),
                true,
            ),
            (
                json!({}),
                vec!["clangd".into()],
                json!([]),
                Some(ancestor_build.clone()),
                true,
            ),
        ] {
            let result = database(&path_text(&root), &settings, &records, &arguments).unwrap();
            assert_eq!((result.directory, result.valid), (expected, valid));
        }
        assert!(
            database(
                &path_text(&root),
                &json!({"compileCommandsDir":"other"}),
                &contexts,
                &["clangd".into(), "--compile-commands-dir=build/dev".into()]
            )
            .is_err()
        );
        std::fs::remove_file(build.join("compile_commands.json")).unwrap();
        assert!(
            !database(&path_text(&root), &json!({}), &contexts, &["clangd".into()])
                .unwrap()
                .valid
        );
        std::fs::remove_dir_all(root).unwrap();
    }
}
