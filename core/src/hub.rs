//! Rust → C++ 的事件队列。
//!
//! 后台线程 `push`，UI 线程被唤醒后 `drain` 一次取走全部事件。
//! 队列里已有未取走的事件时不重复唤醒，避免高频事件把 Qt 事件循环塞满。

use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};

/// 核心内部事件；模糊结果只交付元数据/有界行，完整快照不进入队列。
pub enum Event {
    FileChanges(u64, serde_json::Value),
    GitStatus(u64, serde_json::Value),
    /// 分支选择器独立于状态刷新，按仓库和列表代号交付。
    GitBranches(u64, serde_json::Value),
    GitDiff(u64, serde_json::Value),
    GitOpDone(u64, serde_json::Value),
    LspStatus(u64, serde_json::Value),
    Diagnostics(u64, serde_json::Value),
    LspResponse(u64, serde_json::Value),
    LspInstallProgress(u64, serde_json::Value),
    LspServers(u64, serde_json::Value),
    TasksList(u64, serde_json::Value),
    TaskState(u64, serde_json::Value),
    TasksClosed(u64),
    LspSessionClosed(u64),
    SearchHits {
        generation: u64,
        files: Vec<crate::search::FileHits>,
    },
    SearchDone {
        generation: u64,
        stats: crate::search::Stats,
    },
    FileList {
        generation: u64,
        paths: Vec<String>,
        done: bool,
    },
    FuzzySnapshot(crate::fuzzy::result::SnapshotInfo),
    #[cfg(not(test))]
    FuzzyPage(crate::fuzzy::result::Page),
    #[cfg(not(test))]
    FuzzyLocation(crate::fuzzy::result::Location),
    Error {
        source: String,
        message: String,
    },
    SelfTest(u64),
    TermDirty(u64),
    TermExit {
        id: u64,
        code: Option<i32>,
    },
}

pub struct Hub<E> {
    queue: Mutex<Vec<E>>,
    pending: AtomicBool,
    wake: Box<dyn Fn() + Send + Sync>,
}

impl<E> Hub<E> {
    pub fn new(wake: impl Fn() + Send + Sync + 'static) -> Self {
        Self {
            queue: Mutex::new(Vec::new()),
            pending: AtomicBool::new(false),
            wake: Box::new(wake),
        }
    }

    pub fn push(&self, ev: E) {
        // 先入队再置位：UI 线程看到 pending=false 并清空队列后，后续 push 一定会重新唤醒。
        self.queue.lock().expect("事件队列锁中毒").push(ev);
        if !self.pending.swap(true, Ordering::AcqRel) {
            (self.wake)();
        }
    }

    pub fn drain(&self) -> Vec<E> {
        self.pending.store(false, Ordering::Release);
        std::mem::take(&mut *self.queue.lock().expect("事件队列锁中毒"))
    }
}

impl Hub<Event> {
    /// 未消费的旧元数据合并；页/定位保留request身份，由出队判断是否过期。
    pub fn push_fuzzy(&self, snapshot: crate::fuzzy::result::SnapshotInfo) {
        {
            let mut queue = self.queue.lock().expect("事件队列锁中毒");
            queue.retain(|event| !matches!(event, Event::FuzzySnapshot(_)));
            queue.push(Event::FuzzySnapshot(snapshot));
        }
        if !self.pending.swap(true, Ordering::AcqRel) {
            (self.wake)();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;
    use std::sync::atomic::AtomicUsize;

    #[test]
    fn fuzzy_replacement_snapshots_only_deliver_the_latest() {
        let hub = Hub::new(|| {});
        for index in 0..3 {
            hub.push_fuzzy(crate::fuzzy::result::SnapshotInfo {
                session: 1,
                generation: 2,
                snapshot: index + 1,
                total: 200 + index as u32,
                query: "a".into(),
                done: index == 2,
                error: String::new(),
            });
        }
        let snapshots: Vec<_> = hub
            .drain()
            .into_iter()
            .filter_map(|event| match event {
                Event::FuzzySnapshot(s) => Some((
                    s.session,
                    s.generation,
                    s.snapshot,
                    s.total,
                    s.query,
                    s.done,
                    s.error,
                )),
                _ => None,
            })
            .collect();
        assert_eq!(snapshots, [(1, 2, 3, 202, "a".into(), true, String::new())]);
    }

    fn counting_hub() -> (Hub<u32>, Arc<AtomicUsize>) {
        let wakes = Arc::new(AtomicUsize::new(0));
        let w = wakes.clone();
        (
            Hub::new(move || {
                w.fetch_add(1, Ordering::SeqCst);
            }),
            wakes,
        )
    }

    #[test]
    fn coalesces_wakes_until_drained() {
        let (hub, wakes) = counting_hub();
        for i in 0..100 {
            hub.push(i);
        }
        assert_eq!(wakes.load(Ordering::SeqCst), 1);
        assert_eq!(hub.drain(), (0..100).collect::<Vec<_>>());

        hub.push(7);
        assert_eq!(wakes.load(Ordering::SeqCst), 2);
        assert_eq!(hub.drain(), vec![7]);
        assert!(hub.drain().is_empty());
    }

    #[test]
    fn no_event_lost_across_threads() {
        let (hub, _) = counting_hub();
        let hub = Arc::new(hub);
        let producers: Vec<_> = (0..4)
            .map(|t| {
                let hub = hub.clone();
                std::thread::spawn(move || (0..10_000).for_each(|i| hub.push(t * 10_000 + i)))
            })
            .collect();
        let mut got = Vec::new();
        while producers.iter().any(|p| !p.is_finished()) {
            got.extend(hub.drain());
        }
        got.extend(hub.drain());
        got.sort_unstable();
        assert_eq!(got, (0..40_000).collect::<Vec<_>>());
    }
}
