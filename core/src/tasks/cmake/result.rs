//! 仅读取CMake生成的标准字面字段，不执行脚本。
use super::{Context, path_text};
use anyhow::{Context as _, Result, ensure};
use std::collections::HashMap;
use std::path::Path;

fn cache_values(directory: &Path) -> Result<HashMap<String, String>> {
    let path = directory.join("CMakeCache.txt");
    let text = std::fs::read_to_string(&path).with_context(|| format!("读取{}", path.display()))?;
    Ok(text
        .lines()
        .filter(|s| !s.starts_with(['#', '/']))
        .filter_map(|s| {
            let (name, value) = s.split_once('=')?;
            Some((name.split_once(':')?.0.into(), value.into()))
        })
        .collect())
}
pub fn validate_database_root(directory: &Path, root: &Path) -> Result<()> {
    let values = cache_values(directory)?;
    ensure!(
        values
            .get("CMAKE_HOME_DIRECTORY")
            .is_some_and(|v| path_text(Path::new(v)).eq_ignore_ascii_case(&path_text(root))),
        "CMakeCache源目录与项目不一致"
    );
    Ok(())
}
pub fn validate(context: &Context) -> Result<()> {
    let directory = Path::new(&context.binary_dir);
    let values = cache_values(directory)?;
    validate_database_root(directory, Path::new(&context.project_root))?;
    ensure!(
        values.get("CMAKE_GENERATOR") == Some(&context.generator),
        "CMakeCache生成器与preset不一致"
    );
    let version = ["MAJOR", "MINOR", "PATCH"]
        .map(|key| {
            values
                .get(&format!("CMAKE_CACHE_{key}_VERSION"))
                .cloned()
                .unwrap_or_default()
        })
        .join(".");
    // VS附带CMake版本带-msvc6后缀；缓存只记录数字版本，按同版本生成目录核对。
    let version_dir = std::fs::read_dir(directory.join("CMakeFiles"))?
        .filter_map(std::result::Result::ok)
        .find(|entry| {
            entry
                .file_name()
                .to_str()
                .is_some_and(|s| s == version || s.starts_with(&(version.clone() + "-")))
        })
        .context("缺少当前CMake版本的编译器目录")?
        .path();
    let mut found = false;
    for language in ["C", "CXX"] {
        let path = version_dir.join(format!("CMake{language}Compiler.cmake"));
        if !path.exists() {
            continue;
        }
        let text = std::fs::read_to_string(path)?;
        let prefix = format!("set(CMAKE_{language}_COMPILER_ID \"");
        let id = text.lines().find_map(|s| {
            s.trim()
                .strip_prefix(&prefix)
                .and_then(|v| v.strip_suffix("\")"))
        });
        ensure!(id == Some("MSVC"), "配置结果不是MSVC：{language}={id:?}");
        let prefix = format!("set(CMAKE_{language}_COMPILER \"");
        ensure!(
            text.lines().any(|s| s
                .trim()
                .strip_prefix(&prefix)
                .is_some_and(|v| v.ends_with("\")") && v.len() > 2)),
            "配置结果缺{language}编译器路径"
        );
        found = true;
    }
    ensure!(found, "配置结果缺C/C++编译器身份");
    Ok(())
}
