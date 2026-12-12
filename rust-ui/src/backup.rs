//! 按路径串行交付恢复副本，撤销、保存和放弃可以取消未发布的写入。
use crate::workbench::Backup;
use anyhow::{Context, Result};
use std::{
    collections::HashMap,
    fs,
    io::{BufWriter, Write},
    path::{Path, PathBuf},
    sync::{Arc, Mutex, mpsc},
};

type Jobs = Arc<Mutex<HashMap<PathBuf, u64>>>;

pub(crate) struct BackupWriter {
    jobs: Jobs,
    next: u64,
    queue: mpsc::Sender<(PathBuf, u64, Backup)>,
    errors: mpsc::Receiver<String>,
}

impl BackupWriter {
    pub fn start(wake: cpui::Waker) -> Result<Self> {
        let jobs = Jobs::default();
        let pending = jobs.clone();
        let (queue, work) = mpsc::channel::<(PathBuf, u64, Backup)>();
        let (report, errors) = mpsc::channel();
        std::thread::Builder::new()
            .name("kestrel-backup".into())
            .spawn(move || {
                for (path, generation, backup) in work {
                    let result = write(&pending, &path, generation, &backup);
                    let mut jobs = pending.lock().expect("备份路径队列可用");
                    if jobs.get(&path) == Some(&generation) {
                        jobs.remove(&path);
                        if let Err(error) = result
                            && report
                                .send(format!("恢复副本写入失败：{}：{error:#}", path.display()))
                                .is_ok()
                        {
                            wake.wake();
                        }
                    }
                }
            })
            .context("启动恢复副本写入线程")?;
        Ok(Self {
            jobs,
            next: 0,
            queue,
            errors,
        })
    }

    pub fn enqueue(&mut self, path: PathBuf, backup: Backup) -> Result<()> {
        self.next += 1;
        self.jobs
            .lock()
            .expect("备份路径队列可用")
            .insert(path.clone(), self.next);
        self.queue
            .send((path, self.next, backup))
            .map_err(|_| anyhow::anyhow!("恢复副本写入线程已退出"))
    }

    pub fn pending(&self, path: &Path) -> bool {
        self.jobs
            .lock()
            .expect("备份路径队列可用")
            .contains_key(path)
    }

    pub fn cancel(&self, path: &Path) {
        self.jobs.lock().expect("备份路径队列可用").remove(path);
    }

    pub fn error(&self) -> Option<String> {
        self.errors.try_iter().last()
    }

    /// 持锁取消并移除；后台可以继续写自己的临时文件，但不能把已移除的副本重新发布。
    pub fn remove(&self, path: &Path) -> Result<()> {
        let mut jobs = self.jobs.lock().expect("备份路径队列可用");
        jobs.remove(path);
        remove_file(path)
    }
}

fn write(pending: &Jobs, path: &Path, generation: u64, backup: &Backup) -> Result<()> {
    if pending.lock().expect("备份路径队列可用").get(path) != Some(&generation) {
        return Ok(());
    }
    let dir = path.parent().expect("恢复副本位于备份目录");
    fs::create_dir_all(dir)?;
    let mut tmp = tempfile::NamedTempFile::new_in(dir)?;
    {
        let mut out = BufWriter::new(tmp.as_file_mut());
        serde_json::to_writer(&mut out, backup)?;
        out.flush()?;
    }
    tmp.as_file().sync_all()?;
    publish(pending, path, generation, tmp)
}

// 发布和取消共享短锁；序列化、缓冲写入和同步均在锁外完成。
fn publish(
    pending: &Jobs,
    path: &Path,
    generation: u64,
    tmp: tempfile::NamedTempFile,
) -> Result<()> {
    let jobs = pending.lock().expect("备份路径队列可用");
    if jobs.get(path) == Some(&generation) {
        tmp.persist(path)?;
    }
    Ok(())
}

pub(crate) fn remove_file(path: &Path) -> Result<()> {
    match fs::remove_file(path) {
        Ok(()) => Ok(()),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(e) => Err(e.into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cancelled_write_cannot_resurrect_a_removed_backup() -> Result<()> {
        let directory = tempfile::tempdir()?;
        let path = directory.path().join("document.json");
        let pending = Jobs::default();
        pending
            .lock()
            .expect("备份队列可用")
            .insert(path.clone(), 1);
        let mut staged = tempfile::NamedTempFile::new_in(directory.path())?;
        staged.write_all(b"stale")?;
        // 保存或放弃发生在后台写盘之后、发布之前。
        pending.lock().expect("备份队列可用").remove(&path);
        remove_file(&path)?;
        publish(&pending, &path, 1, staged)?;
        assert!(!path.exists());
        pending
            .lock()
            .expect("备份队列可用")
            .insert(path.clone(), 3);
        let mut old = tempfile::NamedTempFile::new_in(directory.path())?;
        old.write_all(b"superseded")?;
        publish(&pending, &path, 2, old)?;
        assert!(!path.exists());
        let mut current = tempfile::NamedTempFile::new_in(directory.path())?;
        current.write_all(b"current")?;
        publish(&pending, &path, 3, current)?;
        assert_eq!(fs::read(&path)?, b"current");
        Ok(())
    }
}
