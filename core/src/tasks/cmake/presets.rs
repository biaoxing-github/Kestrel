//! schema2–10的所需字段投影；条件交给真实CMake，不在这里求值。
use super::{Cache, TYPES, absolute, path_text};
use anyhow::{Context, Result, bail, ensure};
use serde_json::{Map, Value, json};
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};

#[derive(Clone)]
pub(super) struct Preset {
    pub value: Value,
    pub file: PathBuf,
    pub version: u64,
}

pub(super) type Presets = HashMap<(String, String), Preset>;

fn strings(value: &Value) -> Result<Vec<&str>> {
    match value {
        Value::Null => Ok(Vec::new()),
        Value::String(s) => Ok(vec![s]),
        Value::Array(items) => items
            .iter()
            .map(|v| v.as_str().context("需要字符串数组"))
            .collect(),
        _ => bail!("需要字符串或字符串数组"),
    }
}

pub(super) fn load(
    cache: &mut Cache,
    root: &Path,
    path: &Path,
    all: &mut Presets,
    done: &mut HashSet<PathBuf>,
    stack: &mut HashSet<PathBuf>,
) -> Result<()> {
    let path = absolute(path, root);
    if done.contains(&path) {
        return Ok(());
    }
    ensure!(
        stack.insert(path.clone()),
        "循环include：{}",
        path.display()
    );
    let text = cache
        .read(&path)?
        .with_context(|| format!("缺少preset文件 {}", path.display()))?;
    let document: Value =
        serde_json::from_str(&text).with_context(|| path.display().to_string())?;
    let version = document["version"].as_u64().context("preset缺version")?;
    ensure!(
        (2..=10).contains(&version),
        "{} version={version}，R3支持schema2–10",
        path.display()
    );
    let include_context = Preset {
        value: json!({}),
        file: path.clone(),
        version,
    };
    for include in strings(&document["include"])? {
        ensure!(version >= 4, "include需要schema4");
        if include.contains('$') {
            ensure!(version >= 7, "include宏需要schema7");
            if version < 9 {
                ensure!(
                    !include.replace("$penv{", "").contains('$'),
                    "schema7/8 include只支持$penv"
                );
            }
            ensure!(
                !include.contains("$env{")
                    && !include.contains("${presetName}")
                    && !include.contains("${generator}"),
                "include不支持preset专属宏或$env"
            );
        }
        let expanded = expand(
            include,
            root,
            &include_context,
            "",
            &HashMap::new(),
            &mut Vec::new(),
        )?;
        load(
            cache,
            root,
            &absolute(Path::new(&expanded), path.parent().expect("preset目录")),
            all,
            done,
            stack,
        )?;
    }
    for kind in TYPES {
        if let Some(items) = document[format!("{kind}Presets")].as_array() {
            for value in items {
                let name = value["name"]
                    .as_str()
                    .filter(|s| !s.is_empty())
                    .context("preset缺name")?;
                let key = (kind.into(), name.into());
                ensure!(!all.contains_key(&key), "重复{kind} preset：{name}");
                all.insert(
                    key,
                    Preset {
                        value: value.clone(),
                        file: path.clone(),
                        version,
                    },
                );
            }
        }
    }
    stack.remove(&path);
    done.insert(path);
    Ok(())
}

/// 父项按从右到左合并，左父优先；null保留到环境/缓存消费处，不能复活已取消值。
fn overlay(target: &mut Map<String, Value>, source: &Map<String, Value>) {
    for (name, value) in source {
        if matches!(name.as_str(), "environment" | "cacheVariables") && value.is_object() {
            let mut fields = target
                .get(name)
                .and_then(Value::as_object)
                .cloned()
                .unwrap_or_default();
            fields.extend(value.as_object().expect("对象").clone());
            target.insert(name.clone(), Value::Object(fields));
        } else {
            target.insert(name.clone(), value.clone());
        }
    }
}
pub(super) fn inherited(
    all: &Presets,
    kind: &str,
    name: &str,
    stack: &mut Vec<String>,
) -> Result<Preset> {
    ensure!(!stack.iter().any(|s| s == name), "循环preset继承：{name}");
    let source = all
        .get(&(kind.into(), name.into()))
        .with_context(|| format!("缺少{kind} preset {name}"))?;
    stack.push(name.into());
    let mut fields = Map::new();
    for parent in strings(&source.value["inherits"])?.into_iter().rev() {
        let mut p = inherited(all, kind, parent, stack)?
            .value
            .as_object()
            .expect("preset对象")
            .clone();
        for field in ["name", "hidden", "inherits", "displayName", "description"] {
            p.remove(field);
        }
        overlay(&mut fields, &p);
    }
    overlay(
        &mut fields,
        source.value.as_object().context("preset不是对象")?,
    );
    stack.pop();
    Ok(Preset {
        value: Value::Object(fields),
        ..source.clone()
    })
}

pub(super) fn parent_env(env: &HashMap<String, String>, name: &str) -> String {
    env.iter()
        .find(|(key, _)| key.eq_ignore_ascii_case(name))
        .map(|(_, value)| value.clone())
        .or_else(|| std::env::var(name).ok())
        .unwrap_or_default()
}
pub(super) fn expand(
    text: &str,
    root: &Path,
    preset: &Preset,
    generator: &str,
    env: &HashMap<String, String>,
    stack: &mut Vec<String>,
) -> Result<String> {
    let mut out = String::new();
    let mut rest = text;
    while let Some(index) = rest.find('$') {
        out.push_str(&rest[..index]);
        rest = &rest[index..];
        let prefix = ["${", "$env{", "$penv{", "$vendor{"]
            .into_iter()
            .find(|p| rest.starts_with(p));
        let Some(prefix) = prefix else {
            out.push('$');
            rest = &rest[1..];
            continue;
        };
        let end = rest.find('}').context("preset宏缺少 }")?;
        let key = &rest[prefix.len()..end];
        let value = match prefix {
            "$penv{" => parent_env(env, key),
            "$env{" => {
                ensure!(
                    !key.is_empty() && !stack.iter().any(|s| s == key),
                    "环境变量循环：{key}"
                );
                match preset.value["environment"]
                    .as_object()
                    .and_then(|o| o.get(key))
                {
                    Some(Value::Null) => String::new(),
                    Some(v) => {
                        stack.push(key.into());
                        let value = expand(
                            v.as_str().context("preset环境必须为字符串或null")?,
                            root,
                            preset,
                            generator,
                            env,
                            stack,
                        )?;
                        stack.pop();
                        value
                    }
                    None => parent_env(env, key),
                }
            }
            "${" => match key {
                "sourceDir" => path_text(root),
                "sourceParentDir" => path_text(root.parent().context("sourceDir无父目录")?),
                "sourceDirName" => root
                    .file_name()
                    .context("sourceDir无名称")?
                    .to_string_lossy()
                    .into_owned(),
                "presetName" => preset.value["name"]
                    .as_str()
                    .context("此处不支持presetName")?
                    .into(),
                "generator" => generator.into(),
                "hostSystemName" if preset.version >= 3 => "Windows".into(),
                "fileDir" if preset.version >= 4 => {
                    path_text(preset.file.parent().expect("preset目录"))
                }
                "pathListSep" if preset.version >= 5 => ";".into(),
                "dollar" => "$".into(),
                _ => bail!("schema{}不支持宏 ${{{key}}}", preset.version),
            },
            _ => bail!("自动任务无法展开vendor宏：{rest}"),
        };
        out.push_str(&value);
        rest = &rest[end + 1..];
    }
    out.push_str(rest);
    Ok(out)
}
