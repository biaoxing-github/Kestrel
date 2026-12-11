//! 任务发现按需启动一个串行队列；进程/PTY/Job 只归 Terminals 所有。
pub(crate) mod cmake;
pub mod config;
mod discover;
mod java;
mod windows_command;

use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{
    Arc, Mutex,
    atomic::{AtomicU64, Ordering},
    mpsc,
};
use std::thread::JoinHandle;

use crate::hub::{Event, Hub};
use crate::term::Terminals;
use config::Task;
use serde::Deserialize;
use serde_json::{Value, json};

/// 用户选择时看到的执行参数；实际启动只使用工作线程刚识别出的 Task。
#[derive(Deserialize)]
pub struct RunSelection {
    pub id: String,
    command: Vec<String>,
    cwd: String,
    env: HashMap<String, String>,
}

impl RunSelection {
    fn matches(&self, task: &Task) -> bool {
        self.command == task.command && self.cwd == task.cwd && self.env == task.env
    }
}

struct Shared {
    session: u64,
    workspace: PathBuf,
    tasks_file: PathBuf,
    python: Value,
    generation: u64,
    file: String,
    delivered: Vec<Task>,
}

enum Command {
    Reset,
    Invalidate(Value),
    List {
        session: u64,
        generation: u64,
        file: String,
        ticket: u64,
    },
    Run {
        session: u64,
        generation: u64,
        task_id: String,
        file: String,
        cells: (u16, u16),
        selection: Option<RunSelection>,
    },
    Stop {
        session: u64,
        run_id: u64,
    },
    Exited {
        terminal: u64,
        code: Option<i32>,
        stopped: bool,
    },
    CloseTerminal(u64),
    Close(u64),
    Shutdown,
}

struct Worker {
    sender: mpsc::Sender<Command>,
    thread: JoinHandle<()>,
}

pub struct Tasks {
    shared: Arc<Mutex<Shared>>,
    ticket: Arc<AtomicU64>,
    worker: Mutex<Option<Worker>>,
    terminals: Arc<Terminals>,
    hub: Arc<Hub<Event>>,
}

impl Tasks {
    pub fn new(hub: Arc<Hub<Event>>, terminals: Arc<Terminals>) -> Self {
        Self {
            shared: Arc::new(Mutex::new(Shared {
                session: 0,
                workspace: PathBuf::new(),
                tasks_file: PathBuf::new(),
                python: json!({"roots":[],"pythonPath":""}),
                generation: 0,
                file: String::new(),
                delivered: Vec::new(),
            })),
            ticket: Arc::new(AtomicU64::new(0)),
            worker: Mutex::new(None),
            terminals,
            hub,
        }
    }
    /// 启动与空闲只登记资源；不创建线程、读文件或启动 metadata。
    pub fn open(&self, session: u64, workspace: &str, tasks_file: &str) {
        self.ticket.fetch_add(1, Ordering::AcqRel);
        let mut state = self.shared.lock().expect("任务状态锁");
        state.session = session;
        state.workspace = workspace.into();
        state.tasks_file = tasks_file.into();
        state.generation = 0;
        state.delivered.clear();
        drop(state);
        self.send_existing(Command::Reset);
    }
    pub fn configure(&self, session: u64, python_json: &str) {
        let python: Value = serde_json::from_str(python_json).expect("设置由门面校验");
        let mut state = self.shared.lock().expect("任务状态锁");
        if state.session != session || state.python == python {
            return;
        }
        state.python = python;
        state.delivered.clear();
        drop(state);
        self.ticket.fetch_add(1, Ordering::AcqRel);
        self.send_existing(Command::Invalidate(json!({"rescan":true})));
    }
    pub fn list(&self, session: u64, generation: u64, file: &str) {
        let mut state = self.shared.lock().expect("任务状态锁");
        if state.session != session {
            return;
        }
        state.generation = generation;
        state.file = file.into();
        state.delivered.clear();
        let ticket = self.ticket.fetch_add(1, Ordering::AcqRel) + 1;
        drop(state);
        self.sender()
            .send(Command::List {
                session,
                generation,
                file: file.into(),
                ticket,
            })
            .expect("任务线程存活");
    }
    pub fn invalidate(&self, session: u64, batch_json: &str) {
        if self.shared.lock().expect("任务状态锁").session != session {
            return;
        }
        let batch = serde_json::from_str(batch_json).expect("FileEvents 提供 JSON");
        self.send_existing(Command::Invalidate(batch));
    }
    pub fn run(
        &self,
        session: u64,
        generation: u64,
        task_id: &str,
        file: &str,
        cols: u16,
        rows: u16,
    ) {
        self.sender()
            .send(Command::Run {
                session,
                generation,
                task_id: task_id.into(),
                file: file.into(),
                cells: (cols, rows),
                selection: None,
            })
            .expect("任务线程存活");
    }

    /// Rust 门面在保存后请求复核并执行。同一个 worker 消息完成两步，文件监听不能清空中间快照。
    pub fn run_selected(
        &self,
        session: u64,
        generation: u64,
        file: &str,
        selection: RunSelection,
        cells: (u16, u16),
    ) {
        self.sender()
            .send(Command::Run {
                session,
                generation,
                task_id: selection.id.clone(),
                file: file.into(),
                cells,
                selection: Some(selection),
            })
            .expect("任务线程存活");
    }
    pub fn stop(&self, session: u64, run_id: u64) {
        self.send_existing(Command::Stop { session, run_id });
    }
    /// 界面只投递关闭请求；任务线程回收任务进程树和对应PTY。
    pub fn close_terminal(&self, terminal: u64) {
        self.sender()
            .send(Command::CloseTerminal(terminal))
            .expect("任务线程存活");
    }
    pub fn close(&self, session: u64) {
        let mut state = self.shared.lock().expect("任务状态锁");
        if state.session == session {
            state.session = 0;
            state.delivered.clear();
            self.ticket.fetch_add(1, Ordering::AcqRel);
        }
        drop(state);
        if let Some(worker) = &*self.worker.lock().expect("任务线程锁") {
            worker
                .sender
                .send(Command::Close(session))
                .expect("任务线程存活");
        } else {
            self.hub.push(Event::TasksClosed(session));
        }
    }
    fn send_existing(&self, command: Command) {
        if let Some(worker) = &*self.worker.lock().expect("任务线程锁") {
            worker.sender.send(command).expect("任务线程存活");
        }
    }
    fn sender(&self) -> mpsc::Sender<Command> {
        let mut worker = self.worker.lock().expect("任务线程锁");
        let worker = worker.get_or_insert_with(|| {
            let (sender, receiver) = mpsc::channel();
            let shared = self.shared.clone();
            let ticket = self.ticket.clone();
            let hub = self.hub.clone();
            let terminals = self.terminals.clone();
            let tx = sender.clone();
            let thread = std::thread::Builder::new()
                .name("tasks".into())
                .spawn(move || worker_loop(receiver, tx, shared, ticket, terminals, hub))
                .expect("创建任务线程");
            Worker { sender, thread }
        });
        worker.sender.clone()
    }
}

impl Drop for Tasks {
    fn drop(&mut self) {
        self.ticket.fetch_add(1, Ordering::AcqRel);
        if let Some(worker) = self.worker.get_mut().expect("任务线程锁").take() {
            let _ = worker.sender.send(Command::Shutdown);
            if worker.thread.join().is_err() {
                log::error!("任务线程异常退出");
            }
        }
    }
}

struct Run {
    session: u64,
    generation: u64,
    id: u64,
    task: Task,
    terminal: Option<u64>,
    active: bool,
}
impl Run {
    fn publish(&self, hub: &Hub<Event>, state: &str, code: Option<i32>, message: &str) {
        if state == "failed" {
            log::warn!("任务 {}：{message}", self.task.label);
        }
        let mut value = json!({"gen":self.generation.to_string(), "runId":self.id.to_string(),
            "taskId":self.task.id, "label":self.task.label, "state":state,
            "terminalId":self.terminal.map(|id| id.to_string()), "command":self.task.command,
            "cwd":self.task.cwd, "exitCode":code, "message":message});
        if let Some(context) = &self.task.cmake
            && matches!(state, "exited" | "failed" | "stopped")
        {
            let mut context = serde_json::to_value(context).expect("配置上下文可序列化");
            context["valid"] = json!(state == "exited" && code == Some(0));
            value["cmakeContext"] = context;
        }
        hub.push(Event::TaskState(self.session, value));
    }
    fn stop(&mut self, terminals: &Terminals, hub: &Hub<Event>) -> anyhow::Result<()> {
        if self.active {
            self.publish(hub, "stopping", None, "");
            if let Some(id) = self.terminal {
                terminals.stop(id)?;
            }
            self.active = false;
            self.publish(hub, "stopped", None, "");
        }
        Ok(())
    }
}

fn worker_loop(
    receiver: mpsc::Receiver<Command>,
    sender: mpsc::Sender<Command>,
    shared: Arc<Mutex<Shared>>,
    ticket: Arc<AtomicU64>,
    terminals: Arc<Terminals>,
    hub: Arc<Hub<Event>>,
) {
    let mut cache = discover::Cache::default();
    let mut runs: HashMap<u64, Run> = HashMap::new();
    let mut next_run = 0;
    while let Ok(command) = receiver.recv() {
        match command {
            Command::Shutdown => {
                for run in runs.values_mut() {
                    if let Err(e) = run.stop(&terminals, &hub) {
                        log::warn!("退出任务：{e:#}");
                    }
                }
                break;
            }
            Command::Reset | Command::Close(_) => {
                let session = match command {
                    Command::Close(s) => Some(s),
                    _ => None,
                };
                for run in runs
                    .values_mut()
                    .filter(|r| session.is_none_or(|s| s == r.session))
                {
                    if let Err(e) = run.stop(&terminals, &hub) {
                        run.publish(&hub, "failed", None, &format!("{e:#}"));
                    }
                    if let Some(id) = run.terminal {
                        terminals.close(id);
                    }
                }
                runs.retain(|_, r| session.is_some_and(|s| s != r.session));
                cache = discover::Cache::default();
                if let Some(session) = session {
                    hub.push(Event::TasksClosed(session));
                }
            }
            Command::CloseTerminal(terminal) => {
                if let Some(run_id) = runs
                    .iter()
                    .find(|(_, run)| run.terminal == Some(terminal))
                    .map(|(id, _)| *id)
                {
                    let run = runs.get_mut(&run_id).expect("已找到任务运行");
                    if let Err(error) = run.stop(&terminals, &hub) {
                        run.publish(&hub, "failed", None, &format!("{error:#}"));
                    }
                    terminals.close(terminal);
                    runs.remove(&run_id);
                } else {
                    terminals.close(terminal);
                }
            }
            Command::Invalidate(batch) => {
                if cache.invalidate(&batch) {
                    shared.lock().expect("任务状态锁").delivered.clear();
                }
            }
            Command::List {
                session,
                generation,
                file,
                ticket: expected,
            } => {
                if ticket.load(Ordering::Acquire) != expected {
                    continue;
                }
                let (root, tasks_file, python) = {
                    let state = shared.lock().expect("任务状态锁");
                    if state.session != session || state.generation != generation {
                        continue;
                    }
                    (
                        state.workspace.clone(),
                        state.tasks_file.clone(),
                        state.python.clone(),
                    )
                };
                let mut tools = discover::SystemTools {
                    ticket: ticket.clone(),
                    expected,
                };
                let (items, errors) = discover::discover(
                    &mut cache,
                    &mut tools,
                    &root,
                    &tasks_file,
                    &PathBuf::from(&file),
                    &python,
                );
                let mut state = shared.lock().expect("任务状态锁");
                if state.session != session
                    || state.generation != generation
                    || ticket.load(Ordering::Acquire) != expected
                {
                    continue;
                }
                state.delivered = items.clone();
                hub.push(Event::TasksList(session, json!({"gen":generation.to_string(),"workspace":config::path_text(&root),"file":file,"items":items,"errors":errors})));
            }
            Command::Run {
                session,
                generation,
                task_id,
                file,
                cells,
                selection,
            } => {
                let task = if let Some(selection) = selection {
                    let expected = ticket.load(Ordering::Acquire);
                    let (root, tasks_file, python) = {
                        let state = shared.lock().expect("任务状态锁");
                        if state.session != session
                            || state.generation != generation
                            || state.file != file
                        {
                            continue;
                        }
                        (
                            state.workspace.clone(),
                            state.tasks_file.clone(),
                            state.python.clone(),
                        )
                    };
                    let mut tools = discover::SystemTools {
                        ticket: ticket.clone(),
                        expected,
                    };
                    // 即使文件通知还在去抖，也按磁盘上的任务配置再次确认用户选中的命令。
                    cache.invalidate(&json!({"changes":[{"path":config::path_text(&tasks_file)}]}));
                    let (items, errors) = discover::discover(
                        &mut cache,
                        &mut tools,
                        &root,
                        &tasks_file,
                        &PathBuf::from(&file),
                        &python,
                    );
                    let state = shared.lock().expect("任务状态锁");
                    if state.session != session
                        || state.generation != generation
                        || ticket.load(Ordering::Acquire) != expected
                    {
                        continue;
                    }
                    let task = items.iter().find(|task| task.id == task_id);
                    let message = match task {
                        None => Some("任务已删除或改名，请重新选择"),
                        Some(task) if !task.enabled => Some(task.reason.as_str()),
                        Some(task) if !selection.matches(task) => {
                            Some("任务命令已变化，请确认新列表后重新选择")
                        }
                        Some(_) => None,
                    };
                    if let Some(message) = message {
                        hub.push(Event::TasksList(session, json!({
                            "gen":generation.to_string(),"workspace":config::path_text(&root),"file":file,
                            "items":items,"errors":errors,"runError":message
                        })));
                        continue;
                    }
                    task.cloned()
                } else {
                    let state = shared.lock().expect("任务状态锁");
                    if state.session != session {
                        continue;
                    }
                    (state.generation == generation && state.file == file)
                        .then(|| {
                            state
                                .delivered
                                .iter()
                                .find(|task| task.id == task_id)
                                .cloned()
                        })
                        .flatten()
                };
                let Some(task) = task else {
                    // 同样带session/gen交付，切工作区后不能弹出旧请求的全局错误。
                    let state = shared.lock().expect("任务状态锁");
                    hub.push(Event::TasksList(session, json!({"gen":generation.to_string(),
                        "workspace":config::path_text(&state.workspace),"file":file,"items":[],
                        "errors":[{"path":config::path_text(&state.tasks_file),"field":task_id,"message":"任务列表已失效，请重新选择"}]})));
                    continue;
                };
                if task.cmake.is_some() {
                    // 配置失败/停止也会改变构建目录；下一次发现必须重新核对而非复用旧列表。
                    cache = discover::Cache::default();
                }
                let old = runs
                    .values()
                    .find(|run| run.session == session && run.task.id == task_id)
                    .map(|r| r.id);
                if let Some(id) = old {
                    let run = runs.get_mut(&id).expect("已查到任务");
                    if let Err(e) = run.stop(&terminals, &hub) {
                        run.publish(&hub, "failed", None, &format!("{e:#}"));
                        continue;
                    }
                    if let Some(terminal) = run.terminal {
                        terminals.close(terminal);
                    }
                    runs.remove(&id);
                }
                next_run += 1;
                let mut run = Run {
                    session,
                    generation,
                    id: next_run,
                    task,
                    terminal: None,
                    active: false,
                };
                run.publish(&hub, "starting", None, "");
                let result = (|| -> anyhow::Result<u64> {
                    anyhow::ensure!(run.task.enabled, "{}", run.task.reason);
                    let cwd = PathBuf::from(&run.task.cwd);
                    anyhow::ensure!(cwd.is_dir(), "任务 cwd 不是现存目录：{}", cwd.display());
                    let program = discover::find_program(&run.task.command[0], &cwd, &run.task.env)
                        .with_context(|| format!("找不到程序 {}", run.task.command[0]))?;
                    run.task.command[0] = config::path_text(&program);
                    let tx = sender.clone();
                    terminals.open_task(
                        &run.task.command,
                        &run.task.cwd,
                        run.task.env.clone(),
                        cells,
                        run.task.batch,
                        Arc::new(move |terminal, code, stopped| {
                            let _ = tx.send(Command::Exited {
                                terminal,
                                code,
                                stopped,
                            });
                        }),
                    )
                })();
                match result {
                    Ok(id) => {
                        run.terminal = Some(id);
                        run.active = true;
                        run.publish(&hub, "running", None, "");
                        runs.insert(run.id, run);
                    }
                    Err(e) => run.publish(&hub, "failed", None, &format!("{e:#}")),
                }
            }
            Command::Stop { session, run_id } => {
                if let Some(run) = runs.get_mut(&run_id).filter(|r| r.session == session)
                    && let Err(e) = run.stop(&terminals, &hub)
                {
                    run.publish(&hub, "failed", None, &format!("{e:#}"));
                }
            }
            Command::Exited {
                terminal,
                code,
                stopped,
            } => {
                if let Some(run) = runs
                    .values_mut()
                    .find(|r| r.terminal == Some(terminal) && r.active)
                {
                    match terminals.finish_task(terminal) {
                        Ok(()) => {
                            run.active = false;
                            if let Some(context) = &run.task.cmake {
                                cache = discover::Cache::default();
                                if !stopped
                                    && code == Some(0)
                                    && let Err(error) = cmake::validate(context)
                                {
                                    run.publish(
                                        &hub,
                                        "failed",
                                        code,
                                        &format!("配置结果核对失败：{error:#}"),
                                    );
                                    continue;
                                }
                            }
                            run.publish(&hub, if stopped { "stopped" } else { "exited" }, code, "");
                        }
                        Err(e) => run.publish(&hub, "failed", None, &format!("{e:#}")),
                    }
                }
            }
        }
    }
}

use anyhow::Context;
