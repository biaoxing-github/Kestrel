//! 文件清单与面板匹配共用一个可让出的后台线程，全文搜索不在此队列。
use std::path::PathBuf;
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use crate::hub::{Event, Hub};
use crate::search::{BATCH, INTERVAL, Options, walker};

use super::batch::Batch;
use super::result::{Entry, Location, Page, Snapshot, SnapshotInfo};

/// 门面入队时即更新身份，让正在匹配的旧任务在下一片停止。
#[derive(Default)]
struct Latest {
    session: u64,
    generation: u64,
    snapshot: u64,
    listing: u64,
}

enum Command {
    Open(u64, String, String),
    Query(u64, u64, String, String),
    Close(u64),
    List(u64, String, String),
    Rows(Page, u32),
    Locate(Location, String),
    Stop,
}

struct Job {
    sender: mpsc::Sender<Command>,
    thread: JoinHandle<()>,
}

pub(crate) struct Catalog {
    hub: Arc<Hub<Event>>,
    latest: Arc<Mutex<Latest>>,
    job: Mutex<Option<Job>>,
}

impl Catalog {
    pub fn new(hub: Arc<Hub<Event>>) -> Self {
        Self {
            hub,
            latest: Arc::new(Mutex::new(Latest::default())),
            job: Mutex::new(None),
        }
    }

    fn send(&self, command: Command) {
        let mut job = self.job.lock().expect("文件清单线程锁中毒");
        let job = job.get_or_insert_with(|| {
            let (sender, receiver) = mpsc::channel();
            let hub = self.hub.clone();
            let latest = self.latest.clone();
            let thread = std::thread::Builder::new()
                .name("file-catalog".into())
                .spawn(move || Worker::new(hub, latest).run(receiver))
                .expect("创建文件清单/匹配线程失败");
            Job { sender, thread }
        });
        job.sender.send(command).expect("文件清单线程仍在运行");
    }

    pub fn open(&self, session: u64, root: &str, excludes: &str) {
        {
            let mut latest = self.latest.lock().expect("模糊查询代号锁中毒");
            latest.session = session;
            latest.generation = 0;
            latest.snapshot = 0;
        }
        self.send(Command::Open(session, root.into(), excludes.into()));
    }

    pub fn query(&self, session: u64, generation: u64, query: &str, entries: &str) {
        {
            let mut latest = self.latest.lock().expect("模糊查询代号锁中毒");
            if latest.session != session {
                return;
            }
            latest.generation = generation;
            latest.snapshot = 0;
        }
        self.send(Command::Query(
            session,
            generation,
            query.into(),
            entries.into(),
        ));
    }

    pub fn close(&self, session: u64) {
        {
            let mut latest = self.latest.lock().expect("模糊查询代号锁中毒");
            if latest.session == session {
                latest.session = 0;
                latest.generation = 0;
                latest.snapshot = 0;
            }
        }
        self.send(Command::Close(session));
    }

    /// 出队先核对身份，旧会话/查询不再交付给Qt。
    pub fn is_current(&self, session: u64, generation: u64) -> bool {
        let latest = self.latest.lock().expect("模糊查询代号锁中毒");
        latest.session == session && latest.generation == generation
    }

    pub fn is_snapshot_current(&self, session: u64, generation: u64, snapshot: u64) -> bool {
        let latest = self.latest.lock().expect("模糊查询代号锁中毒");
        latest.session == session && latest.generation == generation && latest.snapshot == snapshot
    }

    pub fn rows(&self, page: Page, count: u32) {
        self.send(Command::Rows(page, count));
    }
    pub fn locate(&self, location: Location, id: &str) {
        self.send(Command::Locate(location, id.into()));
    }

    pub fn list(&self, generation: u64, root: &str, excludes: &str) {
        self.latest.lock().expect("模糊查询代号锁中毒").listing = generation;
        self.send(Command::List(generation, root.into(), excludes.into()));
    }
}

impl Drop for Catalog {
    fn drop(&mut self) {
        *self.latest.lock().expect("模糊查询代号锁中毒") = Latest::default();
        if let Some(job) = self.job.get_mut().expect("文件清单线程锁中毒").take() {
            job.sender
                .send(Command::Stop)
                .expect("文件清单线程仍在运行");
            job.thread.join().expect("文件清单线程异常退出");
        }
    }
}

/// 保留WalkBuilder的所有忽略规则；只改变推进方式，不读取文件正文。
struct Scan {
    root: PathBuf,
    walk: Option<ignore::Walk>,
    error: Option<String>,
}

impl Scan {
    fn new(root: &str, options: &str) -> Self {
        let root = PathBuf::from(root);
        let result = serde_json::from_str::<Options>(options)
            .map_err(anyhow::Error::from)
            .and_then(|opts| walker(&root, &opts))
            .map(|walk| walk.build());
        match result {
            Ok(walk) => Self {
                root,
                walk: Some(walk),
                error: None,
            },
            Err(error) => Self {
                root,
                walk: None,
                error: Some(format!("{error:#}")),
            },
        }
    }

    fn empty() -> Self {
        Self {
            root: PathBuf::new(),
            walk: None,
            error: None,
        }
    }
    fn done(&self) -> bool {
        self.walk.is_none()
    }

    fn advance(&mut self, limit: usize) -> Vec<(String, String)> {
        let started = Instant::now();
        let mut paths = Vec::new();
        for _ in 0..limit {
            let Some(walk) = self.walk.as_mut() else {
                break;
            };
            match walk.next() {
                None => {
                    self.walk = None;
                    break;
                }
                Some(Err(error)) => {
                    if self.error.is_none() {
                        self.error = Some(error.to_string());
                    }
                }
                Some(Ok(entry)) if entry.file_type().is_some_and(|t| t.is_file()) => {
                    let path = entry.path();
                    let relative = path
                        .strip_prefix(&self.root)
                        .expect("遍历结果位于根内")
                        .to_string_lossy()
                        .replace('\\', "/");
                    paths.push((relative, path.to_string_lossy().replace('\\', "/")));
                }
                Some(Ok(_)) => {}
            }
            if started.elapsed() >= Duration::from_millis(10) {
                break;
            }
        }
        paths
    }
}

struct Listing {
    generation: u64,
    scan: Scan,
    paths: Vec<String>,
    flushed: Instant,
    reported_error: bool,
}

struct Session {
    id: u64,
    scan: Scan,
    batch: Batch,
    dirty: bool,
    published: Option<Instant>,
    version: u64,
    // 完整大对象仅在清单线程构建/替换/释放，UI永远不持它的锁或引用。
    snapshot: Option<(u64, u64, Snapshot)>,
}

impl Session {
    fn advance(&mut self) {
        let was_done = self.scan.done();
        let paths = self.scan.advance(BATCH);
        self.dirty |= !paths.is_empty() || was_done != self.scan.done();
        for (title, path) in paths {
            self.batch.append(title, path);
        }
        if self.batch.generation == 0 {
            return;
        }
        let started = Instant::now();
        for _ in 0..256 {
            if !self.batch.pending() {
                break;
            }
            self.batch.step();
            if started.elapsed() >= Duration::from_millis(5) {
                break;
            }
        }
    }

    fn busy(&self) -> bool {
        !self.scan.done() || (self.batch.generation != 0 && (self.dirty || self.batch.pending()))
    }
}

struct Worker {
    hub: Arc<Hub<Event>>,
    latest: Arc<Mutex<Latest>>,
    listing: Option<Listing>,
    session: Option<Session>,
}

impl Worker {
    fn new(hub: Arc<Hub<Event>>, latest: Arc<Mutex<Latest>>) -> Self {
        Self {
            hub,
            latest,
            listing: None,
            session: None,
        }
    }

    /// 先收尽已排队命令再运算，后来的Query覆盖同会话旧Query，不跨Open/Close。
    fn run(mut self, receiver: mpsc::Receiver<Command>) {
        log::debug!("文件清单/模糊查询线程启动");
        loop {
            let busy = self.listing.is_some() || self.session.as_ref().is_some_and(Session::busy);
            if !busy {
                let Ok(command) = receiver.recv() else {
                    break;
                };
                if !self.apply(command) {
                    break;
                }
            }
            while let Ok(command) = receiver.try_recv() {
                if !self.apply(command) {
                    return;
                }
            }
            self.step();
        }
    }

    fn apply(&mut self, command: Command) -> bool {
        match command {
            Command::Stop => return false,
            Command::Open(id, root, excludes) => {
                if self.latest.lock().expect("模糊查询代号锁中毒").session == id {
                    self.session = Some(Session {
                        id,
                        scan: if root.is_empty() {
                            Scan::empty()
                        } else {
                            Scan::new(&root, &excludes)
                        },
                        batch: Batch::new(),
                        dirty: false,
                        published: None,
                        version: 0,
                        snapshot: None,
                    });
                }
            }
            Command::Close(id) => {
                if self.session.as_ref().is_some_and(|s| s.id == id) {
                    self.session = None;
                }
            }
            Command::Query(id, generation, query, entries) => {
                let current = {
                    let latest = self.latest.lock().expect("模糊查询代号锁中毒");
                    latest.session == id && latest.generation == generation
                };
                if current {
                    let session = self.session.as_mut().expect("Query前已Open");
                    let entries: Vec<Entry> =
                        serde_json::from_str(&entries).expect("门面产生的条目JSON");
                    session.batch.query(generation, query, entries);
                    session.dirty = true;
                    session.published = None;
                }
            }
            Command::List(generation, root, excludes) => {
                if self.latest.lock().expect("模糊查询代号锁中毒").listing == generation {
                    self.listing = Some(Listing {
                        generation,
                        scan: Scan::new(&root, &excludes),
                        paths: Vec::new(),
                        flushed: Instant::now(),
                        reported_error: false,
                    });
                }
            }
            Command::Rows(mut page, count) => {
                let session = self.session.as_ref();
                let data = session
                    .filter(|s| s.id == page.session)
                    .and_then(|s| s.snapshot.as_ref())
                    .filter(|(generation, version, _)| {
                        *generation == page.generation && *version == page.snapshot
                    });
                page.stale = data.is_none();
                if let Some((_, _, snapshot)) = data {
                    page.total = snapshot.total();
                    page.rows = snapshot.page(page.start, count);
                }
                self.hub.push(Event::FuzzyPage(page));
            }
            Command::Locate(mut location, id) => {
                let data = self
                    .session
                    .as_ref()
                    .filter(|s| s.id == location.session)
                    .and_then(|s| s.snapshot.as_ref())
                    .filter(|(generation, version, _)| {
                        *generation == location.generation && *version == location.snapshot
                    });
                location.stale = data.is_none();
                if let Some((_, _, snapshot)) = data
                    && let Some(row) = snapshot.locate(&id)
                {
                    location.found = true;
                    location.row = row;
                }
                self.hub.push(Event::FuzzyLocation(location));
            }
        }
        true
    }

    fn step(&mut self) {
        if let Some(listing) = self.listing.as_mut() {
            listing.paths.extend(
                listing
                    .scan
                    .advance(BATCH - listing.paths.len())
                    .into_iter()
                    .map(|p| p.0),
            );
            let latest = self.latest.lock().expect("模糊查询代号锁中毒");
            let done = listing.scan.done();
            if latest.listing == listing.generation {
                if let Some(message) = listing
                    .scan
                    .error
                    .as_ref()
                    .filter(|_| !listing.reported_error)
                {
                    self.hub.push(Event::Error {
                        source: "search".into(),
                        message: message.clone(),
                    });
                    listing.reported_error = true;
                }
                if done || listing.paths.len() >= BATCH || listing.flushed.elapsed() >= INTERVAL {
                    if done || !listing.paths.is_empty() {
                        self.hub.push(Event::FileList {
                            generation: listing.generation,
                            paths: std::mem::take(&mut listing.paths),
                            done,
                        });
                    }
                    listing.flushed = Instant::now();
                }
            }
            if done || latest.listing != listing.generation {
                self.listing = None;
            }
        }
        if let Some(session) = self.session.as_mut() {
            // 单个时间片之外不持身份锁，入队不必等待目录扫描或匹配。
            let current = {
                let latest = self.latest.lock().expect("模糊查询代号锁中毒");
                latest.session == session.id && latest.generation == session.batch.generation
            };
            if !current {
                return;
            }
            session.advance();
            if session.batch.generation == 0 || session.batch.pending() || !session.dirty {
                return;
            }
            let done = session.scan.done();
            if !done && session.published.is_some_and(|t| t.elapsed() < INTERVAL) {
                return;
            }
            let snapshot = session.batch.snapshot();
            let total = snapshot.total();
            let mut latest = self.latest.lock().expect("模糊查询代号锁中毒");
            if latest.session == session.id && latest.generation == session.batch.generation {
                session.version += 1;
                latest.snapshot = session.version;
                drop(latest);
                session.snapshot = Some((session.batch.generation, session.version, snapshot));
                self.hub.push_fuzzy(SnapshotInfo {
                    session: session.id,
                    generation: session.batch.generation,
                    snapshot: session.version,
                    total,
                    query: session.batch.query.clone(),
                    done,
                    error: session.scan.error.clone().unwrap_or_default(),
                });
                session.dirty = false;
                session.published = Some(Instant::now());
            }
        }
    }
}
