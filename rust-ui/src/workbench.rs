//! 主窗口状态及后台交付。所有路径、版本和会话转换在这里发生。
use crate::{
    backup::{self, BackupWriter},
    commands::{self, Cmd},
    document::{self, DiskFile, Ending, Stamp, label, moved_path, path_text, real_path},
    editor::{self, Editor, EditorSnapshot, Notice},
    instance::{self, Instance, Lease},
    panels::{SearchPanel, TerminalPanel},
    preferences::{Palette, Preferences, SETTINGS_COMMENT},
    services::Services,
    ui::scrollbar::Scrollbar,
    workspace::{Session, SessionChanges, Tab, Tree},
};
use anyhow::{Context, Result, bail, ensure};
use cpui::{App, AppControl, Window};
use kestrel_core::{
    fuzzy::result::{Location, Page, Row},
    git,
    hub::Event,
    lsp::Command as Lsp,
    tasks::{RunSelection, config::within},
    textio,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    collections::{BTreeMap, HashMap, HashSet, VecDeque},
    fs,
    ops::Range,
    path::{Path, PathBuf},
    time::{Duration, Instant},
};
use windows_sys::Win32::Foundation::HWND;

mod branches;
mod navigation;
pub(crate) use branches::BranchLine;
use branches::BranchPicker;
use navigation::{History, Travel};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Side {
    Files,
    Git,
    Search,
}
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Drawer {
    Term,
    Problems,
}
#[derive(Clone, Copy, PartialEq, Eq, Default)]
pub(crate) enum Overlay {
    #[default]
    None,
    Commands,
    Branches,
    Settings,
    Theme,
    Recent,
    Tasks,
    Servers,
    Completion,
    Definitions,
}

/// 与核心分块一致；工作台只缓存可见区域附近的结果，不把翻页暴露为按钮。
pub(crate) const PALETTE_PAGE: u32 = 128;

#[derive(Clone, Copy)]
pub(crate) struct TreeBadge {
    pub letter: char,
    pub tone: &'static str,
    priority: u8,
}

pub(crate) struct OpenTab {
    pub id: u64,
    pub path: PathBuf,
    pub editor: Option<Editor>,
    disk_snapshot: Option<kestrel_core::disk_snapshot::DiskSnapshot>,
    caret: usize,
    first_line: usize,
    recovery_pending: bool,
    pub version: i32,
    pub encoding: String,
    pub bom: bool,
    disk: Option<Stamp>,
    pub external: bool,
    pub deleted: bool,
    pub wrap: bool,
    pub language: &'static str,
    pub plain: bool,
    pub force: bool,
    sync_at: Option<Instant>,
    backup_at: Option<Instant>,
}

impl OpenTab {
    pub(crate) fn new(id: u64, path: PathBuf, caret: usize, wrap: bool) -> Self {
        Self {
            id,
            path,
            editor: None,
            disk_snapshot: None,
            caret,
            first_line: 0,
            recovery_pending: false,
            version: 0,
            encoding: String::new(),
            bom: false,
            disk: None,
            external: false,
            deleted: false,
            wrap,
            language: "plaintext",
            plain: false,
            force: false,
            sync_at: None,
            backup_at: None,
        }
    }
    pub fn edited(&self) -> bool {
        self.recovery_pending || self.editor.as_ref().is_some_and(Editor::dirty)
    }
    pub fn caret(&self) -> usize {
        self.editor.as_ref().map_or(self.caret, Editor::caret)
    }
}

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct Backup {
    pub(crate) path: PathBuf,
    pub(crate) encoding: String,
    pub(crate) bom: bool,
    pub(crate) ending: Ending,
    pub(crate) disk: Option<Stamp>,
    pub(crate) caret: usize,
    #[serde(default)]
    pub(crate) first_line: usize,
    pub(crate) text: String,
}

pub(crate) enum Switch {
    Workspace(Lease),
    Close(u64),
    Exit,
    Reload(u64),
}
pub(crate) enum Prompt {
    Unsaved(Switch),
    PendingOpen(Switch),
    Large {
        path: PathBuf,
        bytes: u64,
        action: LargeFile,
    },
    Terminal(u64),
}

/// 同一个确认卡片可用于打开新标签或在原标签加载磁盘版本。
pub(crate) enum LargeFile {
    Open(Option<Jump>),
    Reload(u64),
}

enum Reload {
    Ask,
    Automatic,
    ConfirmedReadOnly,
    // 退出或切项目的保存确认负责本轮交互，不能被后台大文件确认覆盖。
    DiscardForSwitch,
}

#[derive(Clone)]
pub(crate) struct Jump {
    pub line: usize,
    pub column: usize,
    pub length: usize,
    pub utf8: bool,
    /// 文件成功加载、定位后才提交历史，取消大文件确认时不留空记录。
    pub travel: Option<Travel>,
}

/// 执行前用新列表核对用户刚选中的任务，不能用已失效的内存快照执行。
enum TaskIntent {
    Last,
    Build,
}

/// 保存格式化有与 Qt 相同的 2 秒期限。旧正文的回包不能写盘。
struct LspRequest {
    kind: String,
    doc: u64,
    point: usize,
    save_by: Option<Instant>,
}

pub(crate) struct Definition {
    pub title: String,
    pub path: PathBuf,
    pub jump: Jump,
}

pub(crate) const FIND_LIMIT: usize = 1000;

#[derive(Default)]
pub(crate) struct Find {
    pub shown: bool,
    pub replace: bool,
    pub query: String,
    pub replacement: String,
    pub case: bool,
    pub word: bool,
    pub regex: bool,
    pub hits: Vec<Range<usize>>,
    count_at: Option<Instant>,
    viewport: Option<(u64, i32, (usize, usize))>,
    pub error: String,
    pub selected: usize,
    pub focus: bool,
}

impl Find {
    pub fn counting(&self) -> bool {
        self.count_at.is_some()
    }
    fn in_range(
        &self,
        editor: &Editor,
        bounds: (usize, usize),
        limit: usize,
    ) -> Result<Vec<Range<usize>>> {
        editor.matches(&self.query, self.regex, self.case, self.word, bounds, limit)
    }
}

pub(crate) struct Workbench {
    pub prefs: Preferences,
    pub session: Session,
    pub recent_dirs: HashSet<PathBuf>,
    /// 只提交本窗口改过的共享状态，其他项目以磁盘上的最新状态为准。
    pub session_changes: SessionChanges,
    instance: Instance,
    pub root: Option<PathBuf>,
    pub tabs: Vec<OpenTab>,
    pub active: Option<u64>,
    pub side: Side,
    pub sidebar_shown: bool,
    pub sidebar_width: f32,
    pub drawer: Option<Drawer>,
    pub drawer_height: f32,
    pub overlay: Overlay,
    pub overlay_focus: bool,
    pub prompt: Option<Prompt>,
    pub status: String,
    pub search: SearchPanel,
    pub terminals: TerminalPanel,
    pub tree: Tree,
    pub tree_scroll: Scrollbar,
    pub tree_scroll_visible: bool,
    pub git_status: Value,
    pub git_badges: HashMap<String, TreeBadge>,
    pub reveal_tree: bool,
    pub git_message: String,
    pub git_selection: Option<(String, bool)>,
    pub git_op: Option<u64>,
    /// 只在选择器可见时持有引用和搜索结果。
    pub branches: BranchPicker,
    /// 合并写入期间的元数据回声，直至写后的最终状态返回。
    git_after_write: bool,
    /// 用户关闭选择器后仍需完成的分支操作。
    pub branch_operation: Option<&'static str>,
    pub tasks: Vec<Value>,
    pub task_errors: Vec<Value>,
    pub tasks_loading: bool,
    pub tasks_build_only: bool,
    pub servers: Vec<Value>,
    pub lsp_status: HashMap<String, Value>,
    pub lsp_toast: Option<Value>,
    lsp_prompted: HashSet<String>,
    lsp_pending: VecDeque<Value>,
    lsp_install: HashMap<String, Value>,
    pub diagnostics: BTreeMap<String, Vec<Value>>,
    pub completions: Vec<Value>,
    pub completion_target: Option<(u64, i32, usize)>,
    pub definitions: Vec<Definition>,
    pub target_prompt: &'static str,
    history: History,
    pub find: Find,
    pub palette_query: String,
    /// 主题卡片对齐标题栏按钮的实际右缘。
    pub theme_anchor: cpui::Rect,
    pub picker_index: usize,
    /// 快照替换后一律丢弃旧页；None 表示该页请求已发出。
    fuzzy_pages: BTreeMap<u32, Option<Vec<Row>>>,
    fuzzy_current: Option<(u64, u32)>,
    palette_location: Option<(u64, String, bool)>,
    pub palette_reveal: bool,
    pub palette_activate: bool,
    pub focus_editor: bool,
    pub editor_scroll: [Scrollbar; 2],
    pub editor_background: Option<EditorSnapshot>,
    pub editor_background_version: u64,
    pub pending_close: bool,
    pub save_dialog: Option<u64>,
    /// 原生对话框关闭的帧才可分发外部文件。
    pub file_dialog: Option<&'static str>,
    pub lsp_path_language: Option<String>,
    pub settings_font: Option<String>,
    pub settings_shell: Option<String>,
    pub services: Option<Services>,
    /// 默认沿用 Kestrel 已下载的语言服务；指定资料目录时仍与用户环境隔离。
    servers_directory: PathBuf,
    settings_due: bool,
    theme_dirty: bool,
    startup_file: Option<PathBuf>,
    /// 启动文件与 CPUI 创建窗口并行，恢复副本仍优先于磁盘内容。
    startup_read: Option<document::StartupRead>,
    /// 首次开窗让 Git 子进程避开布局和窗口调整；切换工作区覆盖尚未启动的旧探测。
    git_open_at: Option<Instant>,
    next: u64,
    epoch: u64,
    search_gen: u64,
    pub(crate) picker_gen: u64,
    catalog_open: bool,
    watch_gen: u64,
    watch_config: String,
    git_gen: u64,
    diff_gen: u64,
    /// 跨文件连续阅读时只为最终停留的标签计算 Git 行标记。
    navigation_diff_at: Option<Instant>,
    tasks_gen: u64,
    task_file: String,
    task_intent: Option<TaskIntent>,
    requests: HashMap<u64, LspRequest>,
    cmake: BTreeMap<String, Value>,
    save_state_at: Option<Instant>,
    backup_writer: Option<BackupWriter>,
    pub pending_jump: Option<(u64, Jump)>,
    pub native_commands: Vec<Cmd>,
    pub bindings: Vec<(Cmd, cpui::Shortcut, Option<editor::Chord>)>,
    pub diagnostic_rows: Vec<(String, Value)>,
    pub diagnostic_counts: (usize, usize),
    pub git_groups: [Vec<Value>; 2],
}

impl Workbench {
    pub fn new(
        dir: PathBuf,
        servers_directory: PathBuf,
        instance: Instance,
        startup_file: Option<PathBuf>,
    ) -> Result<Self> {
        startup_mark!("workbench new");
        let (mut prefs, session, mut state_error) = {
            let _lock = instance::lock_profile(&dir)?;
            let (session, state_error) = match Session::open(&dir) {
                Ok(state) => (state, String::new()),
                Err(e) => (Session::default(), format!("读取会话失败：{e}")),
            };
            (Preferences::open(dir)?, session, state_error)
        };
        if let Some(error) = prefs.error_message() {
            if !state_error.is_empty() {
                state_error.push('；');
            }
            state_error.push_str(&error);
        }
        if let Some(index) = prefs.palettes.iter().position(|p| p.id == session.theme) {
            prefs.use_theme(index);
        }
        let sidebar_width = if session.sidebar >= 160.0 {
            session.sidebar
        } else {
            252.0
        };
        let drawer_height = if session.drawer >= 110.0 {
            session.drawer
        } else {
            194.0
        };
        let bindings = commands::bindings(&prefs.values);
        let mut app = Self {
            prefs,
            bindings,
            diagnostic_rows: Vec::new(),
            diagnostic_counts: (0, 0),
            git_groups: Default::default(),
            session,
            recent_dirs: HashSet::new(),
            session_changes: SessionChanges::default(),
            instance,
            root: None,
            tabs: Vec::new(),
            active: None,
            side: Side::Files,
            sidebar_shown: true,
            sidebar_width,
            drawer: None,
            drawer_height,
            overlay: Overlay::None,
            overlay_focus: false,
            prompt: None,
            status: state_error,
            search: SearchPanel::default(),
            terminals: TerminalPanel::default(),
            tree: Tree::default(),
            tree_scroll: Scrollbar::default(),
            tree_scroll_visible: false,
            git_status: Value::Null,
            git_badges: HashMap::new(),
            reveal_tree: false,
            git_message: String::new(),
            git_selection: None,
            git_op: None,
            branches: BranchPicker::default(),
            git_after_write: false,
            branch_operation: None,
            tasks: Vec::new(),
            task_errors: Vec::new(),
            tasks_loading: false,
            tasks_build_only: false,
            servers: Vec::new(),
            lsp_status: HashMap::new(),
            lsp_toast: None,
            lsp_prompted: HashSet::new(),
            lsp_pending: VecDeque::new(),
            lsp_install: HashMap::new(),
            diagnostics: BTreeMap::new(),
            completions: Vec::new(),
            completion_target: None,
            definitions: Vec::new(),
            target_prompt: "选择定义",
            history: History::default(),
            find: Find::default(),
            palette_query: String::new(),
            theme_anchor: cpui::Rect::new(0.0, 0.0, 0.0, 0.0),
            picker_index: 0,
            fuzzy_pages: BTreeMap::new(),
            fuzzy_current: None,
            palette_location: None,
            palette_reveal: false,
            palette_activate: false,
            focus_editor: false,
            editor_scroll: Default::default(),
            editor_background: None,
            editor_background_version: 0,
            pending_close: false,
            save_dialog: None,
            file_dialog: None,
            lsp_path_language: None,
            settings_font: None,
            settings_shell: None,
            services: None,
            servers_directory,
            settings_due: false,
            theme_dirty: false,
            startup_file,
            startup_read: None,
            git_open_at: None,
            next: 0,
            epoch: 0,
            search_gen: 0,
            picker_gen: 0,
            catalog_open: false,
            watch_gen: 0,
            watch_config: String::new(),
            git_gen: 0,
            diff_gen: 0,
            navigation_diff_at: None,
            tasks_gen: 0,
            task_file: String::new(),
            task_intent: None,
            requests: HashMap::new(),
            cmake: BTreeMap::new(),
            save_state_at: None,
            backup_writer: None,
            pending_jump: None,
            native_commands: Vec::new(),
        };
        if let Some(path) = &app.startup_file {
            app.startup_read = document::StartupRead::start(path, app.large_file_limit());
        }
        Ok(app)
    }

    pub fn service(&self) -> &Services {
        self.services.as_ref().expect("事件循环先初始化后台")
    }
    pub fn palette(&self) -> &Palette {
        &self.prefs.palettes[self.prefs.theme]
    }
    pub fn epoch(&self) -> u64 {
        self.epoch
    }
    pub fn lsp(&self, command: Lsp) {
        self.service().lsp.send(command);
    }
    pub fn stop_task(&self, run: u64) {
        self.service().tasks.stop(self.epoch, run);
    }
    pub fn id(&mut self) -> u64 {
        self.next += 1;
        self.next
    }
    pub fn active(&self) -> Option<&OpenTab> {
        self.tabs.iter().find(|doc| Some(doc.id) == self.active)
    }
    pub fn active_mut(&mut self) -> Option<&mut OpenTab> {
        self.tabs.iter_mut().find(|doc| Some(doc.id) == self.active)
    }
    fn index(&self, id: u64) -> Option<usize> {
        self.tabs.iter().position(|doc| doc.id == id)
    }
    pub fn root_text(&self) -> String {
        self.root.as_deref().map(path_text).unwrap_or_default()
    }
    pub fn message(&mut self, msg: impl std::fmt::Display) {
        self.status = msg.to_string();
    }
    pub fn result<T>(&mut self, result: Result<T>) -> Option<T> {
        match result {
            Ok(v) => Some(v),
            Err(e) => {
                self.message(format!("{e:#}"));
                None
            }
        }
    }

    pub(crate) fn initialize(&mut self, waker: cpui::Waker) {
        if self.services.is_some() {
            return;
        }
        startup_mark!("services start");
        self.services = Some(Services::new(waker, self.servers_directory.clone()));
        startup_mark!("services ready");
        self.service()
            .terminals
            .set_palette(self.palette().terminal());
        let root = self.instance.root().map(Path::to_owned);
        let result = self.switch_workspace(root, None);
        startup_mark!("workspace ready");
        if self.result(result).is_some()
            && let Some(file) = self.startup_file.take()
        {
            self.open_file(file, None);
        }
        startup_mark!("initialize done");
    }

    pub(crate) fn register_window(&mut self, window: HWND, waker: cpui::Waker) {
        let result = self.instance.attach(window, waker);
        self.result(result);
    }

    /// 只在没有保存确认和系统文件框时处理已确认接收的请求。
    pub(crate) fn open_queued(&mut self, ui: &mut cpui::Ui<'_>) {
        if self.prompt.is_some() || self.file_dialog.is_some() || self.pending_close {
            return;
        }
        // 每帧只打开一个文件，让载入失败和大文件确认按顺序处理，不留下空标签。
        if let Some(Some(file)) = self.instance.pop() {
            self.close_overlay();
            self.open_file(file, None);
        }
        if self.prompt.is_none() && self.instance.has_pending() {
            ui.request_repaint();
        }
    }

    pub(crate) fn forget_recent(&mut self, path: PathBuf) {
        self.session.recent.retain(|p| p != &path);
        self.recent_dirs.remove(&path);
        self.session_changes.recent.push((path, false));
        self.checkpoint();
    }

    fn project_key(&self) -> String {
        workspace_key(self.root.as_deref())
    }

    pub fn checkpoint(&mut self) {
        self.save_state_at = Some(Instant::now() + Duration::from_millis(280));
    }

    fn persist(&mut self) -> Result<()> {
        let key = self.project_key();
        let project = self.session.projects.entry(key.clone()).or_default();
        project.tabs = self
            .tabs
            .iter()
            .map(|tab| Tab {
                path: tab.path.clone(),
                caret: tab.caret(),
                first_line: tab
                    .editor
                    .as_ref()
                    .map_or(tab.first_line, Editor::first_line),
            })
            .collect();
        project.active = self
            .tabs
            .iter()
            .find(|t| Some(t.id) == self.active)
            .map(|t| t.path.clone());
        project.expanded = self.tree.expanded.iter().cloned().collect();
        self.session.sidebar = self.sidebar_width;
        self.session.drawer = self.drawer_height;
        self.session.theme = self.palette().id.clone();
        self.save_state_at = None;
        self.session
            .commit(&self.prefs.directory, key, &mut self.session_changes)
    }

    fn switch_workspace(&mut self, path: Option<PathBuf>, lease: Option<Lease>) -> Result<()> {
        let mut tree = Tree::default();
        if let Some(path) = &path {
            ensure!(path.is_dir(), "工作区不存在：{}", path.display());
        }
        if self.epoch != 0 {
            self.persist()?;
        }
        let key = workspace_key(path.as_deref());
        let project = self.session.projects.get(&key).cloned().unwrap_or_default();
        // 旧副本无法确认归属时，仍可打开项目；原文件和恢复副本均保留。
        let migrated = self.migrate_backups(&key, &project.tabs);
        self.result(migrated);
        tree.expanded.extend(project.expanded);
        if let Some(path) = &path {
            tree.rebuild(path, &self.prefs.values["files.exclude"])?;
        }
        if let Some(lease) = lease {
            self.instance.commit(lease)?;
        }
        if self.epoch != 0 {
            self.service().lsp.send(Lsp::CloseSession(self.epoch));
            self.service().tasks.close(self.epoch);
            if self.catalog_open {
                self.service().index.close(self.epoch);
            }
            for tab in &self.tabs {
                self.service().lsp.send(Lsp::TextForget(tab.id));
            }
            for panel in &self.terminals.tabs {
                if panel.run.is_some() {
                    self.service().tasks.close_terminal(panel.id);
                } else {
                    self.service().terminals.close(panel.id);
                }
            }
        }
        let startup = self.epoch == 0;
        self.root = path;
        self.epoch = self.id();
        self.search_gen = self.id();
        self.git_gen = self.epoch;
        self.git_status = Value::Null;
        self.git_badges.clear();
        self.git_op = None;
        self.branches = BranchPicker::default();
        self.git_after_write = false;
        self.branch_operation = None;
        self.git_selection = None;
        self.git_message.clear();
        self.tasks.clear();
        self.task_errors.clear();
        self.tasks_loading = false;
        self.tasks_build_only = false;
        self.task_intent = None;
        self.requests.clear();
        self.definitions.clear();
        self.history = History::default();
        self.navigation_diff_at = None;
        self.lsp_status.clear();
        self.lsp_toast = None;
        self.lsp_pending.clear();
        self.lsp_prompted.clear();
        self.lsp_install.clear();
        self.diagnostics.clear();
        self.update_diagnostics();
        self.git_groups = Default::default();
        self.catalog_open = false;
        self.search.clear();
        self.terminals = TerminalPanel::default();
        self.drawer = None;
        self.tree = tree;
        self.find = Find::default();
        self.tabs.clear();
        self.active = None;
        self.overlay = Overlay::None;
        self.editor_background = None;
        self.settings_due = true;
        self.cmake.clear();
        let root = self.root_text();
        let tasks_file = self
            .root
            .as_ref()
            .map_or(String::new(), |p| path_text(&p.join(".kestrel/tasks.json")));
        self.configure();
        self.service().tasks.open(self.epoch, &root, &tasks_file);
        self.configure_tasks();
        self.git_open_at =
            (startup && self.root.is_some()).then(|| Instant::now() + Duration::from_millis(160));
        if self.git_open_at.is_none() {
            self.service().git.open(self.epoch, &root);
        }
        for tab in project.tabs {
            let recovery_pending = self.backup_path(&tab.path).is_file();
            if tab.path.exists() || recovery_pending {
                let id = self.id();
                let mut item = OpenTab::new(
                    id,
                    tab.path,
                    tab.caret,
                    self.prefs.values["editor.wordWrap"] == true,
                );
                item.first_line = tab.first_line;
                item.recovery_pending = recovery_pending;
                if project.active.as_ref() == Some(&item.path) {
                    self.active = Some(id);
                }
                self.tabs.push(item);
            }
        }
        self.active = self.active.or_else(|| self.tabs.first().map(|tab| tab.id));
        if let Some(path) = self.root.clone() {
            self.session.visit(&path);
            self.session_changes.recent.push((path, true));
        } else {
            self.probe_recent_dirs();
        }
        self.watches();
        self.checkpoint();
        Ok(())
    }

    fn configure(&self) {
        let mut settings = self.prefs.values["lsp"].clone();
        let (instance, workspace) = self.instance.lsp_keys();
        settings["instanceKey"] = instance.into();
        settings["workspaceKey"] = workspace.into();
        self.service()
            .lsp
            .send(Lsp::Configure(self.epoch, self.root_text(), settings, true));
    }

    fn configure_tasks(&self) {
        let python = &self.prefs.values["lsp"]["python"];
        self.service().tasks.configure(self.epoch,&json!({"roots":python["roots"],"pythonPath":strv(&python["settings"]["python"]["pythonPath"])}).to_string());
    }

    pub fn rebuild_tree(&mut self) -> Result<()> {
        if let Some(path) = &self.root {
            self.tree
                .rebuild(path, &self.prefs.values["files.exclude"])?;
        }
        Ok(())
    }

    pub fn toggle_path(&mut self, path: PathBuf) {
        if !self.tree.expanded.remove(&path) {
            self.tree.expanded.insert(path);
        }
        let result = self.rebuild_tree();
        self.result(result);
        self.checkpoint();
    }

    pub fn open_file(&mut self, path: PathBuf, jump: Option<Jump>) {
        let result = self.open_file_inner(path, jump);
        self.result(result);
    }

    fn large_file_limit(&self) -> u64 {
        self.prefs.values["files.largeFileMB"]
            .as_u64()
            .expect("大文件阈值已校验")
            .min(50)
            * 1024
            * 1024
    }

    fn open_file_inner(&mut self, path: PathBuf, jump: Option<Jump>) -> Result<()> {
        // 导航命中已加载标签时保留未保存的正文，不访问磁盘。
        if jump.as_ref().is_some_and(|j| j.travel.is_some())
            && let Some(tab) = self
                .tabs
                .iter()
                .find(|t| t.path == path && t.editor.is_some())
        {
            self.activate(tab.id, jump);
            return Ok(());
        }
        let path = real_path(&path).with_context(|| format!("打开 {} 失败", path.display()))?;
        ensure!(path.is_file(), "不是普通文件：{}", path.display());
        if let Some(id) = self.tabs.iter().find(|doc| doc.path == path).map(|t| t.id) {
            self.activate(id, jump);
        } else {
            let size = fs::metadata(&path)?.len();
            if size > self.large_file_limit() {
                self.prompt = Some(Prompt::Large {
                    path,
                    bytes: size,
                    action: LargeFile::Open(jump),
                });
            } else {
                self.add_file(path, jump, false);
            }
        }
        Ok(())
    }

    pub fn add_file(&mut self, path: PathBuf, jump: Option<Jump>, force: bool) {
        let id = self.id();
        let mut tab = OpenTab::new(id, path, 0, self.prefs.values["editor.wordWrap"] == true);
        tab.force = force;
        self.tabs.push(tab);
        self.activate(id, jump);
        self.watches();
    }

    pub fn activate(&mut self, id: u64, jump: Option<Jump>) {
        let mut viewport = None;
        if self.active != Some(id) {
            self.cancel_navigation();
            self.editor_background = None;
            if let Some(editor) = self.active_mut().and_then(|doc| doc.editor.as_mut()) {
                if jump.as_ref().is_some_and(|j| j.travel.is_some()) {
                    viewport = editor
                        .navigation_bounds()
                        .map(|bounds| (bounds, editor.focused()));
                }
                editor.hide();
            }
            self.active = Some(id);
            if let (Some(root), Some(t)) = (self.root.clone(), self.active())
                && t.path.starts_with(&root)
            {
                let path = t.path.clone();
                if self.tree.reveal(&root, &path) {
                    let result = self.rebuild_tree();
                    self.result(result);
                }
                self.reveal_tree = true;
            }
            self.refresh_find();
            if jump.as_ref().is_some_and(|j| j.travel.is_some()) {
                self.navigation_diff_at = Some(Instant::now() + Duration::from_millis(150));
                self.service().waker.wake();
            } else {
                self.refresh_diff();
            }
            self.checkpoint();
        }
        self.pending_jump = jump.map(|j| (id, j));
        // 已打开的目标直接定位并提交历史，下一条命令即使同帧到达也能读到新的栈顶。
        if self.pending_jump.is_some()
            && let Some(index) = self.index(id)
            && self.tabs[index].editor.is_some()
        {
            self.apply_jump(index);
            if let Some((bounds, focused)) = viewport {
                self.tabs[index]
                    .editor
                    .as_mut()
                    .unwrap()
                    .resume_navigation(bounds, focused);
            }
        }
        self.focus_editor = true;
    }

    /// 重排保留文档 ID、活动标签、选区和未保存状态，按新顺序写入会话。
    pub(crate) fn move_tab(&mut self, source: u64, target: u64, after: bool) {
        let from = self.index(source).expect("拖动的标签仍在当前窗口");
        let target = self.index(target).expect("落点标签仍在当前窗口");
        let to = target + usize::from(after) - usize::from(from < target);
        if from != to {
            let tab = self.tabs.remove(from);
            self.tabs.insert(to, tab);
            self.checkpoint();
        }
    }

    pub fn editor_for_frame(&mut self, parent: HWND, waker: cpui::Waker) {
        let startup_read = self.startup_read.take();
        let Some(id) = self.active else {
            return;
        };
        let index = self.index(id).expect("活动标签存在");
        if self.tabs[index].editor.is_none() {
            let result = self.load_editor(index, parent, waker, startup_read);
            if self.result(result).is_none() {
                self.remove_tab(id);
                return;
            }
        }
        self.apply_jump(index);
    }

    fn apply_jump(&mut self, index: usize) {
        if let Some((target, jump)) = self.pending_jump.take()
            && target == self.tabs[index].id
        {
            let editor = self.tabs[index].editor.as_mut().unwrap();
            editor.select_hit(jump.line, jump.column, jump.length, jump.utf8);
            if let Some(travel) = jump.travel {
                self.history.finish(travel, editor);
            }
        }
    }

    fn load_editor(
        &mut self,
        index: usize,
        parent: HWND,
        waker: cpui::Waker,
        startup_read: Option<document::StartupRead>,
    ) -> Result<()> {
        startup_mark!("editor load start");
        let path = self.tabs[index].path.clone();
        let force = self.tabs[index].force;
        let snapshot = self.read_backup(&path)?;
        let (
            text,
            encoding,
            bom,
            stamp,
            plain,
            readonly,
            caret,
            first_line,
            ending,
            recovered,
            disk_snapshot,
        ) = match snapshot {
            Some(backup) => {
                let stamp = backup.disk;
                (
                    backup.text,
                    backup.encoding,
                    backup.bom,
                    stamp,
                    false,
                    false,
                    backup.caret,
                    backup.first_line,
                    Some(backup.ending),
                    true,
                    None,
                )
            }
            None => {
                let stamp = Stamp::read(&path)?;
                let disk = startup_read
                    .filter(|_| !force)
                    .and_then(|read| read.take_for(&path, stamp))
                    .unwrap_or_else(|| DiskFile::read(&path, stamp, force))?;
                let ending = disk
                    .snapshot
                    .as_ref()
                    .map(|(snapshot, _)| match snapshot.eol {
                        0 => Ending::CrLf,
                        1 => Ending::Cr,
                        _ => Ending::Lf,
                    });
                (
                    disk.text,
                    disk.encoding,
                    disk.bom,
                    Some(disk.stamp),
                    force || disk.large,
                    disk.readonly,
                    self.tabs[index].caret,
                    self.tabs[index].first_line,
                    ending,
                    false,
                    disk.snapshot,
                )
            }
        };
        startup_mark!("editor disk read");
        let lang = if plain {
            "plaintext"
        } else {
            editor::language(&path)
        };
        let mut control = Editor::new(
            parent,
            waker,
            self.bindings
                .iter()
                .filter_map(|&(cmd, _, chord)| chord.map(|key| (key, cmd)))
                .collect(),
        )?;
        startup_mark!("editor control created");
        let disk_snapshot = if let Some((snapshot, lines)) = disk_snapshot {
            control.install_disk(&snapshot, lines, readonly, ending.unwrap_or(Ending::Lf))?;
            Some(snapshot)
        } else {
            control.install(&text, readonly, plain);
            None
        };
        startup_mark!("editor text installed");
        if recovered {
            if let Some(eol) = ending {
                control.set_eol(eol);
            }
            control.mark_recovered();
        }
        control.set_language(lang);
        control.style(
            self.palette(),
            &self.prefs,
            lang,
            self.tabs[index].wrap,
            true,
        );
        let caret = if caret == 0 {
            0
        } else if let Some(snapshot) = disk_snapshot.as_ref() {
            let mut position = caret.min(snapshot.utf8_len()? as usize);
            while !snapshot.is_utf8_boundary(position as u64)? {
                position -= 1;
            }
            position
        } else {
            let mut position = caret.min(text.len());
            while !text.is_char_boundary(position) {
                position -= 1;
            }
            position
        };
        control.select(caret..caret);
        control.restore_first_line(first_line);
        let version = 1;
        let external = Stamp::read(&path).ok() != stamp;
        let tab = &mut self.tabs[index];
        tab.encoding = encoding;
        tab.bom = bom;
        tab.disk = stamp;
        tab.external = external;
        tab.deleted = !path.is_file();
        tab.plain = plain;
        tab.disk_snapshot = disk_snapshot;
        tab.language = lang;
        tab.version = version;
        tab.recovery_pending = false;
        tab.editor = Some(control);
        self.seed_text(index, text);
        if recovered {
            self.message("已恢复上次未保存的内容");
        }
        if readonly && !force {
            self.message("解码有损，已只读打开");
        }
        self.refresh_find();
        self.refresh_diff();
        self.focus_editor = true;
        Ok(())
    }

    fn seed_text(&self, index: usize, text: String) {
        let tab = &self.tabs[index];
        // 大文件仅在前端视口保留正文，超过 10 MiB 不进 Git/LSP 镜像。
        if tab.plain {
            return;
        }
        let lsp = &self.service().lsp;
        lsp.send(Lsp::TextSeed(tab.id, tab.version, text.into_bytes()));
        lsp.send(Lsp::Open {
            session: self.epoch,
            doc: tab.id,
            version: tab.version,
            path: path_text(&tab.path),
            language: tab.language.to_owned(),
        });
    }

    pub fn close_overlay(&mut self) {
        if self.overlay == Overlay::Definitions {
            self.definitions.clear();
        }
        if self.overlay == Overlay::Branches {
            self.branches = BranchPicker::default();
        }
        self.overlay = Overlay::None;
        self.palette_activate = false;
        self.focus_editor = true;
    }

    fn probe_recent_dirs(&mut self) {
        self.recent_dirs = self
            .session
            .recent
            .iter()
            .filter(|path| path.is_dir())
            .cloned()
            .collect();
    }

    pub fn show_overlay(&mut self, kind: Overlay) {
        if self.overlay == Overlay::Branches {
            self.branches = BranchPicker::default();
        }
        self.overlay = kind;
        self.overlay_focus = true;
        self.palette_query.clear();
        self.picker_index = 0;
        if kind == Overlay::Commands {
            self.query_palette();
        }
        if kind == Overlay::Recent {
            self.probe_recent_dirs();
        }
        if kind == Overlay::Servers {
            self.service().lsp.send(Lsp::Servers(self.epoch));
        }
    }

    /// 先占用目标；已开项目只激活，不弹出当前文档的保存确认。
    pub(crate) fn open_project(&mut self, path: PathBuf) {
        let result = (|| {
            let root = instance::project(&path)?;
            if self
                .root
                .as_ref()
                .is_some_and(|current| within(&root, current) && within(current, &root))
            {
                return Ok(());
            }
            if let Some(lease) = self.instance.reserve(root.clone())? {
                self.switch(Switch::Workspace(lease));
            } else {
                self.message(format!("{} 已在其他窗口打开", label(&root)));
            }
            Ok(())
        })();
        self.result(result);
    }

    pub fn switch(&mut self, intent: Switch) {
        let edited = match intent {
            Switch::Close(id) | Switch::Reload(id) => {
                self.tabs.iter().any(|t| t.id == id && t.edited())
            }
            Switch::Workspace(_) | Switch::Exit => self.tabs.iter().any(OpenTab::edited),
        };
        if edited {
            self.prompt = Some(Prompt::Unsaved(intent));
        } else {
            self.finish_switch(intent);
        }
    }

    pub fn apply_switch(&mut self, intent: &Switch, save: bool) -> Result<()> {
        let ids: Vec<_> = self
            .tabs
            .iter()
            .filter(|tab| {
                tab.edited()
                    && match intent {
                        Switch::Close(id) | Switch::Reload(id) => tab.id == *id,
                        _ => true,
                    }
            })
            .map(|tab| tab.id)
            .collect();
        for id in ids {
            let index = self.index(id).expect("保存确认涉及仍打开的标签");
            if save {
                if self.tabs[index].recovery_pending {
                    self.save_unopened_recovery(index)?;
                } else {
                    self.save(id, None)?;
                }
            } else {
                match intent {
                    // 重载必须先读到有效内容，再清理恢复副本。
                    Switch::Reload(_) => {}
                    Switch::Workspace(_) | Switch::Exit if self.tabs[index].deleted => {
                        self.remove_backup(&self.tabs[index].path)?;
                        self.remove_tab(id);
                    }
                    // 用户还可能因为外部打开请求取消退出；丢弃后应留下一份干净的磁盘版本。
                    Switch::Workspace(_) | Switch::Exit if self.tabs[index].editor.is_some() => {
                        if let Err(error) = self.reload(id, Reload::DiscardForSwitch) {
                            if !matches!(intent, Switch::Exit) {
                                return Err(error);
                            }
                            self.remove_backup(&self.tabs[index].path)?;
                            self.remove_tab(id);
                        }
                    }
                    _ => {
                        self.remove_backup(&self.tabs[index].path)?;
                        self.tabs[index].recovery_pending = false;
                    }
                }
            }
        }
        Ok(())
    }

    /// 退出或换项目时，未实例化的恢复标签也必须完成实际保存。
    fn save_unopened_recovery(&mut self, index: usize) -> Result<()> {
        let path = &self.tabs[index].path;
        let backup = self.read_backup(path)?.context("恢复副本已丢失")?;
        let mut settings = (path == &self.prefs.settings_path()).then(|| self.prefs.clone());
        let _lock = settings
            .as_ref()
            .map(|_| instance::lock_profile(&self.prefs.directory))
            .transpose()?;
        ensure!(
            Stamp::read(path).ok() == backup.disk,
            "磁盘版本已改变：请先切换到 {} 处理恢复副本",
            label(path)
        );
        if let Some(candidate) = &mut settings {
            candidate.apply_text(&backup.text).context("设置未保存")?;
        }
        let warning = textio::write(
            &path_text(path),
            backup.text.as_bytes(),
            &backup.encoding,
            backup.bom,
        )?;
        self.remove_backup(path)?;
        self.tabs[index].recovery_pending = false;
        if let Some(candidate) = settings {
            self.prefs = candidate;
            self.settings_changed();
        }
        if !warning.is_empty() {
            self.message(warning);
        }
        Ok(())
    }

    pub(crate) fn finish_switch(&mut self, intent: Switch) {
        if matches!(intent, Switch::Workspace(_) | Switch::Exit) && self.instance.has_pending() {
            self.prompt = Some(Prompt::PendingOpen(intent));
        } else {
            self.complete_switch(intent);
        }
    }

    pub(crate) fn pending_opens(&self) -> Vec<Option<PathBuf>> {
        self.instance.pending_paths()
    }

    pub(crate) fn modified_paths(&self) -> Vec<&Path> {
        self.tabs
            .iter()
            .filter(|tab| tab.edited())
            .map(|tab| tab.path.as_path())
            .collect()
    }

    pub(crate) fn complete_switch(&mut self, intent: Switch) {
        let changing_project = matches!(intent, Switch::Workspace(_) | Switch::Exit);
        if changing_project {
            // 选择和停止 ACK 发生在同一 UI 线程；不能接受一条未列出的请求。
            self.instance.set_accepting(false);
        }
        let result = match intent {
            Switch::Workspace(lease) => {
                self.switch_workspace(lease.root().map(Path::to_owned), Some(lease))
            }
            Switch::Close(id) => {
                self.remove_tab(id);
                Ok(())
            }
            Switch::Reload(id) => self.reload(id, Reload::Ask),
            Switch::Exit => {
                // 文档和外部请求均已确认，会话记录损坏不应阻止退出。
                let persisted = self.persist();
                self.result(persisted);
                self.pending_close = true;
                self.instance.hide_for_exit();
                Ok(())
            }
        };
        if self.result(result).is_some() && changing_project {
            self.instance.discard_pending();
        }
        if changing_project && !self.pending_close {
            self.instance.set_accepting(true);
        }
    }

    fn remove_tab(&mut self, id: u64) {
        self.history.cache.clear();
        let Some(index) = self.index(id) else {
            return;
        };
        let path = self.tabs[index].path.clone();
        let removed = self.remove_backup(&path);
        self.result(removed);
        let tab = self.tabs.remove(index);
        if tab.editor.is_some() {
            self.service().lsp.send(Lsp::Close(self.epoch, id));
            self.service().lsp.send(Lsp::TextForget(id));
        }
        if self.active == Some(id) {
            self.active = None;
            if let Some(tab) = self.tabs.get(index.min(self.tabs.len().saturating_sub(1))) {
                self.activate(tab.id, None);
            } else {
                self.find = Find::default();
            }
        }
        self.watches();
        self.checkpoint();
    }

    pub fn save(&mut self, id: u64, target: Option<PathBuf>) -> Result<()> {
        let index = self.index(id).context("标签已关闭")?;
        let tab = &self.tabs[index];
        let view = tab.editor.as_ref().context("文档尚未载入")?;
        let path = target.as_ref().unwrap_or(&tab.path);
        let settings_path = self.prefs.settings_path();
        let is_settings = within(path, &settings_path) && within(&settings_path, path);
        let _lock = is_settings
            .then(|| instance::lock_profile(&self.prefs.directory))
            .transpose()?;
        if let Some(other) = self.tabs.iter().find(|d| d.id != id && d.path == *path) {
            bail!("{} 已在另一个标签中打开", other.path.display());
        }
        if *path == tab.path {
            ensure!(!view.readonly(), "当前文件为只读，请使用另存为");
            ensure!(
                Stamp::read(path).ok() == tab.disk && !tab.external,
                "磁盘版本已改变：请选择重新加载或保留自己的内容"
            );
        }
        let settings_text = is_settings.then(|| view.text());
        if let Some(text) = settings_text.as_ref() {
            let mut candidate = self.prefs.clone();
            candidate.apply_text(text).context("设置未保存")?;
        }
        let warning = textio::write_chunks(
            &path_text(path),
            view.text_chunks(256 * 1024),
            &tab.encoding,
            tab.bom,
        )?;
        let changed = *path != tab.path;
        let old = tab.path.clone();
        let saved = if changed {
            real_path(path)?
        } else {
            old.clone()
        };
        let disk = Stamp::read(&saved)?;
        self.remove_backup(&old)?;
        let (was_plain, plain, lang) = {
            let tab = &mut self.tabs[index];
            tab.disk = Some(disk);
            tab.external = false;
            tab.deleted = false;
            tab.backup_at = None;
            tab.editor.as_ref().unwrap().save_point();
            // 大文件经编辑缩小后，保存边界恢复语言；按需样式分配保留现有撤销历史。
            let plain = (!changed && tab.force) || disk.len > document::PLAIN_TEXT_BYTES;
            let was_plain = tab.plain;
            tab.plain = plain;
            if was_plain != plain {
                tab.language = if plain {
                    "plaintext"
                } else {
                    editor::language(&saved)
                };
            }
            if changed {
                tab.path = saved.clone();
                tab.force = false;
                tab.language = if tab.plain {
                    "plaintext"
                } else {
                    editor::language(&tab.path)
                };
            }
            (was_plain, plain, tab.language)
        };
        if was_plain != plain || changed {
            self.history.cache.clear();
            self.tabs[index].editor.as_ref().unwrap().set_language(lang);
        }
        if changed {
            self.tabs[index]
                .editor
                .as_ref()
                .unwrap()
                .set_readonly(false);
            self.service().lsp.send(Lsp::Close(self.epoch, id));
            if !plain {
                let text = self.tabs[index].editor.as_ref().unwrap().text();
                self.seed_text(index, text);
            }
            self.settings_due = true;
            self.watches();
        }
        if !changed && was_plain != plain {
            if plain {
                self.service().lsp.send(Lsp::Close(self.epoch, id));
                self.service().lsp.send(Lsp::TextForget(id));
            } else {
                let text = self.tabs[index].editor.as_ref().unwrap().text();
                self.seed_text(index, text);
            }
            self.settings_due = true;
        }
        if saved == self.prefs.settings_path() {
            self.prefs
                .apply_text(settings_text.as_deref().expect("设置保存时读取了正文"))?;
            self.settings_changed();
        }
        let tab = &self.tabs[index];
        if !tab.plain {
            self.service()
                .lsp
                .send(Lsp::Flush(self.epoch, id, tab.version));
            self.service().lsp.send(Lsp::Save(self.epoch, id));
        }
        self.service().tasks.invalidate(
            self.epoch,
            &json!({"changes":[{"path":path_text(&saved),"kind":"modify"}]}).to_string(),
        );
        self.checkpoint();
        self.refresh_git();
        if warning.is_empty() {
            self.message(format!("已保存 {}", label(&saved)));
        } else {
            self.message(warning);
        }
        Ok(())
    }

    pub(crate) fn confirm_large_file(&mut self, path: PathBuf, action: LargeFile) {
        match action {
            LargeFile::Open(jump) => self.add_file(path, jump, true),
            LargeFile::Reload(id) => {
                let result = self.reload(id, Reload::ConfirmedReadOnly);
                self.result(result);
            }
        }
    }

    fn reload(&mut self, id: u64, mode: Reload) -> Result<()> {
        let index = self.index(id).context("标签已关闭")?;
        let path = self.tabs[index].path.clone();
        let force = self.tabs[index].force || matches!(mode, Reload::ConfirmedReadOnly);
        let stamp = Stamp::read(&path)?;
        if !force && stamp.len > self.large_file_limit() {
            let already_notified = self.tabs[index].external;
            self.tabs[index].external = true;
            if matches!(mode, Reload::DiscardForSwitch) {
                bail!("文件超过当前大文件阈值，未重新加载：{}", path.display());
            }
            // 后台标签或原生文件框不抢确认；切回标签后可从外改提示重试。
            if (!already_notified || matches!(mode, Reload::Ask))
                && self.active == Some(id)
                && self.prompt.is_none()
                && self.file_dialog.is_none()
            {
                self.prompt = Some(Prompt::Large {
                    path,
                    bytes: stamp.len,
                    action: LargeFile::Reload(id),
                });
            }
            return Ok(());
        }
        // 读盘成功前，编辑内容、只读模式和恢复副本都保持不变。
        let data = DiskFile::read(&path, stamp, force)?;
        let plain = force || data.large;
        let language = if plain {
            "plaintext"
        } else {
            editor::language(&path)
        };
        let (was_plain, language_changed, caret, first_line, version) = {
            let tab = &self.tabs[index];
            let view = tab.editor.as_ref().expect("重载使用已有的编辑控件");
            (
                tab.plain,
                tab.language != language,
                view.caret(),
                view.first_line(),
                tab.version + 1,
            )
        };
        let caret = if let Some((snapshot, _)) = data.snapshot.as_ref() {
            let mut position = caret.min(snapshot.utf8_len()? as usize);
            while !snapshot.is_utf8_boundary(position as u64)? {
                position -= 1;
            }
            position
        } else {
            let mut position = caret.min(data.text.len());
            while !data.text.is_char_boundary(position) {
                position -= 1;
            }
            position
        };
        let disk_snapshot = {
            let view = self.tabs[index]
                .editor
                .as_mut()
                .expect("重载使用已有的编辑控件");
            let (replaced, snapshot) = if let Some((snapshot, lines)) = data.snapshot {
                let ending = match snapshot.eol {
                    0 => Ending::CrLf,
                    1 => Ending::Cr,
                    _ => Ending::Lf,
                };
                view.install_disk(&snapshot, lines, data.readonly, ending)?;
                (true, Some(snapshot))
            } else {
                (view.install(&data.text, data.readonly, plain), None)
            };
            if language_changed || replaced {
                view.set_language(language);
            }
            view.select(caret..caret);
            view.restore_first_line(first_line);
            if language_changed || replaced {
                self.settings_due = true;
            }
            snapshot
        };
        {
            let tab = &mut self.tabs[index];
            tab.encoding = data.encoding;
            tab.bom = data.bom;
            tab.disk = Some(data.stamp);
            tab.external = false;
            tab.deleted = false;
            tab.force = force;
            tab.plain = plain;
            tab.language = language;
            tab.version = version;
            tab.sync_at = None;
            self.history.cache.clear();
            tab.backup_at = None;
            tab.disk_snapshot = disk_snapshot;
        }
        self.diagnostics.remove(&path_text(&path));
        self.update_diagnostics();
        // 正文按新大小切换服务；纯文本大文件不能保留旧的语法诊断和 Git 标记。
        match (was_plain, plain) {
            (false, true) => {
                self.tabs[index]
                    .editor
                    .as_ref()
                    .expect("重载编辑控件存在")
                    .mark_git(&[]);
                self.service().lsp.send(Lsp::Close(self.epoch, id));
                self.service().lsp.send(Lsp::TextForget(id));
            }
            (true, false) => self.seed_text(index, data.text),
            (false, false) => {
                self.service()
                    .lsp
                    .send(Lsp::TextSeed(id, version, data.text.into_bytes()));
                self.service().lsp.send(Lsp::Flush(self.epoch, id, version));
            }
            (true, true) => {}
        }
        self.remove_backup(&path)?;
        self.refresh_find();
        self.refresh_diff();
        self.message(if data.readonly && !force {
            "解码有损，已只读打开"
        } else {
            "已从磁盘重新加载"
        });
        Ok(())
    }

    pub fn keep_mine(&mut self) {
        if let Some(tab) = self.active_mut() {
            tab.disk = Stamp::read(&tab.path).ok();
            tab.deleted = tab.disk.is_none();
            tab.external = false;
            if tab.edited() {
                tab.backup_at = Some(Instant::now());
            }
        }
    }

    fn watches(&mut self) {
        let mut external: Vec<_> = self
            .tabs
            .iter()
            .filter(|t| {
                self.root
                    .as_ref()
                    .is_none_or(|root| !t.path.starts_with(root))
            })
            .filter_map(|t| t.path.parent())
            .map(path_text)
            .collect();
        if !external.contains(&path_text(&self.prefs.directory)) {
            external.push(path_text(&self.prefs.directory));
        }
        external.sort();
        external.dedup();
        let git: Vec<_> = ["gitDir", "gitCommonDir"]
            .into_iter()
            .filter_map(|k| self.git_status[k].as_str())
            .filter(|v| !v.is_empty())
            .collect();
        let root = self.root_text();
        let value = json!([root, external, git, self.prefs.values["files.exclude"]]);
        let key = value.to_string();
        if key == self.watch_config {
            return;
        }
        self.watch_config = key;
        self.watch_gen = self.id();
        self.service().watches.set(
            self.watch_gen,
            &root,
            &value[1].to_string(),
            &value[2].to_string(),
            &value[3].to_string(),
        );
    }

    fn file_changes(&mut self, batch: Value) {
        let changed = rows(&batch["changes"]);
        let mut directories = HashSet::new();
        if let Some(root) = &self.root {
            directories.insert(path_text(root).to_lowercase());
            for row in &self.tree.rows {
                if row.directory && self.tree.expanded.contains(&row.path) {
                    directories.insert(path_text(&row.path).to_lowercase());
                }
            }
        }
        let tree_changed = batch["rescan"] == true
            || changed.iter().any(|change| {
                change["kind"] != "modify"
                    && ["path", "oldPath"].into_iter().any(|key| {
                        Path::new(strv(&change[key]))
                            .parent()
                            .is_some_and(|dir| directories.contains(&path_text(dir).to_lowercase()))
                    })
            });
        self.follow_renames(changed);
        let affects = |path: &Path| {
            batch["rescan"] == true
                || changed.iter().any(|c| {
                    ["path", "oldPath"].into_iter().any(|k| {
                        let prefix = strv(&c[k]);
                        !prefix.is_empty() && within(path, Path::new(prefix))
                    })
                })
        };
        // 忽略工作台自身会话及备份写入，不因此重建实际项目的 Git/树。
        let project_changed = batch["rescan"] == true
            || changed.iter().any(|c| {
                c["ignored"] != true && !within(Path::new(strv(&c["path"])), &self.prefs.directory)
            });
        if project_changed {
            self.history.cache.clear();
        }
        let mut reload = Vec::new();
        for tab in &mut self.tabs {
            if affects(&tab.path) {
                let previous_deleted = tab.deleted;
                let disk = Stamp::read(&tab.path).ok();
                tab.deleted = disk.is_none();
                if tab.editor.is_some() && !tab.deleted && (previous_deleted || disk != tab.disk) {
                    if tab.edited() {
                        tab.external = true;
                    } else {
                        reload.push(tab.id);
                    }
                } else if tab.editor.is_some() && tab.deleted && tab.edited() {
                    tab.external = true;
                }
            }
        }
        for id in reload {
            let result = self.reload(id, Reload::Automatic);
            self.result(result);
        }
        let settings_path = self.prefs.settings_path();
        if affects(&settings_path) {
            let result = match fs::read_to_string(&settings_path) {
                Ok(raw) => self.prefs.apply_text(&raw),
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
                    self.prefs
                        .apply_text(SETTINGS_COMMENT)
                        .expect("内置设置模板为有效的 JSONC 对象");
                    Ok(())
                }
                Err(e) => Err(e.into()),
            };
            match result {
                Ok(()) => self.settings_changed(),
                Err(e) => self.prefs.settings_error = e.to_string(),
            }
            if let Some(error) = self.prefs.error_message() {
                self.message(error);
            }
        }
        if project_changed {
            self.service()
                .tasks
                .invalidate(self.epoch, &batch.to_string());
            self.git_files_changed(changed, batch["rescan"] == true);
        }
        if tree_changed {
            let result = self.rebuild_tree();
            self.result(result);
        }
    }

    /// 按原生事件顺序追踪改名；原文件仍在时保留标签，避免跟到原子替换的备份。
    fn follow_renames(&mut self, changes: &[Value]) {
        let mut moved = false;
        for (index, change) in changes
            .iter()
            .enumerate()
            .filter(|(_, v)| v["kind"] == "rename")
        {
            let old = Path::new(strv(&change["oldPath"]));
            let new = Path::new(strv(&change["path"]));
            let case_only = path_text(old).to_lowercase() == path_text(new).to_lowercase();
            if !case_only && (old.exists() || replaced_in_batch(old, &changes[index + 1..])) {
                continue;
            }
            self.tree.expanded = self
                .tree
                .expanded
                .drain()
                .map(|dir| moved_path(&dir, old, new).unwrap_or(dir))
                .collect();
            for index in 0..self.tabs.len() {
                if let Some(destination) = moved_path(&self.tabs[index].path, old, new) {
                    let result = self.move_document(index, destination);
                    moved |= self.result(result).is_some();
                }
            }
        }
        if moved {
            self.watches();
            self.refresh_diff();
            self.checkpoint();
        }
    }

    fn move_document(&mut self, index: usize, destination: PathBuf) -> Result<()> {
        let old = self.tabs[index].path.clone();
        if path_text(&old) == path_text(&destination) {
            return Ok(());
        }
        let key = path_text(&destination).to_lowercase();
        ensure!(
            !self
                .tabs
                .iter()
                .enumerate()
                .any(|(other, tab)| other != index && path_text(&tab.path).to_lowercase() == key),
            "另一个标签已打开改名目标：{}",
            destination.display()
        );
        // 新路径的副本先写盘；旧副本等新标签状态落盘后再删除。
        // 改名时优先使用当前正文，后台可能还未交付最近一次写入。
        let mut backup = match Self::capture_backup(&self.tabs[index]) {
            Some(snapshot) => Some(snapshot),
            None => self.read_backup(&old)?,
        };
        let old_backup = self.backup_path(&old);
        if let Some(snapshot) = &mut backup {
            if old_backup == self.backup_path(&destination)
                && let Some(writer) = &self.backup_writer
            {
                writer.cancel(&old_backup);
            }
            snapshot.path = destination.clone();
            self.commit_backup(snapshot)?;
        }
        let tab = &mut self.tabs[index];
        self.history.cache.clear();
        tab.path = destination;
        let id = tab.id;
        tab.language = if tab.plain {
            "plaintext"
        } else {
            editor::language(&tab.path)
        };
        if let Some(view) = &tab.editor {
            view.set_language(tab.language);
        }
        if tab.editor.is_some() && !tab.plain {
            self.requests.retain(|_, req| req.doc != id);
            self.diagnostics.remove(&path_text(&old));
            self.update_diagnostics();
            self.service().lsp.send(Lsp::Close(self.epoch, id));
            let tab = &self.tabs[index];
            self.service().lsp.send(Lsp::Open {
                session: self.epoch,
                doc: id,
                version: tab.version,
                path: path_text(&tab.path),
                language: tab.language.to_owned(),
            });
        }
        self.settings_due = true;
        if backup.is_some() {
            self.persist()?;
            if old_backup != self.backup_path(&self.tabs[index].path) {
                self.remove_backup(&old)?;
            }
        }
        Ok(())
    }

    fn backup_path(&self, path: &Path) -> PathBuf {
        self.project_backup(&self.project_key(), path)
    }

    /// 同一个文件在不同项目窗口中可以有独立的未保存版本。
    fn project_backup(&self, key: &str, path: &Path) -> PathBuf {
        self.prefs
            .directory
            .join("backup")
            .join(backup_file_name(key, path))
    }

    fn migrate_backups(&self, key: &str, tabs: &[Tab]) -> Result<()> {
        migrate_backup_names(&self.prefs.directory, &self.session, key, tabs)
    }

    fn read_backup(&self, path: &Path) -> Result<Option<Backup>> {
        match fs::read(self.backup_path(path)) {
            Ok(raw) => {
                let backup: Backup = serde_json::from_slice(&raw)?;
                ensure!(
                    path_text(&backup.path).to_lowercase() == path_text(path).to_lowercase(),
                    "备份路径与文档不符"
                );
                Ok(Some(backup))
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
            Err(e) => Err(e.into()),
        }
    }

    fn remove_backup(&self, path: &Path) -> Result<()> {
        let path = self.backup_path(path);
        match &self.backup_writer {
            Some(writer) => writer.remove(&path),
            None => backup::remove_file(&path),
        }
    }

    fn capture_backup(tab: &OpenTab) -> Option<Backup> {
        let view = tab.editor.as_ref()?;
        if !view.dirty() || view.readonly() || view.len() as u64 > document::PLAIN_TEXT_BYTES {
            return None;
        }
        Some(Backup {
            path: tab.path.clone(),
            encoding: tab.encoding.clone(),
            bom: tab.bom,
            ending: view.eol(),
            disk: tab.disk,
            caret: view.caret(),
            first_line: view.first_line(),
            text: view.text(),
        })
    }

    fn schedule_backup(&mut self, id: u64) -> Result<()> {
        let tab = &self.tabs[self.index(id).expect("备份只针对已打开的文档")];
        let editor = tab.editor.as_ref().expect("编辑过的文档已创建控件");
        if !editor.dirty() {
            return self.remove_backup(&tab.path);
        }
        let Some(snapshot) = Self::capture_backup(tab) else {
            return Ok(());
        };
        let path = self.backup_path(&snapshot.path);
        if !path.is_file()
            && !self
                .backup_writer
                .as_ref()
                .is_some_and(|w| w.pending(&path))
        {
            // 首份副本发布前，确保崩溃恢复能从会话定位到该标签。
            self.persist()?;
        }
        if self.backup_writer.is_none() {
            self.backup_writer = Some(BackupWriter::start(self.service().waker.clone())?);
        }
        self.backup_writer
            .as_mut()
            .expect("已创建后台备份写入器")
            .enqueue(path, snapshot)
    }

    // 改名是明确的用户动作：新路径的副本实际发布后，才允许删旧路径的副本。
    fn commit_backup(&mut self, data: &Backup) -> Result<()> {
        let path = self.backup_path(&data.path);
        if let Some(writer) = &self.backup_writer {
            writer.cancel(&path);
        }
        fs::create_dir_all(path.parent().expect("恢复副本位于备份目录"))?;
        let warning = textio::write(
            &path_text(&path),
            &serde_json::to_vec(data)?,
            "UTF-8",
            false,
        )?;
        if !warning.is_empty() {
            self.message(warning);
        }
        Ok(())
    }

    pub fn tick(&mut self, ui: &mut cpui::Ui<'_>) {
        if let Some(error) = self.backup_writer.as_ref().and_then(BackupWriter::error) {
            self.message(error);
        }
        let now = Instant::now();
        let mut delay = self.save_state_at.filter(|t| *t > now).map(|t| t - now);
        if let Some(at) = self.git_open_at {
            if at <= now || self.side == Side::Git {
                self.git_open_at = None;
                startup_mark!("git probe dispatched");
                self.service().git.open(self.epoch, &self.root_text());
            } else {
                delay = Some(delay.map_or(at - now, |d| d.min(at - now)));
            }
        }
        if let Some(at) = self.navigation_diff_at {
            if at <= now {
                self.refresh_diff();
            } else {
                delay = Some(delay.map_or(at - now, |d| d.min(at - now)));
            }
        }
        if let Some(at) = self.branches.refresh_at {
            if at <= now {
                self.branches.refresh_at = None;
                if self.git_op.is_none() && !self.git_after_write {
                    self.list_branches();
                }
            } else {
                delay = Some(delay.map_or(at - now, |d| d.min(at - now)));
            }
        }
        if let Some(at) = self.find.count_at {
            if at <= now {
                self.find.count_at = None;
                self.count_find();
            } else {
                delay = Some(delay.map_or(at - now, |d| d.min(at - now)));
            }
        }
        self.visible_find();
        let mut expired = Vec::new();
        for (&req, request) in &self.requests {
            if let Some(save_by) = request.save_by {
                if save_by <= now {
                    expired.push(req);
                } else {
                    delay = Some(delay.map_or(save_by - now, |d| d.min(save_by - now)));
                }
            }
        }
        for req in expired {
            self.requests.remove(&req);
            self.service().lsp.send(Lsp::Cancel(self.epoch, req));
            self.message("格式化保存超时，未写入文件");
        }
        if self.save_state_at.is_some_and(|t| t <= now) {
            let result = self.persist();
            self.result(result);
        }
        let mut sync = Vec::new();
        let mut backup = Vec::new();
        for tab in &mut self.tabs {
            for (deadline, due) in [
                (&mut tab.sync_at, &mut sync),
                (&mut tab.backup_at, &mut backup),
            ] {
                if let Some(at) = *deadline {
                    if at <= now {
                        *deadline = None;
                        due.push(tab.id);
                    } else {
                        delay = Some(delay.map_or(at - now, |d| d.min(at - now)));
                    }
                }
            }
        }
        for id in sync {
            let version = self.tabs[self.index(id).unwrap()].version;
            self.service().lsp.send(Lsp::Flush(self.epoch, id, version));
            if self.active == Some(id) {
                self.refresh_diff();
                self.refresh_find();
            }
        }
        for id in backup {
            let result = self.schedule_backup(id);
            self.result(result);
        }
        if let Some(delay) = delay
            && !delay.is_zero()
        {
            ui.request_repaint_after(delay);
        }
        if self.settings_due {
            self.settings_due = false;
            self.bindings = commands::bindings(&self.prefs.values);
            let shortcuts = self
                .bindings
                .iter()
                .filter_map(|&(cmd, _, chord)| chord.map(|key| (key, cmd)))
                .collect::<Vec<_>>();
            let theme = self.prefs.palettes[self.prefs.theme].clone();
            for t in &mut self.tabs {
                if let Some(view) = t.editor.as_mut() {
                    view.shortcuts(shortcuts.clone());
                    view.style(&theme, &self.prefs, t.language, t.wrap, true);
                }
            }
        }
        if self.theme_dirty {
            self.theme_dirty = false;
            ui.set_appearance(if self.palette().dark {
                cpui::Appearance::Dark
            } else {
                cpui::Appearance::Light
            });
            ui.set_theme(self.palette().native_theme());
        }
    }

    fn update_diagnostics(&mut self) {
        self.diagnostic_rows = self
            .diagnostics
            .iter()
            .flat_map(|(path, issues)| {
                issues
                    .iter()
                    .cloned()
                    .map(move |issue| (path.clone(), issue))
            })
            .collect();
        let errors = self
            .diagnostic_rows
            .iter()
            .filter(|(_, issue)| issue["severity"] == 1)
            .count();
        self.diagnostic_counts = (errors, self.diagnostic_rows.len() - errors);
    }

    pub fn notices(&mut self) -> Vec<Cmd> {
        let mut input = Vec::new();
        let mut hover = None;
        let mut navigation = None;
        let mut clean = Vec::new();
        let mut diagnostics_changed = false;
        for i in 0..self.tabs.len() {
            let Some(editor) = &self.tabs[i].editor else {
                continue;
            };
            let events = editor.notices();
            let tab = &mut self.tabs[i];
            let editor = tab.editor.as_ref().unwrap();
            let active = self.active == Some(tab.id);
            let version = tab.version;
            let mut edits = Vec::new();
            for event in events {
                match event {
                    Notice::Edit {
                        start,
                        removed,
                        bytes,
                    } => {
                        tab.version += 1;
                        self.history.cache.clear();
                        if !tab.plain {
                            edits.push(Lsp::TextEdit(tab.id, tab.version, start, removed, bytes));
                        }
                        let now = Instant::now();
                        tab.sync_at = Some(now + Duration::from_millis(150));
                        // 输入停止后再采集正文；持续编辑不在 UI 线程反复复制。
                        tab.backup_at = Some(now + Duration::from_millis(750));
                    }
                    // 历史属于窗口。连按时下一条消息可能已投递到刚隐藏的旧编辑器。
                    Notice::Key(cmd)
                        if active || matches!(cmd, Cmd::NavigateBack | Cmd::NavigateForward) =>
                    {
                        input.push(cmd)
                    }
                    Notice::Navigate(point, kind) if active && self.overlay == Overlay::None => {
                        navigation = Some((point, kind));
                    }
                    Notice::Hover(point) if active && self.overlay == Overlay::None => {
                        hover = Some(point)
                    }
                    _ => {}
                }
            }
            if tab.version != version && !editor.dirty() {
                tab.backup_at = None;
                clean.push(tab.path.clone());
            }
            if tab.version != version && self.diagnostics.remove(&path_text(&tab.path)).is_some() {
                editor.show_diagnostics(&[]);
                diagnostics_changed = true;
            }
            for message in edits {
                self.service().lsp.send(message);
            }
        }
        if diagnostics_changed {
            self.update_diagnostics();
        }
        for path in clean {
            let result = self.remove_backup(&path);
            self.result(result);
        }
        if let Some((point, kind)) = navigation {
            self.lsp_request(kind, Some(point), false);
        } else if let Some(point) = hover {
            self.lsp_request("hover", Some(point), false);
        }
        input
    }

    pub fn settings_changed(&mut self) {
        self.history.cache.clear();
        self.settings_due = true;
        self.configure();
        self.configure_tasks();
        self.watches();
        let result = self.rebuild_tree();
        self.result(result);
        for t in &mut self.tabs {
            t.wrap = self.prefs.values["editor.wordWrap"] == true;
        }
    }

    pub fn set_lsp_path(&mut self, path: PathBuf) {
        let Some(lang) = self.lsp_path_language.take() else {
            return;
        };
        self.settings_json();
        self.message(format!(
            "已选择 {}；请在 settings.json 中配置 lsp.{lang}.command",
            path.display()
        ));
    }

    /// 安装提示按服务组去重；关闭卡片不取消后台安装。
    pub fn dismiss_lsp_toast(&mut self, forever: bool) {
        if let Some(toast) = self.lsp_toast.take()
            && forever
        {
            let languages = toast_languages(&toast);
            self.session.lsp_dismissed.extend(languages.iter().cloned());
            self.session_changes.dismissed.extend(languages);
            self.checkpoint();
        }
        self.show_next_lsp_toast();
    }

    fn show_next_lsp_toast(&mut self) {
        if self.lsp_toast.is_some() {
            return;
        }
        while let Some(toast) = self.lsp_pending.pop_front() {
            let langs = toast_languages(&toast);
            if !langs.iter().any(|lang| {
                self.session.lsp_dismissed.contains(lang) || self.lsp_prompted.contains(lang)
            }) {
                self.lsp_prompted.extend(langs);
                self.lsp_toast = Some(toast);
                break;
            }
        }
    }

    /// 状态栏可重开已关闭的进度/失败卡片；其他状态进入安装清单。
    pub fn open_lsp_status(&mut self) {
        let progress = self
            .active()
            .and_then(|tab| self.lsp_install.get(tab.language))
            .cloned();
        if let Some(progress) = progress {
            self.lsp_toast = Some(progress);
        } else {
            self.show_overlay(Overlay::Servers);
        }
    }

    pub fn install_lsp(&mut self, language: String) {
        let languages = self
            .lsp_status
            .get(&language)
            .or_else(|| {
                self.servers
                    .iter()
                    .find(|item| item["language"] == language)
            })
            .map_or_else(|| vec![language.clone()], toast_languages);
        let progress = json!({"language":language,"languages":languages,"phase":"preparing","message":"准备环境中…"});
        for lang in &languages {
            self.lsp_install.insert(lang.clone(), progress.clone());
        }
        self.lsp_pending.retain(|v| !same_service(v, &languages));
        self.lsp_toast = Some(progress);
        self.lsp(Lsp::Install(self.epoch, language));
        self.close_overlay();
        self.lsp(Lsp::Servers(self.epoch));
    }

    fn update_lsp_toast(&mut self, value: &Value) {
        let language = strv(&value["language"]);
        if language.is_empty() {
            return;
        }
        let mut toast = value.clone();
        if value["state"] == "missing" && value["installable"] != true {
            toast["languages"] = json!([language]);
        }
        let langs = toast_languages(&toast);
        if value["state"] == "ready" {
            self.lsp_pending.retain(|v| !same_service(v, &langs));
            if self
                .lsp_toast
                .as_ref()
                .is_some_and(|v| same_service(v, &langs))
            {
                self.dismiss_lsp_toast(false);
            }
        } else if value["state"] == "missing"
            && !langs.iter().any(|lang| self.lsp_install.contains_key(lang))
        {
            if let Some(old) = self
                .lsp_pending
                .iter_mut()
                .find(|v| same_service(v, &langs))
            {
                *old = toast;
            } else if !langs.iter().any(|lang| {
                self.lsp_prompted.contains(lang) || self.session.lsp_dismissed.contains(lang)
            }) {
                self.lsp_pending.push_back(toast);
            }
            self.show_next_lsp_toast();
        }
    }

    fn lsp_install_progress(&mut self, value: &Value) {
        let langs = toast_languages(value);
        let active = self
            .lsp_toast
            .as_ref()
            .is_some_and(|v| same_service(v, &langs));
        let own = langs.iter().any(|lang| self.lsp_install.contains_key(lang));
        let phase = strv(&value["phase"]);
        if phase == "completed" {
            for lang in &langs {
                self.lsp_install.remove(lang);
            }
            self.lsp_pending.retain(|v| !same_service(v, &langs));
            if active {
                self.dismiss_lsp_toast(false);
            }
        } else if own {
            for lang in &langs {
                self.lsp_install.insert(lang.clone(), value.clone());
            }
            if active || phase == "failed" {
                self.lsp_toast = Some(value.clone());
            }
        }
    }

    pub fn setting(&mut self, key: &str, value: Option<Value>) {
        let path = self.prefs.settings_path();
        if self
            .tabs
            .iter()
            .any(|tab| tab.path == path && (tab.edited() || tab.external))
        {
            self.message("settings.json 有未保存修改或待处理的外部修改，请先保存或放弃修改");
            return;
        }
        let result = match value {
            Some(v) => self.prefs.set(key, v),
            None => self.prefs.reset(key),
        };
        if let Some(warning) = self.result(result) {
            self.settings_changed();
            if !warning.is_empty() {
                self.message(warning);
            }
        }
    }

    pub fn choose_theme(&mut self, index: usize) {
        self.prefs.use_theme(index);
        let theme = self.palette();
        let dark = theme.dark;
        let id = theme.id.clone();
        if dark {
            self.session.last_dark_theme = id;
            self.session_changes.dark_theme = true;
        } else {
            self.session.last_light_theme = id;
            self.session_changes.light_theme = true;
        }
        self.theme_dirty = true;
        self.settings_due = true;
        self.service()
            .terminals
            .set_palette(self.palette().terminal());
        self.checkpoint();
    }

    pub fn settings_json(&mut self) {
        let path = self.prefs.settings_path();
        let result = (|| {
            let _lock = instance::lock_profile(&self.prefs.directory)?;
            if !path.exists() {
                textio::write(
                    &path_text(&path),
                    SETTINGS_COMMENT.as_bytes(),
                    "UTF-8",
                    false,
                )?;
            }
            Ok(())
        })();
        if self.result(result).is_none() {
            return;
        }
        self.close_overlay();
        self.open_file(path, None);
    }

    pub fn search(&mut self) {
        let Some(root) = self.root_text_opt() else {
            self.message("请先打开项目文件夹");
            return;
        };
        let generation = self.id();
        self.search_gen = generation;
        self.search.files.clear();
        self.search.reindex();
        self.search.error.clear();
        self.search.busy = !self.search.query.is_empty();
        self.search.stats = None;
        let options = json!({"query":self.search.query,"caseSensitive":self.search.case,"regex":self.search.regex,
            "wholeWord":self.search.word,"include":self.search.include,"exclude":self.search.exclude,
            "excludes":self.prefs.values["search.exclude"]});
        self.service()
            .search
            .start(generation, &root, &options.to_string());
    }

    fn root_text_opt(&self) -> Option<String> {
        self.root.as_deref().map(path_text)
    }

    pub fn query_palette(&mut self) {
        if !self.catalog_open {
            self.catalog_open = true;
            self.service().index.open(
                self.epoch,
                &self.root_text(),
                &self.prefs.values["files.exclude"].to_string(),
            );
        }
        let generation = self.id();
        self.picker_gen = generation;
        self.fuzzy_pages.clear();
        self.fuzzy_current = None;
        self.palette_location = None;
        self.palette_reveal = false;
        self.picker_index = 0;
        self.palette_activate = false;
        let terms = self
            .palette_query
            .strip_prefix('>')
            .map_or(self.palette_query.as_str(), str::trim_start);
        let entries: Vec<_> = commands::ALL
            .iter()
            .map(|c| json!({"id":c.id,"kind":"command","title":c.title}))
            .chain(self.prefs.palettes.iter().map(|theme| {
                json!({"id":format!("theme:{}", theme.id),"kind":"theme","title":theme.name})
            }))
            .collect();
        self.service()
            .index
            .query(self.epoch, generation, terms, &json!(entries).to_string());
    }

    /// 为虚拟列表提供完整行数，滚轮、滑块和键盘使用同一个范围。
    pub fn palette_total(&self) -> usize {
        self.fuzzy_current.map_or(0, |(_, total)| total as usize)
    }

    /// 向上、下或翻屏仅改变选中行，取消旧快照的异步定位与执行意图。
    pub fn move_palette(&mut self, delta: isize) {
        self.palette_location = None;
        self.palette_activate = false;
        self.picker_index = self
            .picker_index
            .saturating_add_signed(delta)
            .min(self.palette_total().saturating_sub(1));
        self.palette_reveal = true;
    }

    /// 键盘等待快照切换完成；鼠标直接执行用户实际点中的行。
    pub fn palette_selection(&self) -> Option<&Row> {
        self.palette_location
            .is_none()
            .then(|| self.palette_row(self.picker_index))
            .flatten()
    }

    /// 只返回当前快照的行，缺页时用 Qt 的加载占位，不执行上一次查询的结果。
    pub fn palette_row(&self, row: usize) -> Option<&Row> {
        let row = row as u32;
        let start = row / PALETTE_PAGE * PALETTE_PAGE;
        self.fuzzy_pages
            .get(&start)?
            .as_ref()?
            .get((row - start) as usize)
    }

    /// 留下当前视口及两侧的邻页；选中行只在等待执行时额外保留。
    pub fn request_palette_pages(&mut self, visible: Range<usize>) {
        let Some((snapshot, total)) = self.fuzzy_current.filter(|&(_, total)| total != 0) else {
            return;
        };
        let page = |row: usize| (row as u32).min(total - 1) / PALETTE_PAGE * PALETTE_PAGE;
        let first = page(visible.start).saturating_sub(PALETTE_PAGE);
        let last = page(visible.end.saturating_sub(1))
            .saturating_add(PALETTE_PAGE)
            .min(page(total as usize - 1));
        let selected = self.palette_activate.then(|| page(self.picker_index));
        self.fuzzy_pages
            .retain(|&start, _| (first..=last).contains(&start) || selected == Some(start));
        for start in (first..=last)
            .step_by(PALETTE_PAGE as usize)
            .chain(selected)
        {
            if self.fuzzy_pages.contains_key(&start) {
                continue;
            }
            self.fuzzy_pages.insert(start, None);
            let request = self.id();
            self.service().index.rows(
                Page {
                    session: self.epoch,
                    generation: self.picker_gen,
                    snapshot,
                    request,
                    start,
                    total,
                    stale: false,
                    rows: Vec::new(),
                },
                PALETTE_PAGE,
            );
        }
    }

    pub fn refresh_git(&mut self) {
        self.request_status(false);
    }

    /// 显式刷新、工作区变化及写后读取不能复用旧的引用指纹。
    fn request_status(&mut self, echo: bool) {
        if self.git_status["state"] != "ready" {
            return;
        }
        self.git_gen = self.id();
        self.service().git.refresh(self.epoch, self.git_gen, echo);
    }

    pub fn refresh_diff(&mut self) {
        self.navigation_diff_at = None;
        let Some(tab) = self
            .active()
            .filter(|tab| !tab.plain && tab.editor.is_some())
        else {
            return;
        };
        if self.git_status["state"] != "ready" {
            return;
        }
        let base = Path::new(strv(&self.git_status["root"]));
        let Ok(path) = tab.path.strip_prefix(base) else {
            return;
        };
        let mut input = git::Input {
            repo: self.epoch,
            generation: 0,
            doc: tab.id,
            version: tab.version,
            path: path_text(path),
            encoding: tab.encoding.clone(),
            context: self.git_gen,
        };
        self.diff_gen = self.id();
        input.generation = self.diff_gen;
        self.service().git.buffer_diff(input);
    }

    pub fn git_stage(&mut self, path: &str, stage: bool) {
        if self.git_status["state"] != "ready" || self.git_op.is_some() {
            return;
        }
        let op = self.id();
        self.git_op = Some(op);
        self.service()
            .git
            .stage(self.epoch, op, &json!([path]).to_string(), stage);
    }

    pub fn git_commit(&mut self) {
        if self.git_status["state"] != "ready" || self.git_op.is_some() {
            return;
        }
        if self.git_message.trim().is_empty()
            || !rows(&self.git_status["files"])
                .iter()
                .any(|v| !matches!(strv(&v["x"]), "." | "?" | ""))
        {
            self.message("请输入提交信息并暂存文件");
            return;
        }
        let op = self.id();
        self.git_op = Some(op);
        self.service().git.commit(self.epoch, op, &self.git_message);
    }

    pub fn list_tasks(&mut self, action: Option<Cmd>) {
        self.tasks_build_only = false;
        let intent = match action {
            Some(Cmd::TaskLast) => Some(TaskIntent::Last),
            Some(Cmd::TaskBuild) => Some(TaskIntent::Build),
            None => {
                self.service()
                    .tasks
                    .invalidate(self.epoch, r#"{"rescan":true}"#);
                None
            }
            _ => unreachable!("任务菜单只发出重新识别、运行上次和构建动作"),
        };
        self.request_tasks(intent);
    }

    fn current_task_file(&self) -> String {
        self.active()
            .map(|t| path_text(&t.path))
            .unwrap_or_default()
    }

    fn request_tasks(&mut self, intent: Option<TaskIntent>) {
        if self.root.is_none() {
            self.message("请先打开项目文件夹");
            return;
        }
        self.tasks_gen = self.id();
        self.task_file = self.current_task_file();
        self.tasks_loading = true;
        self.task_intent = intent;
        self.service()
            .tasks
            .list(self.epoch, self.tasks_gen, &self.task_file);
    }

    pub fn run_task(&mut self, item: &Value) {
        if self.current_task_file() != self.task_file {
            self.request_tasks(None);
            self.message("当前文件已改变，请重新选择任务");
            return;
        }
        if item["enabled"] != true {
            self.message(strv(&item["reason"]));
            return;
        }
        // 和 Qt 一样只保存该任务所属项目；保存可能使旧命令、参数和工作目录失效。
        let root = Path::new(strv(&item["projectRoot"]));
        let dirty: Vec<_> = self
            .tabs
            .iter()
            .filter(|t| t.edited() && within(&t.path, root))
            .map(|t| t.id)
            .collect();
        for id in dirty {
            let index = self.index(id).unwrap();
            let result = if self.tabs[index].recovery_pending {
                self.save_unopened_recovery(index)
            } else {
                self.save(id, None)
            };
            if self.result(result).is_none() {
                return;
            }
        }
        let selection = serde_json::from_value::<RunSelection>(item.clone())
            .expect("任务服务提供完整的执行参数");
        self.tasks_loading = true;
        self.message("正在核对任务…");
        self.service().tasks.run_selected(
            self.epoch,
            self.tasks_gen,
            &self.task_file,
            selection,
            self.terminals.grid,
        );
    }

    fn tasks_listed(&mut self, value: &Value) {
        self.tasks_loading = false;
        self.tasks = rows(&value["items"]).to_vec();
        self.task_errors = rows(&value["errors"]).to_vec();
        let intent = self.task_intent.take();
        if self.current_task_file() != self.task_file {
            if self.overlay == Overlay::Tasks {
                self.request_tasks(None);
            }
            self.message("当前文件已改变，请重新选择任务");
            return;
        }
        if let Some(error) = value["runError"].as_str() {
            self.message(error);
            if self.overlay != Overlay::Tasks {
                self.show_overlay(Overlay::Tasks);
            }
            return;
        }
        match intent {
            Some(TaskIntent::Last) => {
                let last = self
                    .session
                    .projects
                    .get(&self.project_key())
                    .map_or("", |project| project.last_task.as_str());
                if let Some(task) = self.tasks.iter().find(|task| task["id"] == last).cloned() {
                    self.run_task(&task);
                } else {
                    self.message(if last.is_empty() {
                        "尚无上次任务，请选择任务"
                    } else {
                        "任务已删除或改名，请重新选择"
                    });
                    self.show_overlay(Overlay::Tasks);
                }
            }
            Some(TaskIntent::Build) => {
                let mut builds = self.tasks.iter().filter(|task| task["group"] == "build");
                let first = builds.next().cloned();
                match (first, builds.next()) {
                    (None, _) => self.message("当前项目没有构建任务"),
                    (Some(task), None) => self.run_task(&task),
                    (Some(_), Some(_)) => {
                        self.tasks_build_only = true;
                        self.show_overlay(Overlay::Tasks);
                    }
                }
            }
            None => {}
        }
    }

    pub fn focus_terminal(&mut self) {
        if let Some(view) = self.active().and_then(|t| t.editor.as_ref()) {
            view.focus_parent();
        }
        self.focus_editor = false;
        self.terminals.focus = true;
    }

    pub fn shell(&mut self) {
        if self
            .terminals
            .tabs
            .iter()
            .any(|t| t.run.is_none() && t.exit.is_none())
        {
            return;
        }
        let cfg = &self.prefs.values;
        let shell = strv(&cfg["terminal.shell"]);
        let cwd = self
            .root
            .clone()
            .or_else(|| {
                self.active()
                    .and_then(|doc| doc.path.parent().map(Path::to_owned))
            })
            .or_else(|| std::env::current_dir().ok());
        let (cols, rows) = self.terminals.grid;
        let result = self.service().terminals.open(
            shell,
            "",
            &cwd.as_deref().map(path_text).unwrap_or_default(),
            HashMap::new(),
            cols,
            rows,
        );
        if let Some(id) = self.result(result) {
            self.terminals.add(id, None, "Shell".into());
        }
    }

    pub fn lsp_request(&mut self, kind: &str, point: Option<usize>, save_after: bool) {
        let Some(tab) = self.active() else {
            return;
        };
        if tab.language == "plaintext" {
            if navigation::is_navigation(kind) {
                self.message("当前文件未启用语言服务，无法跳转");
            }
            return;
        }
        let Some(view) = &tab.editor else {
            return;
        };
        if kind == "formatting" && view.readonly() {
            return;
        }
        let status = self.lsp_status.get(tab.language);
        let state = status.map(|v| strv(&v["state"]));
        // Open 已先入队；显式跳转交给后台在 didOpen 后执行，不丢掉冷启动的第一次点击。
        let queue_jump =
            navigation::is_navigation(kind) && matches!(state, None | Some("starting"));
        if state != Some("ready") && !queue_jump {
            if save_after {
                self.message("格式化保存失败：语言服务尚未就绪，未写入文件");
            } else if kind != "hover" {
                self.message(
                    status
                        .map(|v| strv(&v["message"]))
                        .filter(|msg| !msg.is_empty())
                        .unwrap_or("语言服务尚未就绪")
                        .to_owned(),
                );
            }
            return;
        }
        let caret = point.unwrap_or_else(|| view.caret());
        if matches!(kind, "definition" | "implementation")
            && let Some(hit) = self.history.lookup(tab.id, view, caret, kind)
        {
            self.cancel_navigation();
            self.history.origin = caret;
            self.follow_symbol(hit.0, hit.1);
            return;
        }
        let params = if kind == "formatting" {
            json!({"tabSize":self.prefs.values["editor.tabSize"],"insertSpaces":self.prefs.values["editor.insertSpaces"]})
        } else {
            view.position(caret)
        };
        let (doc, version) = (tab.id, tab.version);
        // 正文补丁先到镜像，Flush 才更新服务端的文档版本；不能等空闲同步后再处理 F12。
        if tab.sync_at.is_some() {
            self.service()
                .lsp
                .send(Lsp::Flush(self.epoch, doc, version));
        }
        let req = self.id();
        if let Some(old) = self
            .requests
            .iter()
            .find(|(_, v)| {
                v.doc == doc
                    && (v.kind == kind
                        || (navigation::is_navigation(kind) && navigation::is_navigation(&v.kind)))
            })
            .map(|(&id, _)| id)
        {
            self.service().lsp.send(Lsp::Cancel(self.epoch, old));
            self.requests.remove(&old);
        }
        self.requests.insert(
            req,
            LspRequest {
                kind: kind.into(),
                doc,
                point: caret,
                save_by: save_after.then(|| Instant::now() + Duration::from_secs(2)),
            },
        );
        self.service().lsp.send(Lsp::Request {
            session: self.epoch,
            req,
            doc,
            version,
            kind: kind.to_string(),
            params,
        });
    }

    pub fn complete(&mut self, item: Value) {
        let Some((id, version, caret)) = self.completion_target.take() else {
            return;
        };
        let Some(tab) = self.active().filter(|t| t.id == id && t.version == version) else {
            self.close_overlay();
            return;
        };
        let view = tab.editor.as_ref().unwrap();
        if view.readonly() || view.caret() != caret {
            self.close_overlay();
            return;
        }
        let direct = &item["textEdit"];
        let range = view
            .range(direct.get("range").unwrap_or(&direct["replace"]))
            .unwrap_or_else(|| view.word_before(caret));
        let text = direct["text"]
            .as_str()
            .or(item["insert"].as_str())
            .unwrap_or(strv(&item["label"]))
            .to_owned();
        let mut edits = vec![(range, text)];
        for entry in rows(&item["additionalTextEdits"]) {
            if let Some(range) = view.range(&entry["range"]) {
                edits.push((range, strv(&entry["text"]).to_owned()));
            }
        }
        if let Err(e) = ordered_edits(&mut edits) {
            self.message(e);
        } else {
            view.replace(&edits);
        }
        self.close_overlay();
    }

    fn lsp_reply(&mut self, req: u64, value: Value) {
        let Some(LspRequest {
            kind,
            doc: id,
            point: at,
            save_by,
        }) = self.requests.remove(&req)
        else {
            return;
        };
        if value["session"] != self.epoch || value["doc"] != id {
            return;
        }
        let Some(tab) = self.index(id).map(|i| &self.tabs[i]).filter(|t| {
            value["version"] == t.version && (self.active == Some(id) || save_by.is_some())
        }) else {
            if save_by.is_some() {
                self.message("文档已变化，格式化未保存");
            }
            return;
        };
        let view = tab.editor.as_ref().unwrap();
        if value["serverGen"]
            != self
                .lsp_status
                .get(tab.language)
                .map_or(Value::Null, |v| v["serverGen"].clone())
        {
            return;
        }
        if !value["error"].is_null() {
            if save_by.is_some() {
                self.message(format!(
                    "格式化保存失败：{}，未写入文件",
                    strv(&value["error"]["message"])
                ));
            } else if kind != "hover" {
                self.message(strv(&value["error"]["message"]));
            }
            return;
        }
        if save_by.is_some_and(|at| Instant::now() >= at) {
            self.message("格式化保存超时，未写入文件");
            return;
        }
        let result = &value["result"];
        match kind.as_str() {
            "hover" if at <= view.len() && view.focused() && self.overlay == Overlay::None => {
                let text = strv(&result["md"]);
                if !text.is_empty() {
                    let result = view.call_tip(at, text);
                    self.result(result);
                }
            }
            "completion" if view.caret() == at && self.overlay == Overlay::None => {
                let version = tab.version;
                self.completions = rows(result.get("items").unwrap_or(result)).to_vec();
                if !self.completions.is_empty() {
                    self.completion_target = Some((id, version, at));
                    self.show_overlay(Overlay::Completion);
                }
            }
            action
                if navigation::is_navigation(action)
                    && self.overlay == Overlay::None
                    && self.prompt.is_none() =>
            {
                self.show_targets(action, at, result);
            }
            "formatting" => {
                let edits: Option<Vec<_>> = rows(result)
                    .iter()
                    .map(|entry| {
                        Some((
                            view.range(&entry["range"])?,
                            entry["text"].as_str()?.to_owned(),
                        ))
                    })
                    .collect();
                let Some(mut edits) = edits else {
                    self.message("语言服务返回了无效编辑范围");
                    return;
                };
                if let Err(e) = ordered_edits(&mut edits) {
                    self.message(e);
                    return;
                }
                view.replace(&edits);
                if save_by.is_some() {
                    // 格式化本身也会生成编辑通知，镜像更新必须先于 didSave。
                    let commands = self.notices();
                    self.native_commands.extend(commands);
                    let result = self.save(id, None);
                    self.result(result);
                }
            }
            _ => {}
        }
    }

    pub fn save_active(&mut self) {
        if let Some(tab) = self.active() {
            let id = tab.id;
            let format = self.prefs.values["editor.formatOnSave"] == true
                && matches!(tab.language, "go" | "python" | "java" | "c" | "cpp")
                && tab
                    .editor
                    .as_ref()
                    .is_some_and(|v| !v.readonly() && v.len() <= 10 * 1024 * 1024);
            if format {
                self.lsp_request("formatting", None, true);
            } else {
                let result = self.save(id, None);
                self.result(result);
            }
        }
    }

    pub fn refresh_find(&mut self) {
        self.find.error.clear();
        self.find.hits.clear();
        self.find.selected = 0;
        self.find.viewport = None;
        self.find.count_at = (self.find.shown && !self.find.query.is_empty())
            .then(|| Instant::now() + Duration::from_millis(150));
        self.visible_find();
        if self.find.counting()
            && let Some(services) = &self.services
        {
            services.waker.wake();
        }
    }

    fn visible_find(&mut self) {
        let Some(tab) = self.tabs.iter().find(|tab| Some(tab.id) == self.active) else {
            return;
        };
        let Some(editor) = &tab.editor else {
            return;
        };
        if !self.find.shown && self.find.viewport.is_some() {
            return;
        }
        let bounds = editor.visible_text();
        let key = (tab.id, tab.version, bounds);
        if self.find.viewport == Some(key) {
            return;
        }
        self.find.viewport = Some(key);
        let result = if self.find.shown {
            self.find.in_range(editor, bounds, FIND_LIMIT)
        } else {
            Ok(Vec::new())
        };
        match result {
            Ok(hits) => editor.highlight(0, hits),
            Err(error) => {
                editor.highlight(0, std::iter::empty());
                self.find.error = error.to_string();
            }
        }
    }

    fn count_find(&mut self) {
        let Some(view) = self
            .tabs
            .iter()
            .find(|t| Some(t.id) == self.active)
            .and_then(|t| t.editor.as_ref())
        else {
            return;
        };
        match self.find.in_range(view, (0, view.len()), FIND_LIMIT + 1) {
            Ok(hits) => {
                let selection = view.selection();
                self.find.selected = hits
                    .iter()
                    .position(|hit| *hit == selection)
                    .map_or(0, |i| i + 1);
                self.find.hits = hits;
            }
            Err(error) => self.find.error = error.to_string(),
        }
    }

    pub fn find_step(&mut self, backward: bool) {
        let Some(view) = self
            .tabs
            .iter()
            .find(|t| Some(t.id) == self.active)
            .and_then(|t| t.editor.as_ref())
        else {
            return;
        };
        let selection = view.selection();
        let bounds = if backward {
            (selection.start, 0)
        } else {
            (selection.end, view.len())
        };
        let wrap = if backward {
            (view.len(), 0)
        } else {
            (0, view.len())
        };
        let hit = (|| -> Result<Option<Range<usize>>> {
            let hits = self.find.in_range(view, bounds, 2)?;
            if let Some(hit) = hits
                .into_iter()
                .find(|hit| !(hit.is_empty() && *hit == selection))
            {
                return Ok(Some(hit));
            }
            Ok(self.find.in_range(view, wrap, 1)?.pop())
        })();
        match hit {
            Ok(Some(hit)) => {
                view.select(hit.clone());
                self.find.selected = self
                    .find
                    .hits
                    .iter()
                    .position(|r| *r == hit)
                    .map_or(0, |i| i + 1);
            }
            Ok(None) => {}
            Err(error) => self.find.error = error.to_string(),
        }
    }

    pub fn replace_find(&mut self, all: bool) {
        let Some(view) = self
            .active()
            .and_then(|t| t.editor.as_ref())
            .filter(|v| !v.readonly())
        else {
            return;
        };
        let result = if all {
            // 显式全部替换仍操作所有匹配，不受状态栏计数上限影响。
            self.find.in_range(view, (0, view.len()), usize::MAX)
        } else {
            let selection = view.selection();
            self.find
                .in_range(view, (selection.start, view.len()), 1)
                .map(|mut hits| {
                    if hits.first() != Some(&selection) {
                        hits.clear();
                    }
                    hits
                })
        };
        match result {
            Ok(hits) => view.replace_matches(
                &self.find.query,
                &self.find.replacement,
                self.find.regex,
                &hits,
            ),
            Err(error) => {
                self.find.error = error.to_string();
                return;
            }
        }
        self.refresh_find();
        if !all {
            self.find_step(false);
        }
    }

    fn event(&mut self, event: Event) {
        match event {
            Event::FileChanges(id, value) if id == self.watch_gen => self.file_changes(value),
            Event::GitBranches(id, value)
                if self.overlay == Overlay::Branches
                    && self.branches.generation == id
                    && value["repoGen"] == self.epoch =>
            {
                self.receive_branches(value);
            }
            Event::GitStatus(id, value) if id == self.git_gen && value["repoGen"] == self.epoch => {
                if self.git_status["headOid"] != value["headOid"]
                    && let Some(view) = self.active().and_then(|t| t.editor.as_ref())
                {
                    view.mark_git(&[]);
                }
                self.git_status = value;
                self.update_badges();
                self.watches();
                if self.git_status["countsPending"] != true {
                    if self.git_after_write {
                        self.git_after_write = false;
                        if self.overlay == Overlay::Branches && self.git_op.is_none() {
                            self.list_branches();
                        }
                    }
                    self.refresh_diff();
                }
            }
            Event::GitDiff(id, value)
                if id == self.diff_gen
                    && value["repoGen"] == self.epoch
                    && value["contextGen"] == self.git_gen
                    && value["headOid"] == self.git_status["headOid"] =>
            {
                if let Some(tab) = self
                    .active()
                    .filter(|t| value["doc"] == t.id && value["version"] == t.version)
                    && tab
                        .path
                        .strip_prefix(strv(&self.git_status["root"]))
                        .is_ok_and(|p| value["path"] == path_text(p))
                    && let Some(view) = &tab.editor
                {
                    view.mark_git(rows(&value["hunks"]));
                }
            }
            Event::GitOpDone(id, value)
                if self.git_op == Some(id) && value["repoGen"] == self.epoch =>
            {
                self.finish_git_operation(&value);
            }
            Event::SearchHits { generation, files } if generation == self.search_gen => {
                for file in files {
                    if let Some(existing) = self
                        .search
                        .files
                        .iter_mut()
                        .find(|row| row.path == file.path)
                    {
                        existing.hits.extend(file.hits);
                    } else {
                        self.search.files.push(file);
                    }
                }
                self.search.reindex();
            }
            Event::SearchDone { generation, stats } if generation == self.search_gen => {
                self.search.stats = Some(stats);
                self.search.busy = false;
            }
            Event::FuzzySnapshot(v)
                if self.overlay == Overlay::Commands
                    && v.session == self.epoch
                    && v.generation == self.picker_gen =>
            {
                if self
                    .fuzzy_current
                    .is_some_and(|(snapshot, _)| snapshot >= v.snapshot)
                {
                    return;
                }
                // 索引仍在扫描时结果可能插到列表中间，按条目 ID 而非旧行号保留选择。
                let previous = self
                    .palette_location
                    .take()
                    .map(|(_, id, reveal)| (id, reveal))
                    .or_else(|| {
                        self.palette_row(self.picker_index)
                            .map(|row| (row.entry.id.clone(), self.palette_reveal))
                    });
                if previous.is_none() && self.fuzzy_current.is_some_and(|(_, total)| total > 0) {
                    self.palette_activate = false;
                }
                self.fuzzy_pages.clear();
                self.fuzzy_current = Some((v.snapshot, v.total));
                self.picker_index = self.picker_index.min(v.total.saturating_sub(1) as usize);
                if let Some((id, reveal)) = previous.filter(|_| v.total > 0) {
                    let request = self.id();
                    self.service().index.locate(
                        Location {
                            session: self.epoch,
                            generation: self.picker_gen,
                            snapshot: v.snapshot,
                            request,
                            stale: false,
                            found: false,
                            row: 0,
                        },
                        &id,
                    );
                    self.palette_location = Some((request, id, reveal));
                }
                if v.done && v.total == 0 {
                    self.palette_activate = false;
                }
                if !v.error.is_empty() {
                    self.message(v.error);
                }
            }
            Event::FuzzyPage(v)
                if !v.stale
                    && v.session == self.epoch
                    && v.generation == self.picker_gen
                    && self.overlay == Overlay::Commands
                    && self
                        .fuzzy_current
                        .is_some_and(|(snapshot, _)| snapshot == v.snapshot) =>
            {
                if let Some(page) = self.fuzzy_pages.get_mut(&v.start) {
                    *page = Some(v.rows);
                }
            }
            Event::FuzzyLocation(v)
                if !v.stale
                    && self.overlay == Overlay::Commands
                    && v.session == self.epoch
                    && v.generation == self.picker_gen
                    && self
                        .fuzzy_current
                        .is_some_and(|(snapshot, _)| snapshot == v.snapshot)
                    && self
                        .palette_location
                        .as_ref()
                        .is_some_and(|(request, _, _)| *request == v.request) =>
            {
                let (_, _, reveal) = self.palette_location.take().expect("命令面板定位已核对");
                if v.found {
                    self.picker_index = v.row as usize;
                    self.palette_reveal |= reveal;
                } else {
                    self.picker_index = 0;
                    self.palette_activate = false;
                }
            }
            Event::TermDirty(id) if self.terminals.active == Some(id) => {
                self.terminals.refresh = true
            }
            Event::TermExit { id, code } => {
                if let Some(tab) = self.terminals.tabs.iter_mut().find(|tab| tab.id == id) {
                    tab.exit = Some(code);
                }
                self.terminals.refresh = true;
            }
            Event::TasksList(session, value)
                if session == self.epoch && json_id(&value["gen"]) == self.tasks_gen =>
            {
                self.tasks_listed(&value);
            }
            Event::TaskState(session, value) if session == self.epoch => {
                let terminal = json_id(&value["terminalId"]);
                let run = json_id(&value["runId"]);
                if value["state"] == "starting" && json_id(&value["gen"]) == self.tasks_gen {
                    self.tasks_loading = false;
                    if self.status == "正在核对任务…" {
                        self.status.clear();
                    }
                    self.drawer = Some(Drawer::Term);
                    if self.overlay == Overlay::Tasks {
                        self.close_overlay();
                    }
                    self.focus_terminal();
                }
                if value["state"] == "running" && terminal != 0 {
                    self.terminals
                        .add(terminal, Some(run), strv(&value["label"]).to_owned());
                    if self.drawer == Some(Drawer::Term) {
                        self.focus_terminal();
                    }
                    let key = self.project_key();
                    self.session.projects.entry(key).or_default().last_task =
                        strv(&value["taskId"]).to_owned();
                    self.checkpoint();
                }
                if matches!(strv(&value["state"]), "failed" | "stopped" | "exited") {
                    if let Some(t) = self.terminals.tabs.iter_mut().find(|t| t.run == Some(run)) {
                        t.exit = Some(value["exitCode"].as_i64().map(|code| code as i32));
                        t.stopped = value["state"] == "stopped";
                    }
                    if value["state"] == "failed" {
                        self.message(strv(&value["message"]));
                    }
                }
                if let Some(context) = value["cmakeContext"].as_object() {
                    let root = strv(&context["projectRoot"]).to_owned();
                    if context["valid"] == true {
                        self.cmake.insert(root, value["cmakeContext"].clone());
                    } else {
                        self.cmake.remove(&root);
                    }
                    self.service().lsp.send(Lsp::CmakeContexts(
                        self.epoch,
                        json!(self.cmake.values().collect::<Vec<_>>()),
                    ));
                }
            }
            Event::LspStatus(session, value) if session == self.epoch => {
                let mut languages = rows(&value["languages"])
                    .iter()
                    .filter_map(Value::as_str)
                    .collect::<Vec<_>>();
                if languages.is_empty() {
                    languages.push(strv(&value["language"]));
                }
                let mut fresh = false;
                for lang in languages {
                    if self
                        .lsp_status
                        .get(lang)
                        .is_none_or(|old| num(&old["serverGen"]) <= num(&value["serverGen"]))
                    {
                        self.lsp_status.insert(lang.to_owned(), value.clone());
                        fresh = true;
                    }
                }
                if fresh {
                    self.history.cache.clear();
                    self.update_lsp_toast(&value);
                    if self
                        .active()
                        .is_some_and(|tab| tab.language == strv(&value["language"]))
                        && matches!(strv(&value["state"]), "missing" | "error")
                    {
                        self.message(strv(&value["message"]));
                    }
                }
            }
            Event::Diagnostics(session, value) if session == self.epoch => {
                let path = strv(&value["path"]).to_owned();
                if let Some(tab) = self.tabs.iter().find(|t| path_text(&t.path) == path) {
                    if tab.plain || (!value["version"].is_null() && value["version"] != tab.version)
                    {
                        return;
                    }
                    if let Some(view) = &tab.editor {
                        view.show_diagnostics(rows(&value["items"]));
                    }
                }
                if rows(&value["items"]).is_empty() {
                    self.diagnostics.remove(&path);
                } else {
                    self.diagnostics
                        .insert(path, rows(&value["items"]).to_vec());
                }
                self.update_diagnostics();
            }
            Event::LspResponse(req, value) => self.lsp_reply(req, value),
            Event::LspServers(id, value) if id == self.epoch => {
                self.servers = rows(&value["items"]).to_vec()
            }
            Event::LspInstallProgress(id, value) if id == self.epoch => {
                self.message(strv(&value["message"]));
                self.lsp_install_progress(&value);
                if matches!(strv(&value["phase"]), "completed" | "failed") {
                    self.service().lsp.send(Lsp::Servers(self.epoch));
                }
            }
            Event::Error { source, message } => {
                if source == "search" {
                    self.search.error = message.clone();
                    self.search.busy = false;
                }
                self.message(format!("{source}：{message}"));
            }
            _ => {}
        }
    }

    fn update_badges(&mut self) {
        self.git_badges = tree_badges(&self.git_status);
        self.git_groups = ["x", "y"].map(|key| {
            rows(&self.git_status["files"])
                .iter()
                .filter(|item| {
                    !(matches!(strv(&item[key]), "." | "") || key == "x" && item[key] == "?")
                })
                .cloned()
                .collect()
        });
    }
}

/// 文件树沿用 Qt 徽章文案；目录圆点显示子项中优先级最高的状态。
fn tree_badges(status: &Value) -> HashMap<String, TreeBadge> {
    let mut badges = HashMap::new();
    let root = strv(&status["root"]);
    if status["state"] != "ready" || root.is_empty() {
        return badges;
    }
    let root = Path::new(root);
    for item in rows(&status["files"]) {
        let path = Path::new(strv(&item["path"]));
        if path.as_os_str().is_empty() {
            continue;
        }
        let (x, y) = (strv(&item["x"]), strv(&item["y"]));
        let (letter, tone, priority) = match (x, y) {
            ("U", _) | (_, "U") | ("A", "A") | ("D", "D") => ('!', "status-error", 4),
            ("D", _) | (_, "D") => ('D', "status-error", 3),
            ("M", _) | (_, "M") => ('M', "status-modified", 2),
            ("R", _) => ('R', "status-modified", 2),
            ("C", _) => ('C', "status-modified", 2),
            ("A", _) => ('A', "status-added", 1),
            ("?", _) | (_, "?") => ('U', "status-added", 1),
            _ => continue,
        };
        let badge = TreeBadge {
            letter,
            tone,
            priority,
        };
        badges.insert(path_text(&root.join(path)).to_lowercase(), badge);
        for parent in path
            .ancestors()
            .skip(1)
            .take_while(|p| !p.as_os_str().is_empty())
        {
            let current = badges
                .entry(path_text(&root.join(parent)).to_lowercase())
                .or_insert(badge);
            if current.priority < badge.priority {
                *current = badge;
            }
        }
    }
    badges
}

impl App for Workbench {
    fn ui(&mut self, ui: &mut cpui::Ui<'_>) {
        self.draw(ui);
    }

    fn paint(&mut self, _: u32, frame: &mut cpui::Frame<'_>, rect: cpui::Rect) {
        if let Some(background) = &self.editor_background {
            background.paint(frame, rect);
        }
    }

    fn close_requested(&mut self, _: Window) -> bool {
        if self.pending_close {
            return true;
        }
        if self.prompt.is_some() || self.file_dialog.is_some() {
            return false;
        }
        // 先消费子控件的修改通知，不能在它们尚未交付时判断是否可退出。
        self.notices();
        self.switch(Switch::Exit);
        if let Some(service) = &self.services {
            service.waker.wake();
        }
        self.pending_close
    }

    fn update(&mut self, app: &mut AppControl<'_>) {
        if app.windows().is_empty() {
            app.quit();
            return;
        }
        self.initialize(app.waker());
        let (activated, registration) = self.instance.take_activation();
        self.result(registration);
        if activated && !self.pending_close {
            self.instance.raise();
            if self.prompt.is_none() && self.file_dialog.is_none() && self.overlay == Overlay::None
            {
                self.focus_editor = true;
            }
        }
        // 同时到达的原生编辑先更新版本，旧语言服务响应不能应用到新正文。
        let commands = self.notices();
        // 原生导航在消息到达时直接定位；有更早的命令或尚未加载的文档时保持原顺序。
        for cmd in commands {
            if self.native_commands.is_empty()
                && self.pending_jump.is_none()
                && self.overlay == Overlay::None
                && self.prompt.is_none()
                && self.file_dialog.is_none()
            {
                match cmd {
                    Cmd::NavigateBack | Cmd::NavigateForward => {
                        self.navigate_history(cmd == Cmd::NavigateForward)
                    }
                    Cmd::Definition => self.lsp_request("definition", None, false),
                    Cmd::Implementation => self.lsp_request("implementation", None, false),
                    _ => self.native_commands.push(cmd),
                }
            } else {
                self.native_commands.push(cmd);
            }
        }
        for event in self.service().events.drain() {
            self.event(event);
        }
    }
}

fn workspace_key(root: Option<&Path>) -> String {
    match root {
        Some(path) => format!("project:{}", path_text(path).to_lowercase()),
        None => "welcome:".into(),
    }
}

/// 旧副本只在归属明确时迁入，冲突保留两份正文。
fn migrate_backup_names(
    directory: &Path,
    session: &Session,
    key: &str,
    tabs: &[Tab],
) -> Result<()> {
    let dir = directory.join("backup");
    let project = xxhash_rust::xxh3::xxh3_128(key.as_bytes());
    let mut conflicts = Vec::new();
    for tab in tabs {
        let legacy = legacy_backup_name(&tab.path);
        let scoped = dir.join(format!("{project:032x}-{legacy}"));
        let unscoped = dir.join(legacy);
        if !scoped.is_file() && !unscoped.is_file() {
            continue;
        }
        let _lock = instance::lock_profile(directory)?;
        let new = directory
            .join("backup")
            .join(backup_file_name(key, &tab.path));
        for old in [scoped, unscoped.clone()] {
            if !old.is_file() {
                continue;
            }
            if old == unscoped {
                let owners = session
                    .projects
                    .values()
                    .filter(|p| {
                        p.tabs.iter().any(|saved| {
                            path_text(&saved.path).to_lowercase()
                                == path_text(&tab.path).to_lowercase()
                        })
                    })
                    .count();
                if owners != 1 {
                    conflicts.push(format!("旧版恢复副本归属不唯一：{}", old.display()));
                    continue;
                }
            }
            if new.exists() {
                conflicts.push(format!("恢复副本同名冲突，已保留原件：{}", old.display()));
                continue;
            }
            fs::rename(&old, &new)
                .with_context(|| format!("迁移恢复副本失败：{}", old.display()))?;
        }
    }
    ensure!(conflicts.is_empty(), "{}", conflicts.join("；"));
    Ok(())
}

/// Qt 首次迁入和正常备份使用相同的项目及文件身份。
pub(crate) fn backup_file_name(key: &str, path: &Path) -> String {
    let project = xxhash_rust::xxh3::xxh3_128(key.as_bytes());
    let file = xxhash_rust::xxh3::xxh3_64(path_text(path).to_lowercase().as_bytes());
    format!("{project:032x}-{file:016x}.json")
}

fn legacy_backup_name(path: &Path) -> String {
    use std::hash::{Hash, Hasher};
    let mut hash = std::collections::hash_map::DefaultHasher::new();
    path_text(path).to_lowercase().hash(&mut hash);
    format!("{:016x}.json", hash.finish())
}

pub(crate) fn rows(v: &Value) -> &[Value] {
    v.as_array().map(Vec::as_slice).unwrap_or(&[])
}
pub(crate) fn strv(v: &Value) -> &str {
    v.as_str().unwrap_or("")
}
pub(crate) fn num(v: &Value) -> usize {
    v.as_u64().unwrap_or(0) as usize
}

/// ReplaceFileW 先移走原文件，再把临时文件改回原名。即使原名随后被删，也不能跟到备份。
fn replaced_in_batch(old: &Path, remaining: &[Value]) -> bool {
    let source = path_text(old).to_lowercase();
    remaining
        .iter()
        .any(|change| change["kind"] == "rename" && strv(&change["path"]).to_lowercase() == source)
}

pub(crate) fn toast_languages(value: &Value) -> Vec<String> {
    let langs: Vec<_> = rows(&value["languages"])
        .iter()
        .filter_map(Value::as_str)
        .filter(|lang| !lang.is_empty())
        .map(str::to_owned)
        .collect();
    if langs.is_empty() {
        vec![strv(&value["language"]).to_owned()]
    } else {
        langs
    }
}

fn same_service(value: &Value, languages: &[String]) -> bool {
    toast_languages(value)
        .iter()
        .any(|lang| languages.contains(lang))
}
fn json_id(v: &Value) -> u64 {
    v.as_str()
        .and_then(|s| s.parse().ok())
        .or_else(|| v.as_u64())
        .unwrap_or(0)
}

fn ordered_edits(edits: &mut [(Range<usize>, String)]) -> Result<()> {
    edits.sort_by_key(|(range, _)| (range.start, range.end));
    ensure!(
        edits.windows(2).all(|v| v[0].0.end <= v[1].0.start),
        "语言服务返回了重叠的编辑"
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn legacy_backup_names_migrate_once_without_overwriting_conflicts() -> Result<()> {
        let directory = tempfile::tempdir()?;
        let dir = directory.path();
        let store = dir.join("backup");
        fs::create_dir(&store)?;
        let key = "project:d:/sample";
        let tab = Tab {
            path: PathBuf::from("D:/sample/document.txt"),
            caret: 0,
            first_line: 0,
        };
        let project = xxhash_rust::xxh3::xxh3_128(key.as_bytes());
        let old = store.join(format!("{project:032x}-{}", legacy_backup_name(&tab.path)));
        let new = store.join(backup_file_name(key, &tab.path));
        fs::write(&old, "旧副本")?;
        migrate_backup_names(dir, &Session::default(), key, std::slice::from_ref(&tab))?;
        assert!(!old.exists());
        assert_eq!(fs::read_to_string(&new)?, "旧副本");
        fs::write(&old, "冲突副本")?;
        assert!(
            migrate_backup_names(dir, &Session::default(), key, std::slice::from_ref(&tab))
                .is_err()
        );
        assert_eq!(fs::read_to_string(&old)?, "冲突副本");
        assert_eq!(fs::read_to_string(&new)?, "旧副本");
        Ok(())
    }

    #[test]
    fn tree_uses_qt_badge_names_and_highest_directory_priority() {
        let status = json!({"state":"ready","root":"D:/Repo","files":[
            {"path":"Src/New.txt","x":"?","y":"?"},
            {"path":"Src/Nested/Modified.txt","x":"M","y":"."},
            {"path":"Src/Nested/Deleted.txt","x":".","y":"D"},
            {"path":"Src/Conflict.txt","x":"A","y":"A"},
            {"path":"Other/Renamed.txt","x":"R","y":"."},
            {"path":"Other/Copied.txt","x":"C","y":"."},
            {"path":"Other/Added.txt","x":"A","y":"."}
        ]});
        let badges = tree_badges(&status);
        for (path, letter, tone) in [
            ("src/new.txt", 'U', "status-added"),
            ("src/nested/modified.txt", 'M', "status-modified"),
            ("src/nested/deleted.txt", 'D', "status-error"),
            ("src/conflict.txt", '!', "status-error"),
            ("other/renamed.txt", 'R', "status-modified"),
            ("other/copied.txt", 'C', "status-modified"),
            ("other/added.txt", 'A', "status-added"),
            ("src/nested", 'D', "status-error"),
            ("src", '!', "status-error"),
            ("other", 'R', "status-modified"),
        ] {
            let result = badges[&format!("d:/repo/{path}")];
            assert_eq!((result.letter, result.tone), (letter, tone), "{path}");
        }
        assert!(!badges.contains_key("d:/repo"));
    }
}
