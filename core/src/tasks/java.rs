//! Java 任务只读构建标记；不导入依赖、不启动语言服务、不分析主类。
use std::collections::{HashMap, HashSet};
use std::path::{Component, Path, PathBuf};
use std::time::Duration;

use anyhow::{Context, Result, bail, ensure};
use quick_xml::{Reader, events::Event};

use super::config::{Task, path_text, within};
use super::discover::{Cache, Tools, auto, nearest};

#[derive(Clone)]
pub(super) struct Jdk {
    program: String,
    env: HashMap<String, String>,
}

/// JAVA_HOME 候选无效才尝试 PATH；从 JVM 报告的真实 home 构造 wrapper 的环境。
fn jdk(cache: &mut Cache, tools: &mut impl Tools, cwd: &Path) -> Result<Jdk> {
    if let Some(jdk) = &cache.java {
        return Ok(jdk.clone());
    }
    let mut failures = Vec::new();
    for candidate in tools.java_candidates() {
        let output = tools.output(
            &[
                path_text(&candidate),
                "-Dstdout.encoding=UTF-8".into(),
                "-Dstderr.encoding=UTF-8".into(),
                "-XshowSettings:properties".into(),
                "-version".into(),
            ],
            cwd,
            Duration::from_secs(3),
        );
        let result = output.and_then(|output| {
            let text = format!("{}\n{}", output.stdout, output.stderr);
            let property = |name: &str| {
                text.lines().find_map(|line| {
                    let (key, value) = line.trim().split_once('=')?;
                    (key.trim() == name).then(|| value.trim())
                })
            };
            let version = property("java.version").unwrap_or("");
            ensure!(
                version
                    .split(['.', '-'])
                    .next()
                    .and_then(|v| v.parse::<u32>().ok())
                    .is_some_and(|v| v >= 21),
                "需要 JDK ≥21，实际 {version}"
            );
            let home = Path::new(property("java.home").context("Java 未返回 java.home")?);
            let bin = home.join("bin");
            let path = std::env::join_paths(std::iter::once(bin.clone()).chain(
                std::env::split_paths(&std::env::var_os("PATH").unwrap_or_default()),
            ))?;
            Ok(Jdk {
                program: path_text(&bin.join("java.exe")),
                env: HashMap::from([
                    ("JAVA_HOME".into(), path_text(home)),
                    ("PATH".into(), path.to_string_lossy().into_owned()),
                ]),
            })
        });
        match result {
            Ok(jdk) => {
                cache.java = Some(jdk.clone());
                return Ok(jdk);
            }
            Err(error) => failures.push(format!("{}：{error:#}", candidate.display())),
        }
    }
    bail!(
        "未找到可用 JDK ≥21（JAVA_HOME → PATH）：{}",
        failures.join("；")
    )
}

/// 父 POM 的 .. 先按路径组件规范化，再执行工作区边界比较。
fn clean_path(path: &Path) -> PathBuf {
    let mut result = PathBuf::new();
    for part in path.components() {
        match part {
            Component::CurDir => {}
            Component::ParentDir => {
                result.pop();
            }
            part => result.push(part.as_os_str()),
        }
    }
    result
}

#[derive(Default)]
struct Pom {
    boot: bool,
    parent: bool,
    relative: Option<String>,
}

/// 只消费指定 XML 层级，注释、dependency 和 profile 中的同名节点不能冒充插件。
fn pom(text: &str) -> Result<Pom> {
    let mut reader = Reader::from_str(text);
    reader.config_mut().expand_empty_elements = true;
    let mut stack: Vec<(String, String)> = Vec::new();
    let mut result = Pom::default();
    loop {
        match reader.read_event().context("POM XML 无效")? {
            Event::Start(tag) => {
                stack.push((tag.local_name().as_ref().to_string(), String::new()));
            }
            Event::Text(text) => {
                if let Some((_, value)) = stack.last_mut() {
                    value.push_str(&text.xml10_content());
                }
            }
            Event::CData(text) => {
                if let Some((_, value)) = stack.last_mut() {
                    value.push_str(&text.xml10_content());
                }
            }
            Event::GeneralRef(reference) => {
                if let Some((_, value)) = stack.last_mut() {
                    let escaped = format!("&{};", reference.as_ref());
                    value.push_str(&quick_xml::escape::unescape(&escaped)?);
                }
            }
            Event::End(_) => {
                let path = stack
                    .iter()
                    .map(|(name, _)| name.as_str())
                    .collect::<Vec<_>>()
                    .join("/");
                let (_, value) = stack.pop().context("POM 结束节点没有开始节点")?;
                let value = value.trim();
                match path.as_str() {
                    "project/parent" => result.parent = true,
                    "project/parent/relativePath" => result.relative = Some(value.into()),
                    "project/parent/artifactId" => {
                        result.boot |= value == "spring-boot-starter-parent"
                    }
                    "project/build/plugins/plugin/artifactId"
                    | "project/build/pluginManagement/plugins/plugin/artifactId" => {
                        result.boot |= value == "spring-boot-maven-plugin"
                    }
                    _ => {}
                }
            }
            Event::Eof => {
                ensure!(stack.is_empty(), "POM XML 未闭合");
                return Ok(result);
            }
            _ => {}
        }
    }
}

fn maven_boot(cache: &mut Cache, workspace: &Path, module: &Path) -> Result<bool> {
    let mut file = module.join("pom.xml");
    let mut seen = HashSet::new();
    while within(&file, workspace) {
        ensure!(
            seen.insert(path_text(&file).to_lowercase()),
            "POM parent relativePath 循环：{}",
            file.display()
        );
        let Some(text) = cache.read(&file)? else {
            break;
        };
        let model = pom(&text).with_context(|| file.display().to_string())?;
        if model.boot {
            return Ok(true);
        }
        if !model.parent {
            break;
        }
        let relative = model.relative.as_deref().unwrap_or("../pom.xml");
        if relative.is_empty() {
            break;
        }
        file = clean_path(&file.parent().expect("POM 所在目录").join(relative));
        if file.is_dir() {
            file.push("pom.xml");
        }
    }
    Ok(false)
}

fn wrapper(
    tools: &mut impl Tools,
    dirs: &[PathBuf],
    name: &str,
    fallback: &[&str],
) -> Option<PathBuf> {
    dirs.iter()
        .map(|dir| dir.join(name))
        .find(|path| path.is_file())
        .or_else(|| fallback.iter().find_map(|name| tools.find(name)))
}

#[derive(Debug, PartialEq)]
enum Token {
    Word(String),
    Literal(String),
    Mark(char),
}

/// 只分离注释、字符串和标点，不执行 Gradle DSL；字符串中的伪声明不参与匹配。
fn statements(text: &str) -> Vec<Vec<Token>> {
    let mut chars = text.chars().peekable();
    let mut lines = vec![Vec::new()];
    let mut parentheses = 0;
    while let Some(ch) = chars.next() {
        let token = match ch {
            '/' if chars.peek() == Some(&'/') => {
                for ch in chars.by_ref() {
                    if ch == '\n' {
                        break;
                    }
                }
                if parentheses == 0 {
                    lines.push(Vec::new());
                }
                continue;
            }
            '/' if chars.peek() == Some(&'*') => {
                chars.next();
                while let Some(ch) = chars.next() {
                    if ch == '*' && chars.peek() == Some(&'/') {
                        chars.next();
                        break;
                    }
                }
                continue;
            }
            '\'' | '"' => {
                let mut value = String::new();
                while let Some(next) = chars.next() {
                    if next == ch {
                        break;
                    }
                    if next == '\\' {
                        if let Some(escaped) = chars.next() {
                            value.push(escaped);
                        }
                    } else {
                        value.push(next);
                    }
                }
                Token::Literal(value)
            }
            '\n' | ';' if parentheses == 0 => {
                lines.push(Vec::new());
                continue;
            }
            '{' | '}' => {
                lines.push(vec![Token::Mark(ch)]);
                lines.push(Vec::new());
                continue;
            }
            '(' => {
                parentheses += 1;
                Token::Mark(ch)
            }
            ')' => {
                parentheses -= 1;
                Token::Mark(ch)
            }
            ch if ch.is_whitespace() => continue,
            ch if ch.is_alphanumeric() || ch == '_' => {
                let mut value = ch.to_string();
                while chars
                    .peek()
                    .is_some_and(|ch| ch.is_alphanumeric() || *ch == '_')
                {
                    value.push(chars.next().expect("已查看字符"));
                }
                Token::Word(value)
            }
            ch => Token::Mark(ch),
        };
        lines.last_mut().expect("已有首条语句").push(token);
    }
    lines
}

fn word(token: &Token, value: &str) -> bool {
    matches!(token, Token::Word(s) if s == value)
}
fn literal(token: &Token) -> Option<&str> {
    if let Token::Literal(value) = token
        && !value.contains('$')
    {
        return Some(value);
    }
    None
}

fn gradle_boot(text: &str) -> bool {
    statements(text).iter().any(|line| {
        let boot = match line.as_slice() {
            [id, Token::Mark('('), value, Token::Mark(')'), ..] if word(id, "id") => literal(value),
            [id, value, ..] if word(id, "id") => literal(value),
            [apply, plugin, Token::Mark(':'), value]
                if word(apply, "apply") && word(plugin, "plugin") =>
            {
                literal(value)
            }
            [
                apply,
                Token::Mark('('),
                plugin,
                Token::Mark('='),
                value,
                Token::Mark(')'),
            ] if word(apply, "apply") && word(plugin, "plugin") => literal(value),
            _ => None,
        };
        boot == Some("org.springframework.boot")
            && !line
                .windows(2)
                .any(|w| word(&w[0], "apply") && word(&w[1], "false"))
            && !line.windows(4).any(|w| {
                word(&w[0], "apply")
                    && w[1] == Token::Mark('(')
                    && word(&w[2], "false")
                    && w[3] == Token::Mark(')')
            })
    })
}

/// 字面 include 和 projectDir 是唯一可推导模块路径的来源；动态语句回到根任务并说明原因。
fn gradle_target(text: &str, root: &Path, module: &Path) -> Option<String> {
    if root == module {
        return Some(String::new());
    }
    let mut projects = HashMap::<String, PathBuf>::new();
    let mut overrides = Vec::new();
    let mut depth = 0;
    for line in statements(text) {
        if line.as_slice() == [Token::Mark('{')] {
            depth += 1;
        }
        if line.as_slice() == [Token::Mark('}')] {
            depth -= 1;
        }
        if line.first().is_some_and(|t| word(t, "include")) {
            if depth != 0 {
                return None;
            }
            let mut args = &line[1..];
            if args.first() == Some(&Token::Mark('(')) && args.last() == Some(&Token::Mark(')')) {
                args = &args[1..args.len() - 1];
            }
            for (i, token) in args.iter().enumerate() {
                if i % 2 == 1 {
                    if token != &Token::Mark(',') {
                        return None;
                    }
                    continue;
                }
                let name = literal(token)?.trim_matches(':');
                if name.is_empty() {
                    return None;
                }
                let mut prefix = String::new();
                for component in name.split(':') {
                    prefix.push(':');
                    prefix.push_str(component);
                    projects.entry(prefix.clone()).or_insert_with(|| {
                        clean_path(&root.join(prefix.trim_start_matches(':').replace(':', "/")))
                    });
                }
            }
        } else if line.iter().any(|t| word(t, "projectDir")) {
            if depth != 0 {
                return None;
            }
            match line.as_slice() {
                [
                    project,
                    Token::Mark('('),
                    name,
                    Token::Mark(')'),
                    Token::Mark('.'),
                    property,
                    Token::Mark('='),
                    file,
                    Token::Mark('('),
                    path,
                    Token::Mark(')'),
                ] if word(project, "project")
                    && word(property, "projectDir")
                    && word(file, "file") =>
                {
                    overrides.push((
                        format!(":{}", literal(name)?.trim_matches(':')),
                        clean_path(&root.join(literal(path)?)),
                    ));
                }
                _ => return None,
            }
        }
    }
    for (name, path) in overrides {
        *projects.get_mut(&name)? = path;
    }
    let mut matches = projects
        .iter()
        .filter(|(_, path)| path_text(path).eq_ignore_ascii_case(&path_text(module)));
    let result = matches.next().map(|(name, _)| name.clone());
    if matches.next().is_some() {
        None
    } else {
        result
    }
}

fn gradle_tasks(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    module: &Path,
    dirs: &[PathBuf],
    jdk_error: &str,
) -> Result<Vec<Task>> {
    let ancestors: Vec<_> = dirs.iter().filter(|d| within(module, d)).cloned().collect();
    let settings = nearest(
        cache,
        &ancestors,
        &["settings.gradle", "settings.gradle.kts"],
    )?;
    let wrapper_root = ancestors
        .iter()
        .find(|dir| dir.join("gradlew.bat").is_file());
    let root = settings
        .as_ref()
        .or(wrapper_root)
        .map_or(module, |p| p.as_path());
    let mut target = if root == module {
        Some(String::new())
    } else {
        None
    };
    if settings.is_some() {
        for name in ["settings.gradle", "settings.gradle.kts"] {
            if let Some(text) = cache.read(&root.join(name))? {
                target = gradle_target(&text, root, module);
                break;
            }
        }
    }
    let warning = if target.is_none() {
        "无法静态确定 Gradle 模块映射，仅列根任务；可在 tasks.json 自定义模块命令"
    } else {
        ""
    };
    let project = if target.is_some() { module } else { root };
    let mut boot = false;
    for name in ["build.gradle", "build.gradle.kts"] {
        if let Some(text) = cache.read(&project.join(name))? {
            boot = gradle_boot(&text);
            break;
        }
    }
    let program = wrapper(
        tools,
        &ancestors,
        "gradlew.bat",
        &["gradle.bat", "gradle.cmd", "gradle.exe"],
    );
    let reason = if !jdk_error.is_empty() {
        jdk_error
    } else if program.is_none() {
        "未找到 gradlew.bat / PATH Gradle"
    } else {
        ""
    };
    let program = program
        .map(|p| path_text(&p))
        .unwrap_or_else(|| "gradle.bat".into());
    let mut actions = vec![("build", "构建", "build"), ("test", "测试", "test")];
    if boot {
        actions.push(("bootRun", "运行 Spring Boot", "run"));
    }
    Ok(actions
        .into_iter()
        .map(|(action, title, group)| {
            let prefix = target.as_deref().unwrap_or("");
            // 多项目根也显式使用 :task，不能隐式选择所有子模块的同名任务。
            let goal = if settings.is_some() {
                format!("{prefix}:{action}")
            } else {
                action.into()
            };
            let mut task = auto(
                workspace,
                project,
                "gradle",
                action,
                prefix,
                format!(
                    "Gradle：{title} {}",
                    if prefix.is_empty() {
                        "根项目"
                    } else {
                        prefix
                    }
                ),
                group,
                vec![program.clone(), goal, "--no-daemon".into()],
                root,
                reason,
            );
            if task.enabled {
                task.reason = warning.into();
            }
            task
        })
        .collect())
}

pub(super) fn discover(
    cache: &mut Cache,
    tools: &mut impl Tools,
    workspace: &Path,
    file: &Path,
    dirs: &[PathBuf],
) -> Result<Vec<Task>> {
    let maven = nearest(cache, dirs, &["pom.xml"])?;
    let gradle = nearest(
        cache,
        dirs,
        &[
            "build.gradle",
            "build.gradle.kts",
            "settings.gradle",
            "settings.gradle.kts",
        ],
    )?;
    let single = !dirs.is_empty()
        && file
            .extension()
            .is_some_and(|e| e.eq_ignore_ascii_case("java"))
        && maven.is_none()
        && gradle.is_none();
    if maven.is_none() && gradle.is_none() && !single {
        return Ok(Vec::new());
    }
    let selected = jdk(cache, tools, workspace);
    let (java, env, jdk_error) = match selected {
        Ok(jdk) => (jdk.program, jdk.env, String::new()),
        Err(error) => ("java.exe".into(), HashMap::new(), format!("{error:#}")),
    };
    let mut tasks = Vec::new();
    if let Some(module) = maven {
        let ancestors: Vec<_> = dirs
            .iter()
            .filter(|d| within(&module, d))
            .cloned()
            .collect();
        let program = wrapper(tools, &ancestors, "mvnw.cmd", &["mvn.cmd", "mvn.exe"]);
        let reason = if !jdk_error.is_empty() {
            jdk_error.as_str()
        } else if program.is_none() {
            "未找到 mvnw.cmd / PATH mvn.cmd、mvn.exe"
        } else {
            ""
        };
        let program = program
            .map(|p| path_text(&p))
            .unwrap_or_else(|| "mvn.cmd".into());
        let mut actions = vec![
            ("compile", "编译", "build"),
            ("test", "测试", "test"),
            ("package", "打包", "build"),
        ];
        if maven_boot(cache, workspace, &module)? {
            actions.push(("spring-boot:run", "运行 Spring Boot", "run"));
        }
        for (action, title, group) in actions {
            let mut command = vec![program.clone(), action.into()];
            if action == "package" {
                command.push("-DskipTests".into());
            }
            tasks.push(auto(
                workspace,
                &module,
                "maven",
                action,
                "",
                format!(
                    "Maven：{title} {}",
                    path_text(module.strip_prefix(workspace).unwrap_or(&module))
                ),
                group,
                command,
                &module,
                reason,
            ));
        }
    }
    if single {
        let root = file.parent().expect("Java 文件目录");
        tasks.push(auto(
            workspace,
            root,
            "java",
            "run",
            &path_text(file.strip_prefix(root).expect("Java 文件位于当前目录")),
            "Java：运行当前文件".into(),
            "run",
            vec![java, path_text(file)],
            root,
            &jdk_error,
        ));
    }
    if let Some(module) = gradle {
        tasks.extend(gradle_tasks(
            cache, tools, workspace, &module, dirs, &jdk_error,
        )?);
    }
    for task in &mut tasks {
        task.env = env.clone();
    }
    Ok(tasks)
}
