//! 启动诊断使用进程内单调时钟，每个阶段只记录第一次经过。
use std::{
    collections::HashSet,
    sync::{Mutex, OnceLock},
    time::Instant,
};

/// 标记完成点；重复布局和后台事件不会覆盖首次采样。
pub(crate) fn mark(step: &'static str) {
    static CLOCK: OnceLock<Instant> = OnceLock::new();
    static SEEN: OnceLock<Mutex<HashSet<&'static str>>> = OnceLock::new();
    let elapsed = CLOCK.get_or_init(Instant::now).elapsed().as_secs_f64() * 1000.0;
    if SEEN
        .get_or_init(Default::default)
        .lock()
        .expect("诊断阶段锁")
        .insert(step)
    {
        eprintln!("kestrel-startup: {step} at {elapsed:.3} ms");
    }
}
