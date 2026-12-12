//! 同一份命令清单用于欢迎页、命令面板和父/子窗口的快捷键。
use crate::editor::Chord;
use cpui::{Key, KeyCode, Shortcut};
use serde_json::Value;

#[derive(Clone, Copy, Eq, PartialEq, Debug)]
pub(crate) enum Cmd {
    Open,
    Folder,
    Save,
    SaveAs,
    Close,
    Recent,
    NewWindow,
    FolderWindow,
    Palette,
    Settings,
    SettingsJson,
    Sidebar,
    Tree,
    Git,
    Search,
    Terminal,
    Problems,
    NextTab,
    PrevTab,
    Find,
    Replace,
    Wrap,
    Comment,
    Occurrence,
    Lf,
    CrLf,
    ThemeNext,
    ThemeMode,
    ThemeImport,
    GitRefresh,
    GitBranches,
    GitFetch,
    GitStage,
    GitUnstage,
    GitCommit,
    TaskPalette,
    TaskLast,
    TaskBuild,
    TaskStop,
    LspList,
    LspRestart,
    Complete,
    Definition,
    Implementation,
    CallHierarchy,
    References,
    NavigateBack,
    NavigateForward,
    Format,
    TerminalCopy,
    TerminalPaste,
}

pub(crate) struct Command {
    pub cmd: Cmd,
    pub id: &'static str,
    pub title: &'static str,
    pub group: &'static str,
    default: &'static str,
}

macro_rules! commands {
    ($(($variant:ident,$id:literal,$title:literal,$group:literal,$key:literal)),* $(,)?) => {
        pub(crate) const ALL: &[Command] = &[$(Command {cmd:Cmd::$variant,id:$id,title:$title,group:$group,default:$key}),*];
    };
}
commands![
    (Open, "file.open", "打开文件", "文件", "Ctrl+O"),
    (Folder, "file.openFolder", "打开文件夹", "文件", ""),
    (Save, "file.save", "保存", "文件", "Ctrl+S"),
    (SaveAs, "file.saveAs", "另存为", "文件", "Ctrl+Shift+S"),
    (Close, "file.close", "关闭标签", "文件", "Ctrl+W"),
    (
        Recent,
        "workspace.openRecent",
        "打开最近项目…",
        "文件",
        "Ctrl+Shift+O"
    ),
    (NewWindow, "window.new", "新建窗口", "窗口", ""),
    (
        FolderWindow,
        "workspace.openInNewWindow",
        "在新窗口打开项目…",
        "文件",
        ""
    ),
    (Palette, "palette.show", "命令面板", "视图", "Ctrl+K"),
    (Settings, "settings.open", "打开设置", "设置", "Ctrl+,"),
    (
        SettingsJson,
        "settings.openJson",
        "打开 settings.json",
        "设置",
        ""
    ),
    (
        Sidebar,
        "view.toggleSidebar",
        "收起 / 展开侧边栏",
        "视图",
        "Ctrl+B"
    ),
    (
        Tree,
        "view.showExplorer",
        "切换到文件树",
        "视图",
        "Ctrl+Shift+E"
    ),
    (Git, "view.showGit", "切换到 Git", "视图", "Ctrl+Shift+G"),
    (
        Search,
        "view.showSearch",
        "切换到项目搜索",
        "视图",
        "Ctrl+Shift+F"
    ),
    (
        Terminal,
        "view.toggleTerminal",
        "显示 / 隐藏终端",
        "视图",
        "Ctrl+T"
    ),
    (Problems, "view.showProblems", "显示诊断", "视图", ""),
    (NextTab, "tab.next", "下一个标签", "视图", "Ctrl+Tab"),
    (PrevTab, "tab.prev", "上一个标签", "视图", "Ctrl+Shift+Tab"),
    (Find, "editor.find", "文件内查找", "编辑", "Ctrl+F"),
    (Replace, "editor.replace", "文件内替换", "编辑", "Ctrl+H"),
    (
        Wrap,
        "editor.toggleWordWrap",
        "切换自动换行",
        "编辑",
        "Alt+Z"
    ),
    (
        Comment,
        "editor.toggleComment",
        "切换行注释",
        "编辑",
        "Ctrl+/"
    ),
    (
        Occurrence,
        "editor.addNextOccurrence",
        "选中下一个相同内容",
        "编辑",
        "Ctrl+D"
    ),
    (Lf, "editor.eolToLf", "换行符转为 LF", "编辑", ""),
    (CrLf, "editor.eolToCrlf", "换行符转为 CRLF", "编辑", ""),
    (ThemeNext, "theme.cycle", "轮换主题", "主题", "Alt+T"),
    (ThemeMode, "theme.toggleMode", "切换亮色 / 深色", "主题", ""),
    (ThemeImport, "theme.import", "导入主题…", "主题", ""),
    (GitRefresh, "git.refresh", "刷新 Git 状态", "Git", ""),
    (
        GitBranches,
        "git.switchBranch",
        "切换分支…",
        "Git",
        "Ctrl+Alt+G"
    ),
    (GitFetch, "git.fetch", "抓取远程分支", "Git", "Ctrl+Alt+F"),
    (GitStage, "git.stage", "暂存选中文件", "Git", ""),
    (GitUnstage, "git.unstage", "取消暂存选中文件", "Git", ""),
    (GitCommit, "git.commit", "提交已暂存更改", "Git", ""),
    (TaskPalette, "tasks.show", "运行任务…", "任务", "F5"),
    (TaskLast, "tasks.runLast", "运行上次任务", "任务", "Ctrl+F5"),
    (
        TaskBuild,
        "tasks.build",
        "运行构建任务",
        "任务",
        "Ctrl+Shift+B"
    ),
    (TaskStop, "tasks.stop", "停止当前任务", "任务", "Shift+F5"),
    (LspList, "lsp.install", "LSP: 安装语言服务…", "语言服务", ""),
    (LspRestart, "lsp.restart", "重启语言服务", "语言服务", ""),
    (
        Complete,
        "editor.complete",
        "触发代码补全",
        "编辑",
        "Ctrl+Space"
    ),
    (
        Definition,
        "editor.goToDefinition",
        "跳转到定义",
        "编辑",
        "F12"
    ),
    (
        Implementation,
        "editor.goToImplementation",
        "跳转到实现",
        "编辑",
        "Ctrl+F12"
    ),
    (
        CallHierarchy,
        "editor.callHierarchy",
        "查看调用层级",
        "编辑",
        "Ctrl+Alt+H"
    ),
    (
        References,
        "editor.findReferences",
        "查找引用",
        "编辑",
        "Alt+F7"
    ),
    (
        NavigateBack,
        "editor.navigateBack",
        "返回上一位置",
        "编辑",
        "Alt+Left"
    ),
    (
        NavigateForward,
        "editor.navigateForward",
        "前进到下一位置",
        "编辑",
        "Alt+Right"
    ),
    (Format, "editor.format", "格式化文档", "编辑", "Shift+Alt+F"),
    (TerminalCopy, "terminal.copy", "复制终端选区", "终端", ""),
    (TerminalPaste, "terminal.paste", "粘贴到终端", "终端", ""),
];

pub(crate) fn entry(cmd: Cmd) -> &'static Command {
    ALL.iter().find(|c| c.cmd == cmd).expect("动作已注册")
}

impl Command {
    pub fn binding<'a>(&self, values: &'a Value) -> &'a str {
        values["keybindings"][self.id]
            .as_str()
            .unwrap_or(self.default)
    }
    pub fn shortcut(&self, values: &Value) -> Option<Shortcut> {
        parse_binding(self.binding(values))
    }
}

pub(crate) fn parse_binding(binding: &str) -> Option<Shortcut> {
    // 设置沿用 Qt 的 Ctrl+Shift+F 表示；CPUI 使用连字符分隔修饰键。
    let normalized = binding.replace('+', "-");
    Shortcut::parse(&normalized)
}

pub(crate) fn bindings(values: &Value) -> Vec<(Cmd, Shortcut, Option<Chord>)> {
    let mut keys: Vec<_> = ALL
        .iter()
        .filter_map(|cmd| {
            let shortcut = cmd.shortcut(values)?;
            Some((cmd.cmd, shortcut, to_native(shortcut)))
        })
        .collect();
    // 显式改键（含禁用）优先；别名不抢占用户已绑定的组合。
    for (cmd, binding) in [
        (Cmd::NavigateBack, "Ctrl+Alt+Left"),
        (Cmd::NavigateForward, "Ctrl+Alt+Right"),
    ] {
        let shortcut = parse_binding(binding).expect("导航别名有效");
        if values["keybindings"].get(entry(cmd).id).is_none()
            && !keys.iter().any(|(_, key, _)| *key == shortcut)
        {
            keys.push((cmd, shortcut, to_native(shortcut)));
        }
    }
    keys
}

fn to_native(shortcut: Shortcut) -> Option<Chord> {
    let code = match shortcut.key {
        KeyCode::Char(c @ ('a'..='z' | '0'..='9')) => c.to_ascii_uppercase() as u32,
        KeyCode::Char(',') => 0xbc,
        KeyCode::Char('/') => 0xbf,
        KeyCode::Char('.') => 0xbe,
        KeyCode::Char('-') => 0xbd,
        KeyCode::Char('=') => 0xbb,
        KeyCode::Char(';') => 0xba,
        KeyCode::Named(Key::Space) => 0x20,
        KeyCode::Named(Key::Tab) => 0x09,
        KeyCode::Named(Key::Enter) => 0x0d,
        KeyCode::Named(Key::Left) => 0x25,
        KeyCode::Named(Key::Right) => 0x27,
        KeyCode::Named(Key::F5) => 0x74,
        KeyCode::Named(Key::F7) => 0x76,
        KeyCode::Named(Key::F12) => 0x7b,
        _ => return None,
    };
    Some(Chord {
        vk: code,
        ctrl: shortcut.mods.ctrl,
        shift: shortcut.mods.shift,
        alt: shortcut.mods.alt,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn native_and_cpui_use_the_same_defaults() {
        for command in ALL.iter().filter(|c| !c.default.is_empty()) {
            let shortcut = command
                .shortcut(&Value::Null)
                .unwrap_or_else(|| panic!("{}", command.default));
            assert!(to_native(shortcut).is_some(), "{}", command.default);
        }
    }
}
