//! 四字段 JSONC 和三个上下文变量；不经 shell 拆分，不递归展开替换值。
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};

use serde::Serialize;
use serde_json::Value;

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Task {
    pub id: String,
    pub label: String,
    pub source: String,
    pub group: String,
    pub project_root: String,
    pub command: Vec<String>,
    pub cwd: String,
    pub env: HashMap<String, String>,
    pub enabled: bool,
    pub reason: String,
    /// 仅批处理适配器生成的 `/c` 参数是原始脚本；普通 cmd argv 仍按参数编码。
    #[serde(skip)]
    pub batch: bool,
    /// 自动配置的内部结果身份；不向任务列表暴露实现字段。
    #[serde(skip)]
    pub cmake: Option<super::cmake::Context>,
}

#[derive(Clone, Debug, Serialize)]
pub struct ConfigError {
    pub path: String,
    pub field: String,
    pub message: String,
}

pub fn path_text(path: &Path) -> String {
    path.to_string_lossy().replace('\\', "/")
}

/// 路径比较沿用 Windows 工作区规范：绝对路径、分隔符统一、不区分大小写。
pub fn within(path: &Path, root: &Path) -> bool {
    let path = path_text(path).to_lowercase();
    let root = path_text(root).trim_end_matches('/').to_lowercase();
    path == root || path.starts_with(&(root + "/"))
}

fn expand(text: &str, workspace: &Path, file: &Path) -> Result<String, String> {
    if text.contains('\0') {
        return Err("不能包含 NUL".into());
    }
    let mut result = String::new();
    let mut rest = text;
    while let Some(start) = rest.find("${") {
        result.push_str(&rest[..start]);
        let variable = &rest[start + 2..];
        let end = variable.find('}').ok_or("变量缺少 }")?;
        let value = match &variable[..end] {
            "workspace" if !workspace.as_os_str().is_empty() => path_text(workspace),
            "file" if !file.as_os_str().is_empty() => path_text(file),
            "fileDir" if !file.as_os_str().is_empty() => {
                path_text(file.parent().expect("已命名文件有目录"))
            }
            "workspace" | "file" | "fileDir" => {
                return Err(format!("缺少上下文 ${{{}}}", &variable[..end]));
            }
            name => return Err(format!("未知变量 ${{{name}}}")),
        };
        result.push_str(&value);
        rest = &variable[end + 1..];
    }
    result.push_str(rest);
    Ok(result)
}

/// 整份文件失败就不给出任何自定义命令，自动任务由发现层独立保留。
pub fn parse(
    text: &str,
    path: &Path,
    workspace: &Path,
    file: &Path,
) -> Result<Vec<Task>, ConfigError> {
    let error = |field: String, message: String| ConfigError {
        path: path_text(path),
        field,
        message,
    };
    let json = crate::jsonc::to_json(text).map_err(|e| error("$".into(), format!("{e:#}")))?;
    let value: Value = serde_json::from_str(&json).expect("JSONC 已验证语法");
    let array = value
        .as_array()
        .ok_or_else(|| error("$".into(), "顶层必须是任务数组".into()))?;
    let mut labels = HashSet::new();
    array
        .iter()
        .enumerate()
        .map(|(index, value)| {
            let prefix = format!("[{index}]");
            let fail =
                |field: &str, message: &str| error(format!("{prefix}{field}"), message.into());
            let object = value
                .as_object()
                .ok_or_else(|| fail("", "任务必须是对象"))?;
            for key in object.keys() {
                if !["label", "command", "cwd", "env"].contains(&key.as_str()) {
                    return Err(fail(&format!(".{key}"), "未知字段"));
                }
            }
            let label = value["label"]
                .as_str()
                .filter(|s| !s.trim().is_empty() && !s.contains('\0'))
                .ok_or_else(|| fail(".label", "必须是非空字符串"))?;
            if !labels.insert(label) {
                return Err(fail(".label", "任务名重复"));
            }
            let command = value["command"]
                .as_array()
                .filter(|v| !v.is_empty())
                .ok_or_else(|| fail(".command", "必须是非空字符串数组"))?;
            let command: Vec<_> = command
                .iter()
                .enumerate()
                .map(|(arg, value)| {
                    let field = format!(".command[{arg}]");
                    let text = value.as_str().ok_or_else(|| fail(&field, "必须是字符串"))?;
                    let text = expand(text, workspace, file).map_err(|e| fail(&field, &e))?;
                    if arg == 0 && text.trim().is_empty() {
                        return Err(fail(&field, "程序名不能为空"));
                    }
                    Ok(text)
                })
                .collect::<Result<_, _>>()?;
            let cwd = match object.get("cwd") {
                Some(value) => expand(
                    value.as_str().ok_or_else(|| fail(".cwd", "必须是字符串"))?,
                    workspace,
                    file,
                )
                .map_err(|e| fail(".cwd", &e))?,
                None => path_text(workspace),
            };
            let cwd = PathBuf::from(cwd);
            let cwd = if cwd.is_absolute() {
                cwd
            } else {
                workspace.join(cwd)
            };
            let mut env = HashMap::new();
            let mut names = HashSet::new();
            if let Some(value) = object.get("env") {
                for (key, value) in value
                    .as_object()
                    .ok_or_else(|| fail(".env", "必须是字符串对象"))?
                {
                    let field = format!(".env.{key}");
                    if key.is_empty() || key.contains(['=', '\0']) {
                        return Err(fail(&field, "环境变量名无效"));
                    }
                    if !names.insert(key.to_lowercase()) {
                        return Err(fail(&field, "环境变量名不区分大小写，不能重复"));
                    }
                    let text = value.as_str().ok_or_else(|| fail(&field, "必须是字符串"))?;
                    env.insert(
                        key.clone(),
                        expand(text, workspace, file).map_err(|e| fail(&field, &e))?,
                    );
                }
            }
            Ok(Task {
                id: format!("user:{label}"),
                label: label.into(),
                source: "user".into(),
                group: "run".into(),
                project_root: path_text(workspace),
                command,
                cwd: path_text(&cwd),
                env,
                enabled: true,
                reason: String::new(),
                batch: false,
                cmake: None,
            })
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn jsonc_validation_and_single_pass_variables() {
        let root = Path::new("D:/repo");
        let file = Path::new("D:/repo/中文/a.py");
        let tasks = parse(r#"[// 注释
            {"label":"运行","command":["python","${file}",""],"cwd":"${fileDir}","env":{"ROOT":"${workspace}"}},
        ]"#, Path::new("tasks.json"), root, file).unwrap();
        assert_eq!(
            (
                &tasks[0].id,
                &tasks[0].command,
                &tasks[0].cwd,
                &tasks[0].env["ROOT"]
            ),
            (
                &"user:运行".to_string(),
                &vec!["python".into(), "D:/repo/中文/a.py".into(), "".into()],
                &"D:/repo/中文".into(),
                &"D:/repo".into()
            )
        );
        for (text, field) in [
            (r#"{}"#, "$"),
            (r#"[null]"#, "[0]"),
            (r#"[{"label":"a","command":[]}]"#, "[0].command"),
            (r#"[{"label":"a","command":[""]}]"#, "[0].command[0]"),
            (
                r#"[{"label":"a","command":["x","${bad}"]}]"#,
                "[0].command[1]",
            ),
            (
                r#"[{"label":"a","command":["x"],"env":{"PATH":"a","Path":"b"}}]"#,
                "[0].env.Path",
            ),
            (
                r#"[{"label":"a","command":["x"],"env":{"A=B":"x"}}]"#,
                "[0].env.A=B",
            ),
            (
                r#"[{"label":"a","command":["x"],"extra":true}]"#,
                "[0].extra",
            ),
            (
                r#"[{"label":"a","command":["x"]},{"label":"a","command":["x"]}]"#,
                "[1].label",
            ),
        ] {
            assert_eq!(
                parse(text, Path::new("tasks.json"), root, file)
                    .unwrap_err()
                    .field,
                field,
                "{text}"
            );
        }
        assert_eq!(
            expand("${file}", root, Path::new("D:/repo/${workspace}.py")).unwrap(),
            "D:/repo/${workspace}.py"
        );
        assert!(expand("${file}", root, Path::new("")).is_err());
    }
}
