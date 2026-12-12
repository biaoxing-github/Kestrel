//! C++ ↔ Rust 唯一的接口文件。两条通道：
//! - C++ → Rust：本文件 `extern "Rust"` 中的同步函数；持续 I/O 在后台，文件读写/PTY 创建回收同步执行；
//! - Rust → C++：`Hub` 事件队列 + `Waker::wake()`，UI 线程被唤醒后调用 `drain_events()`。
//!
//! 事件载荷格式见《轻量级开发编辑器开发方案》4.1 事件表；新增或修改时两端同步改。

use std::fs::{self, File};
use std::path::Path;
use std::sync::Arc;

use crate::exclude::Excludes;
use crate::hub::{Event, Hub};
use crate::search::Searches;
use crate::term::{Palette, Terminals};

#[cxx::bridge(namespace = "kestrel")]
pub(crate) mod ffi {
    enum EventKind {
        /// id=watch generation，json={seq,changes,rescan,message}；仅 FileEvents 消费。
        FileChanges,
        /// id=generation，json=[{path,hits:[{line,col,text,ranges}]}]；col=UTF-8 字节，ranges=UTF-16。
        SearchHits,
        /// id=generation，json={files,hits,truncated,ms}。
        SearchDone,
        /// id=generation，json={paths:[相对路径],done:bool}。
        FileList,
        /// 模糊结果不走JSON；三个有界类型载荷由对应kind区分。
        FuzzySnapshot,
        FuzzyPage,
        FuzzyLocation,
        /// id=状态请求代号，json={repoGen,root,gitDir,state,branch,files,...}。
        GitStatus,
        /// id=diff代号，json={repoGen,root,path,doc,version,contextGen,headOid,basePath,baseBlob,state,reason,hunks,message}。
        GitDiff,
        /// id=操作代号，json={repoGen,root,op,ok,message}。
        GitOpDone,
        /// id=session；服务实例、根、语言和生命周期状态。
        LspStatus,
        /// id=session；按路径索引，doc/version可空。
        Diagnostics,
        /// id=req；session/serverGen/doc/version/kind/result/error。
        LspResponse,
        /// id=session；安装阶段、字节进度和具体失败原因。
        LspInstallProgress,
        /// id=session；固定清单及查找/安装状态。
        LspServers,
        /// id=session；一次完整的任务列表及逐字段错误。
        TasksList,
        /// id=session；按 runId 过滤的任务状态，不随发现 gen 失效。
        TaskState,
        /// id=旧session；全部任务树和PTY已在任务线程回收。
        TasksClosed,
        /// id=旧session；旧语言服务树已回收，可交接项目锁。
        LspSessionClosed,
        /// 后台错误；json = {source, message}
        Error,
        /// 仅 `--self-test` 使用；id = 序号，json 为空
        SelfTest,
        /// 可见帧更新；id = term_id，json = {}
        TermDirty,
        /// 进程退出；id = term_id，json = {code: number|null}
        TermExit,
    }

    struct Event {
        kind: EventKind,
        id: u64,
        json: String,
        fuzzy_snapshot: FuzzySnapshot,
        fuzzy_page: FuzzyPage,
        fuzzy_location: FuzzyLocation,
    }

    enum FuzzyKind {
        File,
        Command,
        Theme,
    }
    #[derive(Clone)]
    struct FuzzyRow {
        id: String,
        kind: FuzzyKind,
        title: String,
        path: String,
        positions: Vec<u32>,
    }
    #[derive(Default)]
    struct FuzzySnapshot {
        session: u64,
        generation: u64,
        snapshot: u64,
        total: u32,
        query: String,
        done: bool,
        error: String,
    }
    #[derive(Default)]
    struct FuzzyPage {
        session: u64,
        generation: u64,
        snapshot: u64,
        request: u64,
        start: u32,
        total: u32,
        stale: bool,
        rows: Vec<FuzzyRow>,
    }
    #[derive(Default)]
    struct FuzzyLocation {
        session: u64,
        generation: u64,
        snapshot: u64,
        request: u64,
        stale: bool,
        found: bool,
        row: u32,
    }

    /// binary=true 时无文本；lossy=true 时 UI 以只读加载。
    struct LoadedFile {
        text: String,
        encoding: String,
        bom: bool,
        lossy: bool,
        binary: bool,
    }

    struct FuzzyMatch {
        score: i32,
        positions: Vec<u32>,
    }

    // flags 使用 alacritty_terminal 0.26.0 的 Flags；fg/bg 为已解析的 0xAARRGGBB。
    struct TermCell {
        ch: u32,
        fg: u32,
        bg: u32,
        flags: u16,
        selected: bool,
    }
    struct TermFrame {
        cols: u16,
        rows: u16,
        cursor_row: u16,
        cursor_col: u16,
        cursor_visible: bool,
        display_offset: u32,
        cells: Vec<TermCell>,
    }

    extern "Rust" {
        type Core;
        fn core_new(
            waker: UniquePtr<Waker>,
            log_dir: &str,
            servers_dir: &str,
            manifest_json: &str,
        ) -> Box<Core>;
        fn core_version() -> String;
        /// 保持 QString 的 UTF-16 下标；线程局部复用匹配器，不为每个条目分配打分矩阵。
        fn fuzzy_score(pattern: &[u16], text: &[u16]) -> FuzzyMatch;
        fn drain_events(self: &Core) -> Vec<Event>;
        /// 后台线程连续推送 n 个 SelfTest 事件，用于验证事件通道（开发方案 Phase 0.8）
        fn self_test(self: &Core, n: u32);

        fn jsonc_to_json(text: &str) -> Result<String>;
        /// 仅编辑顶层标量，空value_json删除键；其余原文本不重排。
        fn jsonc_edit_top_level(text: &str, key: &str, value_json: &str) -> Result<String>;
        /// 编译 VS Code color-theme.json（JSONC）；返回 {name, dark, colors, ansi}，见 theme.rs
        fn compile_theme(jsonc: &str, fallback_name: &str) -> Result<String>;
        fn read_text_file(path: &str) -> Result<LoadedFile>;
        type DiskSnapshot;
        /// 新建不可变 UTF-8 磁盘快照；两种 UI 使用相同的编码、BOM、只读和换行判定。
        fn read_disk_snapshot(path: &str) -> Result<Box<DiskSnapshot>>;
        fn snapshot_path(self: &DiskSnapshot) -> &str;
        fn snapshot_skip(self: &DiskSnapshot) -> u64;
        fn snapshot_encoding(self: &DiskSnapshot) -> &str;
        fn snapshot_bom(self: &DiskSnapshot) -> bool;
        fn snapshot_lossy(self: &DiskSnapshot) -> bool;
        fn snapshot_eol(self: &DiskSnapshot) -> u32;
        type TextWriter;
        /// 逐块保存正文；只有finish成功后才替换目标文件。
        fn text_writer_begin(path: &str, encoding: &str, bom: bool) -> Result<Box<TextWriter>>;
        fn text_writer_chunk(self: &mut TextWriter, chunk: &[u8]) -> Result<()>;
        fn text_writer_finish(self: &mut TextWriter) -> Result<String>;
        /// 保存成功返回清理警告（无警告为空）；写盘失败仍通过Result报告。
        fn write_text_file(path: &str, utf8: &[u8], encoding: &str, bom: bool) -> Result<String>;
        fn search_start(self: &Core, generation: u64, root: &str, opts_json: &str);
        fn list_files(self: &Core, generation: u64, root: &str, exclude_json: &str);
        /// 面板三类数据源与list_files共用线程；这里只复制入队。
        fn fuzzy_open(self: &Core, session: u64, root: &str, exclude_json: &str);
        fn fuzzy_query(self: &Core, session: u64, generation: u64, query: &str, entries_json: &str);
        fn fuzzy_close(self: &Core, session: u64);
        fn fuzzy_rows(
            self: &Core,
            session: u64,
            generation: u64,
            snapshot: u64,
            request: u64,
            start: u32,
            count: u32,
        );
        fn fuzzy_locate(
            self: &Core,
            session: u64,
            generation: u64,
            snapshot: u64,
            request: u64,
            id: &str,
        );
        /// 目录数组为规范绝对路径；排除数组由 Settings 校验，换代不重开相同目录句柄。
        fn watch_set(
            self: &Core,
            generation: u64,
            workspace_root: &str,
            external_dirs_json: &str,
            git_dirs_json: &str,
            files_exclude_json: &str,
        );
        fn git_open(self: &Core, repo_gen: u64, workspace_root: &str);
        fn git_refresh(self: &Core, repo_gen: u64, generation: u64, echo_check: bool);
        /// Git 后台仅对指定版本的镜像取点时正文；迟到结果由门面按代号丢弃。
        #[allow(clippy::too_many_arguments)] // 与已确认桥接字段逐项对应。
        fn git_buffer_diff(
            self: &Core,
            repo_gen: u64,
            generation: u64,
            doc: u64,
            version: i32,
            path: &str,
            encoding: &str,
            context_gen: u64,
        );
        fn git_stage(self: &Core, repo_gen: u64, operation: u64, paths_json: &str, stage: bool);
        fn git_commit(self: &Core, repo_gen: u64, operation: u64, message: &str);
        fn lsp_configure(
            self: &Core,
            session: u64,
            workspace_root: &str,
            settings_json: &str,
            defer_java: bool,
        );
        fn lsp_close_session(self: &Core, session: u64);
        fn lsp_cmake_contexts(self: &Core, session: u64, contexts_json: &str);
        /// 只在首次订阅或整体重载发送快照；平时只发送拥有的新增字节。
        fn text_seed(self: &Core, doc: u64, version: i32, utf8: &[u8]);
        fn text_edit(
            self: &Core,
            doc: u64,
            version: i32,
            start: usize,
            deleted: usize,
            utf8: &[u8],
        );
        fn text_forget(self: &Core, doc: u64);
        fn lsp_open(self: &Core, session: u64, doc: u64, version: i32, path: &str, language: &str);
        fn lsp_flush(self: &Core, session: u64, doc: u64, version: i32);
        fn lsp_save(self: &Core, session: u64, doc: u64);
        fn lsp_close(self: &Core, session: u64, doc: u64);
        #[allow(clippy::too_many_arguments)] // 与4.15逐字段一致，不另加序列化请求层。
        fn lsp_request(
            self: &Core,
            session: u64,
            req: u64,
            doc: u64,
            version: i32,
            kind: &str,
            params_json: &str,
        );
        fn lsp_cancel(self: &Core, session: u64, req: u64);
        fn lsp_restart(self: &Core, session: u64, doc: u64);
        fn lsp_install(self: &Core, session: u64, language: &str);
        fn lsp_servers(self: &Core, session: u64);

        /// files.exclude 编译一次；逐行判断只读缓存，不触发磁盘 I/O。
        type Excludes;
        fn excludes_new(root: &str, patterns_json: &str) -> Result<Box<Excludes>>;
        fn excludes_match(rules: &Excludes, rel_path: &str, is_dir: bool) -> bool;

        /// shell 为可执行文件路径；args 原样拼在命令行后（调用方负责引号），空串表示无参数。
        fn term_open(
            self: &Core,
            shell: &str,
            args: &str,
            cwd: &str,
            env_json: &str,
            cols: u16,
            rows: u16,
        ) -> Result<u64>;
        fn term_input(self: &Core, id: u64, bytes: &[u8]);
        /// key = Qt::Key；mods = Shift:1 | Alt:2 | Ctrl:4。
        fn term_key(self: &Core, id: u64, key: u32, mods: u8, text: &str);
        fn term_paste(self: &Core, id: u64, text: &str);
        fn term_scroll(self: &Core, id: u64, lines: i32);
        /// 拖选边缘只滚历史，绝不向 PTY 注入按键。
        fn term_scroll_history(self: &Core, id: u64, lines: i32);
        fn term_select(self: &Core, id: u64, kind: u8, row: i32, col: u16);
        fn term_selection_text(self: &Core, id: u64) -> String;
        fn term_resize(self: &Core, id: u64, cols: u16, rows: u16);
        fn term_frame(self: &Core, id: u64) -> TermFrame;
        fn term_set_palette(self: &Core, ansi: [u32; 16], fg: u32, bg: u32);
        fn term_close(self: &Core, id: u64);

        fn tasks_open(self: &Core, session: u64, workspace: &str, tasks_file: &str);
        fn tasks_configure(self: &Core, session: u64, python_json: &str);
        fn tasks_list(self: &Core, session: u64, generation: u64, file: &str);
        fn tasks_invalidate(self: &Core, session: u64, batch_json: &str);
        fn tasks_run(
            self: &Core,
            session: u64,
            generation: u64,
            task_id: &str,
            file: &str,
            cols: u16,
            rows: u16,
        );
        fn tasks_stop(self: &Core, session: u64, run_id: u64);
        fn tasks_close(self: &Core, session: u64);
    }

    unsafe extern "C++" {
        include!("core/Waker.h");
        type Waker;
        fn wake(self: &Waker);
    }
}

// SAFETY: C++ 的 Waker::wake 只调用 QMetaObject::invokeMethod(..., Qt::QueuedConnection)，
// Qt 保证该调用可在任意线程进行；Waker 本身没有可变状态。
unsafe impl Send for ffi::Waker {}
unsafe impl Sync for ffi::Waker {}

// 非模糊事件仍走原JSON字段；仅对应kind的类型载荷有值。
impl Default for ffi::Event {
    fn default() -> Self {
        Self {
            kind: ffi::EventKind::Error,
            id: 0,
            json: String::new(),
            fuzzy_snapshot: ffi::FuzzySnapshot::default(),
            fuzzy_page: ffi::FuzzyPage::default(),
            fuzzy_location: ffi::FuzzyLocation::default(),
        }
    }
}

pub struct Core {
    tasks: crate::tasks::Tasks,
    // Git 会向镜像线程取点时正文，关停顺序必须先 Git 再 LSP。
    git: crate::git::Git,
    lsp: crate::lsp::Lsp,
    watches: crate::watch::Watches,
    searches: Searches,
    catalog: crate::fuzzy::Catalog,
    // 先销毁并 join 终端，再释放 Hub/Waker；CoreBridge 此时仍然存在。
    terminals: Arc<Terminals>,
    hub: Arc<Hub<Event>>,
}

fn core_new(
    waker: cxx::UniquePtr<ffi::Waker>,
    log_dir: &str,
    servers_dir: &str,
    manifest_json: &str,
) -> Box<Core> {
    init_log(Path::new(log_dir));
    log::info!("kestrel_core {} 启动", env!("CARGO_PKG_VERSION"));
    let hub = Hub::new(move || {
        if let Some(w) = waker.as_ref() {
            w.wake();
        }
    });
    let hub = Arc::new(hub);
    let terminals = Arc::new(Terminals::new(hub.clone()));
    let lsp = crate::lsp::Lsp::new(hub.clone(), servers_dir.into(), manifest_json.into());
    Box::new(Core {
        tasks: crate::tasks::Tasks::new(hub.clone(), terminals.clone()),
        git: crate::git::Git::new(hub.clone(), lsp.text_sender()),
        lsp,
        watches: crate::watch::Watches::new(hub.clone()),
        searches: Searches::new(hub.clone()),
        catalog: crate::fuzzy::Catalog::new(hub.clone()),
        terminals,
        hub,
    })
}

fn fuzzy_score(pattern: &[u16], text: &[u16]) -> ffi::FuzzyMatch {
    let (score, positions) = crate::fuzzy::score(pattern, text);
    ffi::FuzzyMatch { score, positions }
}

fn core_version() -> String {
    env!("CARGO_PKG_VERSION").to_string()
}

fn excludes_new(root: &str, patterns_json: &str) -> anyhow::Result<Box<Excludes>> {
    let patterns: Vec<String> = serde_json::from_str(patterns_json)?;
    Ok(Box::new(Excludes::new(
        Path::new(root),
        patterns.iter().map(String::as_str),
    )?))
}

fn excludes_match(rules: &Excludes, rel_path: &str, is_dir: bool) -> bool {
    rules.is_relative_excluded(Path::new(rel_path), is_dir)
}

impl Core {
    fn lsp_install(&self, session: u64, language: &str) {
        self.lsp
            .send(crate::lsp::Command::Install(session, language.into()));
    }
    fn lsp_cmake_contexts(&self, session: u64, contexts_json: &str) {
        self.lsp.send(crate::lsp::Command::CmakeContexts(
            session,
            serde_json::from_str(contexts_json).expect("门面配置上下文JSON"),
        ));
    }
    fn lsp_servers(&self, session: u64) {
        self.lsp.send(crate::lsp::Command::Servers(session));
    }
    fn lsp_configure(
        &self,
        session: u64,
        workspace_root: &str,
        settings_json: &str,
        defer_java: bool,
    ) {
        self.lsp.send(crate::lsp::Command::Configure(
            session,
            workspace_root.into(),
            serde_json::from_str(settings_json).expect("Settings已校验JSON"),
            defer_java,
        ));
    }
    fn text_seed(&self, doc: u64, version: i32, utf8: &[u8]) {
        self.lsp
            .send(crate::lsp::Command::TextSeed(doc, version, utf8.into()));
    }
    fn text_edit(&self, doc: u64, version: i32, start: usize, deleted: usize, utf8: &[u8]) {
        self.lsp.send(crate::lsp::Command::TextEdit(
            doc,
            version,
            start,
            deleted,
            utf8.into(),
        ));
    }
    fn text_forget(&self, doc: u64) {
        self.lsp.send(crate::lsp::Command::TextForget(doc));
    }
    fn lsp_open(&self, session: u64, doc: u64, version: i32, path: &str, language: &str) {
        self.lsp.send(crate::lsp::Command::Open {
            session,
            doc,
            version,
            path: path.into(),
            language: language.into(),
        });
    }
    fn lsp_flush(&self, session: u64, doc: u64, version: i32) {
        self.lsp
            .send(crate::lsp::Command::Flush(session, doc, version));
    }
    fn lsp_save(&self, session: u64, doc: u64) {
        self.lsp.send(crate::lsp::Command::Save(session, doc));
    }
    fn lsp_close(&self, session: u64, doc: u64) {
        self.lsp.send(crate::lsp::Command::Close(session, doc));
    }
    #[allow(clippy::too_many_arguments)] // 保持已确认桥接签名。
    fn lsp_request(
        &self,
        session: u64,
        req: u64,
        doc: u64,
        version: i32,
        kind: &str,
        params_json: &str,
    ) {
        self.lsp.send(crate::lsp::Command::Request {
            session,
            req,
            doc,
            version,
            kind: kind.into(),
            params: serde_json::from_str(params_json).expect("门面产生的JSON"),
        });
    }
    fn lsp_cancel(&self, session: u64, req: u64) {
        self.lsp.send(crate::lsp::Command::Cancel(session, req));
    }
    fn lsp_restart(&self, session: u64, doc: u64) {
        self.lsp.send(crate::lsp::Command::Restart(session, doc));
    }
    fn watch_set(&self, generation: u64, root: &str, external: &str, git: &str, excludes: &str) {
        self.watches.set(generation, root, external, git, excludes);
    }
    fn drain_events(&self) -> Vec<ffi::Event> {
        self.hub
            .drain()
            .into_iter()
            .filter_map(|event| match event {
                Event::FuzzySnapshot(s) => self
                    .catalog
                    .is_snapshot_current(s.session, s.generation, s.snapshot)
                    .then_some(Event::FuzzySnapshot(s)),
                Event::FuzzyPage(mut p) => {
                    if !self.catalog.is_current(p.session, p.generation) {
                        return None;
                    }
                    if !self
                        .catalog
                        .is_snapshot_current(p.session, p.generation, p.snapshot)
                    {
                        p.stale = true;
                        p.rows.clear();
                    }
                    Some(Event::FuzzyPage(p))
                }
                Event::FuzzyLocation(mut p) => {
                    if !self.catalog.is_current(p.session, p.generation) {
                        return None;
                    }
                    if !self
                        .catalog
                        .is_snapshot_current(p.session, p.generation, p.snapshot)
                    {
                        p.stale = true;
                        p.found = false;
                    }
                    Some(Event::FuzzyLocation(p))
                }
                event => Some(event),
            })
            .map(|event| match event {
                Event::GitBranches(..) => unreachable!("只有 Rust 工作台会发起分支列表请求"),
                Event::TasksClosed(id) => ffi::Event {
                    kind: ffi::EventKind::TasksClosed,
                    id,
                    ..Default::default()
                },
                Event::LspSessionClosed(id) => ffi::Event {
                    kind: ffi::EventKind::LspSessionClosed,
                    id,
                    ..Default::default()
                },
                Event::TasksList(id, value) => ffi::Event {
                    kind: ffi::EventKind::TasksList,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::TaskState(id, value) => ffi::Event {
                    kind: ffi::EventKind::TaskState,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::LspInstallProgress(id, value) => ffi::Event {
                    kind: ffi::EventKind::LspInstallProgress,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::LspServers(id, value) => ffi::Event {
                    kind: ffi::EventKind::LspServers,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::LspStatus(id, value) => ffi::Event {
                    kind: ffi::EventKind::LspStatus,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::Diagnostics(id, value) => ffi::Event {
                    kind: ffi::EventKind::Diagnostics,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::LspResponse(id, value) => ffi::Event {
                    kind: ffi::EventKind::LspResponse,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::FileChanges(id, value) => ffi::Event {
                    kind: ffi::EventKind::FileChanges,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::GitStatus(id, value) => ffi::Event {
                    kind: ffi::EventKind::GitStatus,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::GitDiff(id, value) => ffi::Event {
                    kind: ffi::EventKind::GitDiff,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::GitOpDone(id, value) => ffi::Event {
                    kind: ffi::EventKind::GitOpDone,
                    id,
                    json: value.to_string(),
                    ..Default::default()
                },
                Event::SearchHits { generation, files } => ffi::Event {
                    kind: ffi::EventKind::SearchHits,
                    id: generation,
                    json: serde_json::to_string(&files).expect("搜索载荷可序列化"),
                    ..Default::default()
                },
                Event::SearchDone { generation, stats } => ffi::Event {
                    kind: ffi::EventKind::SearchDone,
                    id: generation,
                    json: serde_json::to_string(&stats).expect("搜索统计可序列化"),
                    ..Default::default()
                },
                Event::FileList {
                    generation,
                    paths,
                    done,
                } => ffi::Event {
                    kind: ffi::EventKind::FileList,
                    id: generation,
                    json: serde_json::json!({"paths": paths, "done": done}).to_string(),
                    ..Default::default()
                },
                Event::FuzzySnapshot(s) => ffi::Event {
                    kind: ffi::EventKind::FuzzySnapshot,
                    fuzzy_snapshot: ffi::FuzzySnapshot {
                        session: s.session,
                        generation: s.generation,
                        snapshot: s.snapshot,
                        total: s.total,
                        query: s.query,
                        done: s.done,
                        error: s.error,
                    },
                    ..Default::default()
                },
                Event::FuzzyPage(p) => ffi::Event {
                    kind: ffi::EventKind::FuzzyPage,
                    fuzzy_page: ffi::FuzzyPage {
                        session: p.session,
                        generation: p.generation,
                        snapshot: p.snapshot,
                        request: p.request,
                        start: p.start,
                        total: p.total,
                        stale: p.stale,
                        rows: p
                            .rows
                            .into_iter()
                            .map(|row| ffi::FuzzyRow {
                                id: row.entry.id,
                                kind: match row.entry.kind {
                                    crate::fuzzy::result::Kind::File => ffi::FuzzyKind::File,
                                    crate::fuzzy::result::Kind::Command => ffi::FuzzyKind::Command,
                                    crate::fuzzy::result::Kind::Theme => ffi::FuzzyKind::Theme,
                                },
                                title: row.entry.title,
                                path: row.entry.path.unwrap_or_default(),
                                positions: row.positions,
                            })
                            .collect(),
                    },
                    ..Default::default()
                },
                Event::FuzzyLocation(p) => ffi::Event {
                    kind: ffi::EventKind::FuzzyLocation,
                    fuzzy_location: ffi::FuzzyLocation {
                        session: p.session,
                        generation: p.generation,
                        snapshot: p.snapshot,
                        request: p.request,
                        stale: p.stale,
                        found: p.found,
                        row: p.row,
                    },
                    ..Default::default()
                },
                Event::SelfTest(id) => ffi::Event {
                    kind: ffi::EventKind::SelfTest,
                    id,
                    json: String::new(),
                    ..Default::default()
                },
                Event::TermDirty(id) => ffi::Event {
                    kind: ffi::EventKind::TermDirty,
                    id,
                    json: "{}".into(),
                    ..Default::default()
                },
                Event::TermExit { id, code } => ffi::Event {
                    kind: ffi::EventKind::TermExit,
                    id,
                    json: serde_json::json!({"code": code}).to_string(),
                    ..Default::default()
                },
                Event::Error { source, message } => ffi::Event {
                    kind: ffi::EventKind::Error,
                    id: 0,
                    json: serde_json::json!({"source": source, "message": message}).to_string(),
                    ..Default::default()
                },
            })
            .collect()
    }

    fn self_test(&self, n: u32) {
        let hub = self.hub.clone();
        std::thread::Builder::new()
            .name("self-test".into())
            .spawn(move || {
                for i in 0..u64::from(n) {
                    hub.push(Event::SelfTest(i));
                }
            })
            .expect("创建 self-test 线程失败");
    }

    fn search_start(&self, generation: u64, root: &str, opts_json: &str) {
        self.searches.start(generation, root, opts_json);
    }

    fn list_files(&self, generation: u64, root: &str, exclude_json: &str) {
        self.catalog.list(generation, root, exclude_json);
    }

    fn fuzzy_open(&self, session: u64, root: &str, exclude_json: &str) {
        self.catalog.open(session, root, exclude_json);
    }
    fn fuzzy_query(&self, session: u64, generation: u64, query: &str, entries_json: &str) {
        self.catalog.query(session, generation, query, entries_json);
    }
    fn fuzzy_close(&self, session: u64) {
        self.catalog.close(session);
    }
    fn fuzzy_rows(
        &self,
        session: u64,
        generation: u64,
        snapshot: u64,
        request: u64,
        start: u32,
        count: u32,
    ) {
        self.catalog.rows(
            crate::fuzzy::result::Page {
                session,
                generation,
                snapshot,
                request,
                start,
                total: 0,
                stale: false,
                rows: Vec::new(),
            },
            count,
        );
    }
    fn fuzzy_locate(&self, session: u64, generation: u64, snapshot: u64, request: u64, id: &str) {
        self.catalog.locate(
            crate::fuzzy::result::Location {
                session,
                generation,
                snapshot,
                request,
                stale: false,
                found: false,
                row: 0,
            },
            id,
        );
    }

    fn term_open(
        &self,
        shell: &str,
        args: &str,
        cwd: &str,
        env_json: &str,
        cols: u16,
        rows: u16,
    ) -> anyhow::Result<u64> {
        let env = serde_json::from_str(env_json)?;
        self.terminals.open(shell, args, cwd, env, cols, rows)
    }
    fn tasks_open(&self, session: u64, workspace: &str, tasks_file: &str) {
        self.tasks.open(session, workspace, tasks_file);
    }
    fn tasks_configure(&self, session: u64, python_json: &str) {
        self.tasks.configure(session, python_json);
    }
    fn tasks_list(&self, session: u64, generation: u64, file: &str) {
        self.tasks.list(session, generation, file);
    }
    fn tasks_invalidate(&self, session: u64, batch_json: &str) {
        self.tasks.invalidate(session, batch_json);
    }
    fn tasks_run(
        &self,
        session: u64,
        generation: u64,
        task_id: &str,
        file: &str,
        cols: u16,
        rows: u16,
    ) {
        self.tasks
            .run(session, generation, task_id, file, cols, rows);
    }
    fn tasks_stop(&self, session: u64, run_id: u64) {
        self.tasks.stop(session, run_id);
    }
    fn tasks_close(&self, session: u64) {
        self.tasks.close(session);
    }
    fn lsp_close_session(&self, session: u64) {
        self.lsp.send(crate::lsp::Command::CloseSession(session));
    }
    fn term_input(&self, id: u64, bytes: &[u8]) {
        self.terminals.input(id, bytes);
    }
    fn term_key(&self, id: u64, key: u32, mods: u8, text: &str) {
        self.terminals.key(id, key, mods, text);
    }
    fn git_open(&self, repo_gen: u64, workspace_root: &str) {
        self.git.open(repo_gen, workspace_root);
    }
    fn git_refresh(&self, repo_gen: u64, generation: u64, echo_check: bool) {
        self.git.refresh(repo_gen, generation, echo_check);
    }
    #[allow(clippy::too_many_arguments)] // 已确认的跨语言身份字段，不引入第二套请求序列化。
    fn git_buffer_diff(
        &self,
        repo_gen: u64,
        generation: u64,
        doc: u64,
        version: i32,
        path: &str,
        encoding: &str,
        context_gen: u64,
    ) {
        self.git.buffer_diff(crate::git::Input {
            repo: repo_gen,
            generation,
            doc,
            version,
            path: path.into(),
            encoding: encoding.into(),
            context: context_gen,
        });
    }
    fn git_stage(&self, repo_gen: u64, operation: u64, paths_json: &str, stage: bool) {
        self.git.stage(repo_gen, operation, paths_json, stage);
    }
    fn git_commit(&self, repo_gen: u64, operation: u64, message: &str) {
        self.git.commit(repo_gen, operation, message);
    }
    fn term_paste(&self, id: u64, text: &str) {
        self.terminals.paste(id, text);
    }
    fn term_scroll(&self, id: u64, lines: i32) {
        self.terminals.scroll(id, lines);
    }
    fn term_scroll_history(&self, id: u64, lines: i32) {
        self.terminals.scroll_history(id, lines);
    }
    fn term_select(&self, id: u64, kind: u8, row: i32, col: u16) {
        self.terminals.select(id, kind, row, col);
    }
    fn term_selection_text(&self, id: u64) -> String {
        self.terminals.selection_text(id)
    }
    fn term_resize(&self, id: u64, cols: u16, rows: u16) {
        self.terminals.resize(id, cols, rows);
    }
    fn term_set_palette(&self, ansi: [u32; 16], fg: u32, bg: u32) {
        self.terminals.set_palette(Palette { ansi, fg, bg });
    }
    fn term_close(&self, id: u64) {
        if !self.terminals.close_interactive(id) {
            self.tasks.close_terminal(id);
        }
    }
    fn term_frame(&self, id: u64) -> ffi::TermFrame {
        match self.terminals.frame(id) {
            Some(f) => ffi::TermFrame {
                cols: f.cols,
                rows: f.rows,
                cursor_row: f.cursor_row,
                cursor_col: f.cursor_col,
                cursor_visible: f.cursor_visible,
                display_offset: f.display_offset,
                cells: f
                    .cells
                    .into_iter()
                    .map(|c| ffi::TermCell {
                        ch: c.ch,
                        fg: c.fg,
                        bg: c.bg,
                        flags: c.flags,
                        selected: c.selected,
                    })
                    .collect(),
            },
            None => ffi::TermFrame {
                cols: 0,
                rows: 0,
                cursor_row: 0,
                cursor_col: 0,
                cursor_visible: false,
                display_offset: 0,
                cells: Vec::new(),
            },
        }
    }
}

fn jsonc_to_json(text: &str) -> anyhow::Result<String> {
    crate::jsonc::to_json(text).map_err(|error| anyhow::anyhow!("{error:#}"))
}

fn jsonc_edit_top_level(text: &str, key: &str, value_json: &str) -> anyhow::Result<String> {
    crate::jsonc::edit_top_level(text, key, value_json)
        .map_err(|error| anyhow::anyhow!("{error:#}"))
}

fn compile_theme(jsonc: &str, fallback_name: &str) -> anyhow::Result<String> {
    Ok(crate::theme::compile(jsonc, fallback_name)?.to_string())
}

fn read_text_file(path: &str) -> anyhow::Result<ffi::LoadedFile> {
    let file = crate::textio::read(path)?;
    Ok(ffi::LoadedFile {
        text: file.text,
        encoding: file.encoding,
        bom: file.bom,
        lossy: file.lossy,
        binary: file.binary,
    })
}

use crate::disk_snapshot::DiskSnapshot;
fn read_disk_snapshot(path: &str) -> anyhow::Result<Box<DiskSnapshot>> {
    crate::disk_snapshot::read(path)
        .map(Box::new)
        .map_err(|error| anyhow::anyhow!("{error:#}"))
}
use crate::textio::TextWriter;
fn text_writer_begin(path: &str, encoding: &str, bom: bool) -> anyhow::Result<Box<TextWriter>> {
    TextWriter::begin(path, encoding, bom)
        .map(Box::new)
        .map_err(|error| anyhow::anyhow!("{error:#}"))
}
fn write_text_file(path: &str, utf8: &[u8], encoding: &str, bom: bool) -> anyhow::Result<String> {
    // cxx 只传 Display 文本，在边界展开错误链，保留文件占用、权限等真实系统原因。
    crate::textio::write(path, utf8, encoding, bom).map_err(|error| anyhow::anyhow!("{error:#}"))
}

/// 日志写到 `<log_dir>/core.log`（每次启动覆盖）。日志不可用不影响编辑器运行，所以失败只放弃日志。
fn init_log(dir: &Path) {
    let file = fs::create_dir_all(dir).and_then(|_| File::create(dir.join("core.log")));
    if let Ok(file) = file {
        let _ = simplelog::WriteLogger::init(
            log::LevelFilter::Info,
            simplelog::Config::default(),
            file,
        );
    }
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("线程 {:?} panic：{info}", thread.name().unwrap_or("?"));
    }));
}
