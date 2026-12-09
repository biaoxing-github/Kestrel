//! 原生目录通知只入队；本线程合并、过滤后经 Hub 发布，不查询变更路径属性。
use crate::hub::{Event, Hub};
use anyhow::{Context, Result};
use ignore::gitignore::{Gitignore, GitignoreBuilder};
use notify::event::{ModifyKind, RenameMode};
use notify::{Config, EventKind, RecommendedWatcher, RecursiveMode, WatchPathConfig, Watcher};
use serde::Serialize;
use serde_json::json;
use std::collections::{BTreeMap, HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

const WINDOW: Duration = Duration::from_millis(50);

struct Subscription {
    generation: u64,
    root: PathBuf,
    external: Vec<PathBuf>,
    git: Vec<PathBuf>,
    excludes: Vec<String>,
}
enum Input {
    Set(Subscription),
    Raw(u64, notify::Result<notify::Event>),
    Stop,
}
struct Worker {
    tx: mpsc::Sender<Input>,
    thread: Option<JoinHandle<()>>,
}
pub struct Watches {
    worker: Mutex<Option<Worker>>,
    hub: Arc<Hub<Event>>,
}
impl Watches {
    pub fn new(hub: Arc<Hub<Event>>) -> Self {
        Self {
            worker: Mutex::new(None),
            hub,
        }
    }
    pub fn set(&self, generation: u64, root: &str, external: &str, git: &str, excludes: &str) {
        // JSON 来自门面和已验证的 Settings，不重复处理内部契约错误。
        let subscription = Subscription {
            generation,
            root: root.into(),
            external: serde_json::from_str(external).expect("外部目录数组"),
            git: serde_json::from_str(git).expect("Git 目录数组"),
            excludes: serde_json::from_str(excludes).expect("已验证的排除数组"),
        };
        let mut slot = self.worker.lock().expect("监听生命周期锁");
        let worker = slot.get_or_insert_with(|| {
            let (tx, rx) = mpsc::channel();
            let sender = tx.clone();
            let hub = self.hub.clone();
            let thread = std::thread::Builder::new()
                .name("file-events".into())
                .spawn(move || run(rx, sender, hub))
                .expect("创建监听合并线程");
            Worker {
                tx,
                thread: Some(thread),
            }
        });
        worker
            .tx
            .send(Input::Set(subscription))
            .expect("监听线程存活");
    }
}
impl Drop for Worker {
    fn drop(&mut self) {
        let _ = self.tx.send(Input::Stop);
        self.thread
            .take()
            .expect("只回收一次")
            .join()
            .expect("监听线程退出");
    }
}

// notify 的 user_data 标识实际目录订阅，不用当前全局代号给排队旧事件重新贴标签。
struct Registration {
    token: u64,
    mode: RecursiveMode,
}
struct Native {
    watcher: RecommendedWatcher,
    epochs: Arc<Mutex<HashMap<u64, u64>>>,
    paths: BTreeMap<PathBuf, Registration>,
    next: u64,
}
impl Native {
    fn new(tx: mpsc::Sender<Input>) -> Result<Self> {
        let epochs = Arc::new(Mutex::new(HashMap::new()));
        let callback_epochs = epochs.clone();
        let watcher = RecommendedWatcher::new(
            move |event: notify::Result<notify::Event>| {
                let token = match &event {
                    Ok(event) => event.attrs.user_data(),
                    Err(error) => error.user_data(),
                };
                // 换订阅与回调取代号互斥；已入队 Raw 永远保留产生时的代号。
                let epochs = callback_epochs.lock().expect("订阅代号锁");
                if let Some(generation) = token.and_then(|token| epochs.get(&token)).copied() {
                    let _ = tx.send(Input::Raw(generation, event));
                }
            },
            Config::default().with_windows_extended_information(true),
        )?;
        Ok(Self {
            watcher,
            epochs,
            paths: BTreeMap::new(),
            next: 1,
        })
    }
    fn set(&mut self, s: &Subscription) -> Result<()> {
        let mut desired = BTreeMap::new();
        if !s.root.as_os_str().is_empty() {
            desired.insert(s.root.clone(), RecursiveMode::Recursive);
        }
        for path in &s.git {
            desired.insert(path.clone(), RecursiveMode::Recursive);
        }
        for path in &s.external {
            desired
                .entry(path.clone())
                .or_insert(RecursiveMode::NonRecursive);
        }
        // 已被递归祖先覆盖的目录不再开句柄，linked worktree/commonDir 也共享覆盖。
        let recursive: Vec<_> = desired
            .iter()
            .filter(|(_, mode)| **mode == RecursiveMode::Recursive)
            .map(|(p, _)| p.clone())
            .collect();
        desired.retain(|path, _| {
            !recursive
                .iter()
                .any(|parent| path != parent && path.starts_with(parent))
        });
        let removed: Vec<_> = self
            .paths
            .iter()
            .filter(|(p, r)| desired.get(*p) != Some(&r.mode))
            .map(|(p, _)| p.clone())
            .collect();
        for path in removed {
            let old = self.paths.remove(&path).expect("存在的订阅");
            self.epochs.lock().expect("订阅代号锁").remove(&old.token);
            // Windows 在根被删除时会自行移除订阅；此处只回收已失效的登记。
            if let Err(error) = self.watcher.unwatch(&path)
                && !matches!(error.kind, notify::ErrorKind::WatchNotFound)
            {
                return Err(error.into());
            }
        }
        {
            let mut epochs = self.epochs.lock().expect("订阅代号锁");
            for r in self.paths.values() {
                epochs.insert(r.token, s.generation);
            }
        }
        for (path, mode) in desired {
            if self.paths.contains_key(&path) {
                continue;
            }
            let token = self.next;
            self.next += 1;
            self.epochs
                .lock()
                .expect("订阅代号锁")
                .insert(token, s.generation);
            self.watcher
                .watch_with(&path, WatchPathConfig::new(mode).with_user_data(token))
                .with_context(|| format!("监听 {}", path.display()))?;
            self.paths.insert(path, Registration { token, mode });
        }
        Ok(())
    }
}

struct Rules {
    root: PathBuf,
    files: Gitignore,
    ignores: BTreeMap<PathBuf, Gitignore>,
}
impl Rules {
    fn new(s: &Subscription) -> Result<Self> {
        let mut builder = GitignoreBuilder::new(&s.root);
        for pattern in &s.excludes {
            builder.add_line(None, pattern)?;
        }
        let mut rules = Self {
            root: s.root.clone(),
            files: builder.build()?,
            ignores: BTreeMap::new(),
        };
        if !s.root.as_os_str().is_empty() {
            // 只在建立规则快照时遍历；变更回调不探测文件类型。
            for entry in ignore::WalkBuilder::new(&s.root)
                .hidden(false)
                .filter_entry(|e| e.file_name() != ".git")
                .build()
            {
                let entry = entry?;
                if entry.file_name() == ".gitignore" {
                    rules.read(entry.path())?;
                }
            }
        }
        Ok(rules)
    }
    fn read(&mut self, path: &Path) -> Result<()> {
        let text = match std::fs::read_to_string(path) {
            Ok(text) => text,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
                self.ignores.remove(path);
                return Ok(());
            }
            Err(e) => return Err(e).with_context(|| format!("读取规则 {}", path.display())),
        };
        let mut builder = GitignoreBuilder::new(path.parent().expect("规则有父目录"));
        for line in text.lines() {
            builder.add_line(Some(path.into()), line)?;
        }
        self.ignores.insert(path.into(), builder.build()?);
        Ok(())
    }
    fn changed(&mut self, change: &Change) -> Result<()> {
        let path = Path::new(&change.path);
        if path.file_name().is_some_and(|name| name == ".gitignore") {
            self.read(path)?;
        }
        if !change.old_path.is_empty() {
            let old = Path::new(&change.old_path);
            let moved: Vec<_> = self
                .ignores
                .keys()
                .filter(|p| p.starts_with(old))
                .cloned()
                .collect();
            for file in moved {
                self.ignores.remove(&file);
                let destination = path.join(file.strip_prefix(old).expect("后代规则"));
                if destination
                    .file_name()
                    .is_some_and(|name| name == ".gitignore")
                {
                    self.read(&destination)?;
                }
            }
        }
        if change.kind == "remove" {
            self.ignores.retain(|p, _| !p.starts_with(path));
        }
        Ok(())
    }
    fn ignored(&self, path: &Path) -> bool {
        if self.root.as_os_str().is_empty() || !path.starts_with(&self.root) {
            return false;
        }
        if self
            .files
            .matched_path_or_any_parents(path, false)
            .is_ignore()
        {
            return true;
        }
        // 子目录规则优先；白名单阻止继续采用祖先规则。
        for directory in path.parent().expect("绝对变更路径有父目录").ancestors() {
            if let Some(rules) = self.ignores.get(&directory.join(".gitignore")) {
                let matched = rules.matched_path_or_any_parents(path, false);
                if !matched.is_none() {
                    return matched.is_ignore();
                }
            }
            if directory == self.root {
                break;
            }
        }
        false
    }
}
#[derive(Clone, Serialize)]
#[serde(rename_all = "camelCase")]
struct Change {
    kind: &'static str,
    path: String,
    old_path: String,
    ignored: bool,
}
fn normalized(path: &Path) -> String {
    path.to_string_lossy().replace('\\', "/")
}
fn changes(event: notify::Event) -> Vec<Change> {
    let kind = match event.kind {
        EventKind::Create(_) | EventKind::Modify(ModifyKind::Name(RenameMode::To)) => "create",
        EventKind::Remove(_) | EventKind::Modify(ModifyKind::Name(RenameMode::From)) => "remove",
        EventKind::Modify(ModifyKind::Name(RenameMode::Both)) => "rename",
        EventKind::Modify(_) => "modify",
        _ => return vec![],
    };
    if kind == "rename" {
        return vec![Change {
            kind,
            old_path: normalized(&event.paths[0]),
            path: normalized(&event.paths[1]),
            ignored: false,
        }];
    }
    event
        .paths
        .iter()
        .map(|p| Change {
            kind,
            path: normalized(p),
            old_path: String::new(),
            ignored: false,
        })
        .collect()
}
fn retained(path: &Path, git_dirs: &[PathBuf]) -> bool {
    if let Some(dir) = git_dirs
        .iter()
        .filter(|dir| path.starts_with(dir))
        .max_by_key(|dir| dir.components().count())
    {
        let relative = path.strip_prefix(dir).expect("已匹配 Git 目录前缀");
        let parts: Vec<_> = relative.iter().collect();
        return (parts.len() == 1
            && ["HEAD", "index", "packed-refs"]
                .iter()
                .any(|n| parts[0] == *n))
            || (parts.first().is_some_and(|p| *p == "refs")
                && !relative.to_string_lossy().ends_with(".lock"));
    }
    !path.iter().any(|part| part == ".git")
}
#[derive(Default)]
struct Batch {
    changes: Vec<Change>,
    modified: HashSet<String>,
    rescan: bool,
    message: String,
    deadline: Option<Instant>,
}
impl Batch {
    fn add(&mut self, change: Change) {
        self.deadline.get_or_insert_with(|| Instant::now() + WINDOW);
        // 只合并重复 modify；目录连续 rename 必须保留原生次序。
        if change.kind == "modify" && !self.modified.insert(change.path.clone()) {
            return;
        }
        if change.kind != "modify" {
            self.modified.remove(&change.path);
        }
        self.changes.push(change);
    }
    fn rescan(&mut self, message: &str) {
        self.rescan = true;
        self.message = message.into();
        self.deadline.get_or_insert_with(|| Instant::now() + WINDOW);
    }
}
fn report(hub: &Hub<Event>, error: impl std::fmt::Display) {
    hub.push(Event::Error {
        source: "watch".into(),
        message: error.to_string(),
    });
}
fn run(rx: mpsc::Receiver<Input>, tx: mpsc::Sender<Input>, hub: Arc<Hub<Event>>) {
    let mut native = match Native::new(tx) {
        Ok(n) => n,
        Err(e) => {
            report(&hub, e);
            return;
        }
    };
    let mut current: Option<(Subscription, Rules)> = None;
    let mut batch = Batch::default();
    let mut seq = 0;
    loop {
        // 先判断截止时间；即使输入队列始终非空也每 50 ms 发布一次。
        if batch
            .deadline
            .is_some_and(|deadline| Instant::now() >= deadline)
        {
            seq += 1;
            let generation = current.as_ref().expect("已有订阅").0.generation;
            hub.push(Event::FileChanges(generation, json!({"seq": seq, "changes": batch.changes, "rescan": batch.rescan, "message": batch.message})));
            batch = Batch::default();
        }
        let input = if let Some(deadline) = batch.deadline {
            rx.recv_timeout(deadline.saturating_duration_since(Instant::now()))
        } else {
            rx.recv().map_err(|_| mpsc::RecvTimeoutError::Disconnected)
        };
        match input {
            Ok(Input::Stop) | Err(mpsc::RecvTimeoutError::Disconnected) => break,
            Err(mpsc::RecvTimeoutError::Timeout) => continue,
            Ok(Input::Set(s)) => {
                batch = Batch::default();
                seq = 0;
                // 外部标签、Git ready 只改变订阅，不重复遍历同一工作区的规则快照。
                let rules = match current.take() {
                    Some((previous, rules))
                        if previous.root == s.root && previous.excludes == s.excludes =>
                    {
                        Ok(rules)
                    }
                    _ => Rules::new(&s),
                };
                match rules.and_then(|rules| {
                    native.set(&s)?;
                    Ok(rules)
                }) {
                    Ok(rules) => {
                        let active = !s.root.as_os_str().is_empty()
                            || !s.external.is_empty()
                            || !s.git.is_empty();
                        current = Some((s, rules));
                        // 异步建立订阅前可能已有磁盘变化，消费者必须核对一次快照。
                        if active {
                            batch.rescan("监听集合已更新，重新核对当前快照");
                        }
                    }
                    Err(e) => {
                        current = None;
                        report(&hub, e);
                    }
                }
            }
            Ok(Input::Raw(generation, raw)) => {
                let Some((s, rules)) = current.as_mut().filter(|(s, _)| s.generation == generation)
                else {
                    continue;
                };
                match raw {
                    Err(e) => report(&hub, e),
                    Ok(event) => {
                        if event.need_rescan() {
                            match Rules::new(s) {
                                Ok(snapshot) => *rules = snapshot,
                                Err(e) => report(&hub, e),
                            }
                            batch.rescan("原生通知缓冲溢出，需要重新核对快照");
                        }
                        for mut change in changes(event) {
                            if let Err(e) = rules.changed(&change) {
                                report(&hub, e);
                            }
                            if !retained(Path::new(&change.path), &s.git)
                                && (change.old_path.is_empty()
                                    || !retained(Path::new(&change.old_path), &s.git))
                            {
                                continue;
                            }
                            change.ignored = rules.ignored(Path::new(&change.path));
                            if !change.old_path.is_empty() {
                                change.ignored &= rules.ignored(Path::new(&change.old_path));
                            }
                            batch.add(change);
                        }
                    }
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn merge_filter_and_rename_contract() {
        let root = std::env::temp_dir().join("kestrel-watch-rules");
        let mut builder = GitignoreBuilder::new(&root);
        builder.add_line(None, "build/").unwrap();
        let mut rules = Rules {
            root: root.clone(),
            files: builder.build().unwrap(),
            ignores: BTreeMap::new(),
        };
        let mut ignore = GitignoreBuilder::new(&root);
        ignore.add_line(None, "*.pyc").unwrap();
        rules
            .ignores
            .insert(root.join(".gitignore"), ignore.build().unwrap());
        for (path, ignored) in [
            ("build/out/a.o", true),
            ("sub/a.pyc", true),
            ("src/main.rs", false),
        ] {
            assert_eq!(rules.ignored(&root.join(path)), ignored, "{path}");
        }
        let git = root.join(".git");
        let linked = git.join("worktrees/test");
        for (path, keep) in [
            ("HEAD", true),
            ("index", true),
            ("refs/heads/main", true),
            ("refs/heads/main.lock", false),
            ("objects/ab/cd", false),
            ("logs/HEAD", false),
            ("worktrees/test/HEAD", true),
        ] {
            assert_eq!(
                retained(&git.join(path), &[git.clone(), linked.clone()]),
                keep,
                "{path}"
            );
        }
        let old = root.join("old");
        let new = root.join("new");
        let paired = changes(
            notify::Event::new(EventKind::Modify(ModifyKind::Name(RenameMode::Both)))
                .add_path(old.clone())
                .add_path(new.clone()),
        );
        assert_eq!(
            (&paired[0].kind, &paired[0].old_path, &paired[0].path),
            (&"rename", &normalized(&old), &normalized(&new))
        );
        for (mode, expected) in [(RenameMode::From, "remove"), (RenameMode::To, "create")] {
            let unpaired = changes(
                notify::Event::new(EventKind::Modify(ModifyKind::Name(mode))).add_path(old.clone()),
            );
            assert_eq!(unpaired[0].kind, expected);
            assert!(unpaired[0].old_path.is_empty());
        }
        let mut batch = Batch::default();
        batch.add(Change {
            kind: "modify",
            path: normalized(&new),
            old_path: String::new(),
            ignored: false,
        });
        let deadline = batch.deadline;
        batch.add(Change {
            kind: "modify",
            path: normalized(&new),
            old_path: String::new(),
            ignored: false,
        });
        assert_eq!(batch.changes.len(), 1);
        assert_eq!(batch.deadline, deadline);
        batch.rescan("overflow");
        assert!(batch.rescan);
    }
}
