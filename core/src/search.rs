//! 项目搜索与文件清单共用遍历规则；工作线程不接触 Qt。

use std::collections::BTreeMap;
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use grep::matcher::Matcher;
use grep::regex::{RegexMatcher, RegexMatcherBuilder};
use grep::searcher::{BinaryDetection, Searcher, SearcherBuilder, Sink, SinkMatch};
use ignore::overrides::OverrideBuilder;
use ignore::{WalkBuilder, WalkState};
use serde::{Deserialize, Serialize};

use crate::exclude::Excludes;
use crate::hub::{Event, Hub};

const LIMIT: usize = 2000;
pub(crate) const BATCH: usize = 200;
pub(crate) const INTERVAL: Duration = Duration::from_millis(50);

#[derive(Default, Deserialize)]
#[serde(default, rename_all = "camelCase")]
pub struct Options {
    pub query: String,
    pub regex: bool,
    pub case_sensitive: bool,
    pub whole_word: bool,
    pub include: String,
    pub exclude: String,
    pub excludes: Vec<String>,
}

#[derive(Debug, Serialize)]
pub struct Hit {
    pub line: u64,
    pub col: usize,
    pub text: String,
    pub ranges: Vec<[usize; 2]>,
}

#[derive(Debug, Serialize)]
pub struct FileHits {
    pub path: String,
    pub hits: Vec<Hit>,
}

#[derive(Default, Debug, Serialize)]
pub struct Stats {
    pub files: usize,
    pub hits: usize,
    pub truncated: bool,
    pub ms: u128,
}

struct Job {
    cancel: Arc<AtomicBool>,
    thread: JoinHandle<()>,
}

// 全文搜索只保留最新代号；文件清单由fuzzy的共享线程处理。
pub struct Searches {
    hub: Arc<Hub<Event>>,
    jobs: Mutex<Vec<Job>>,
}

impl Searches {
    pub fn new(hub: Arc<Hub<Event>>) -> Self {
        Self {
            hub,
            jobs: Mutex::new(Vec::new()),
        }
    }

    pub fn start(&self, generation: u64, root: &str, options: &str) {
        let mut jobs = self.jobs.lock().expect("搜索任务锁中毒");
        for job in jobs.iter() {
            job.cancel.store(true, Ordering::Relaxed);
        }
        jobs.retain(|j| !j.thread.is_finished());
        let cancel = Arc::new(AtomicBool::new(false));
        let stopped = cancel.clone();
        let hub = self.hub.clone();
        let root = PathBuf::from(root);
        let options = options.to_owned();
        let thread = std::thread::Builder::new()
            .name("search".into())
            .spawn(move || {
                let result = serde_json::from_str::<Options>(&options)
                    .context("搜索参数无效")
                    .and_then(|opts| {
                        run(&root, &opts, &stopped, |packet| match packet {
                            Packet::Hits(files) => {
                                hub.push(Event::SearchHits { generation, files })
                            }
                            Packet::Error(message) => hub.push(Event::Error {
                                source: "search".into(),
                                message,
                            }),
                        })
                    });
                if stopped.load(Ordering::Relaxed) {
                    return;
                }
                match result {
                    Ok(stats) => hub.push(Event::SearchDone { generation, stats }),
                    Err(error) => {
                        hub.push(Event::Error {
                            source: "search".into(),
                            message: format!("{error:#}"),
                        });
                        hub.push(Event::SearchDone {
                            generation,
                            stats: Stats::default(),
                        });
                    }
                }
            });
        match thread {
            Ok(thread) => jobs.push(Job { cancel, thread }),
            Err(error) => self.hub.push(Event::Error {
                source: "search".into(),
                message: error.to_string(),
            }),
        }
    }
}

impl Drop for Searches {
    fn drop(&mut self) {
        let jobs = self.jobs.get_mut().expect("搜索任务锁中毒");
        for job in jobs.iter() {
            job.cancel.store(true, Ordering::Relaxed);
        }
        for job in jobs.drain(..) {
            let _ = job.thread.join();
        }
    }
}

enum Packet {
    Hits(Vec<FileHits>),
    Error(String),
}
enum Found {
    Hit(String, Hit),
    Error(String),
}

pub(crate) fn walker(root: &Path, opts: &Options) -> Result<WalkBuilder> {
    anyhow::ensure!(root.is_dir(), "工作区目录不存在：{}", root.display());
    let excluded = Excludes::new(
        root,
        opts.excludes
            .iter()
            .map(String::as_str)
            .chain(opts.exclude.split(','))
            .map(str::trim)
            .filter(|s| !s.is_empty()),
    )?;
    let mut includes = OverrideBuilder::new(root);
    for glob in opts
        .include
        .split(',')
        .map(str::trim)
        .filter(|s| !s.is_empty())
    {
        includes.add(glob)?;
    }
    let included = includes.build()?;
    let mut walk = WalkBuilder::new(root);
    walk.require_git(false)
        .hidden(true)
        .threads(
            std::thread::available_parallelism()
                .map_or(1, usize::from)
                .min(8),
        )
        // 独立过滤器不会让 include 的白名单覆盖 .gitignore 或隐藏文件规则。
        .filter_entry(move |entry| {
            let dir = entry.file_type().is_some_and(|t| t.is_dir());
            !excluded.is_excluded(entry.path(), dir)
                && (dir || !included.matched(entry.path(), false).is_ignore())
        });
    Ok(walk)
}

fn matcher(opts: &Options) -> Result<RegexMatcher> {
    Ok(RegexMatcherBuilder::new()
        .multi_line(true)
        .crlf(true)
        .line_terminator(Some(b'\n'))
        .case_insensitive(!opts.case_sensitive)
        .word(opts.whole_word)
        .fixed_strings(!opts.regex)
        .build(&opts.query)?)
}

// text 从首个命中附近截取，最多 300 个 Unicode 标量；col 仍指向原始解码行。
fn line_hit(matcher: &RegexMatcher, line: u64, bytes: &[u8]) -> Result<Option<Hit>> {
    let Ok(text) = std::str::from_utf8(bytes) else {
        return Ok(None);
    };
    let text = text.trim_end_matches(['\r', '\n']);
    let mut matches = Vec::new();
    matcher.find_iter(text.as_bytes(), |m| {
        matches.push((m.start(), m.end()));
        true
    })?;
    let Some(&(col, _)) = matches.first() else {
        return Ok(None);
    };
    let boundaries: Vec<usize> = text
        .char_indices()
        .map(|(i, _)| i)
        .chain([text.len()])
        .collect();
    let first_char = boundaries.partition_point(|&b| b < col);
    let start_char = first_char.saturating_sub(30);
    let start = boundaries[start_char];
    let end = boundaries[(start_char + 300).min(boundaries.len() - 1)];
    let ranges = matches
        .into_iter()
        .filter_map(|(s, e)| {
            if s < start || s > end || !text.is_char_boundary(s) || !text.is_char_boundary(e) {
                return None;
            }
            Some([
                text[start..s].encode_utf16().count(),
                text[start..e.min(end)].encode_utf16().count(),
            ])
        })
        .collect();
    Ok(Some(Hit {
        line,
        col,
        text: text[start..end].to_owned(),
        ranges,
    }))
}

struct CancelReader<'a> {
    file: std::fs::File,
    cancel: &'a AtomicBool,
}
impl Read for CancelReader<'_> {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if self.cancel.load(Ordering::Relaxed) {
            Ok(0)
        } else {
            self.file.read(buffer)
        }
    }
}

struct Results<'a> {
    matcher: &'a RegexMatcher,
    path: &'a str,
    sender: &'a mpsc::SyncSender<Found>,
    cancel: &'a AtomicBool,
    count: &'a AtomicUsize,
    truncated: &'a AtomicBool,
}
impl Sink for Results<'_> {
    type Error = io::Error;
    fn matched(&mut self, _: &Searcher, matched: &SinkMatch<'_>) -> io::Result<bool> {
        if self.cancel.load(Ordering::Relaxed) {
            return Ok(false);
        }
        if let Some(hit) = line_hit(
            self.matcher,
            matched.line_number().expect("已启用行号"),
            matched.bytes(),
        )
        .map_err(io::Error::other)?
        {
            if self
                .count
                .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |n| {
                    (n < LIMIT).then_some(n + 1)
                })
                .is_err()
            {
                self.truncated.store(true, Ordering::Relaxed);
                return Ok(false);
            }
            return Ok(self
                .sender
                .send(Found::Hit(self.path.to_owned(), hit))
                .is_ok());
        }
        Ok(true)
    }
}

fn run(
    root: &Path,
    opts: &Options,
    cancel: &AtomicBool,
    mut emit: impl FnMut(Packet),
) -> Result<Stats> {
    let started = Instant::now();
    if opts.query.is_empty() {
        return Ok(Stats::default());
    }
    let walk = walker(root, opts)?.build_parallel();
    let matcher = matcher(opts)?;
    let count = AtomicUsize::new(0);
    let files = AtomicUsize::new(0);
    let truncated = AtomicBool::new(false);
    let (sender, receiver) = mpsc::sync_channel(BATCH);
    let mut groups: BTreeMap<String, Vec<Hit>> = BTreeMap::new();
    let mut pending = 0;
    let mut reported_error = false;
    let mut flushed = Instant::now();
    std::thread::scope(|scope| -> Result<()> {
        let worker = std::thread::Builder::new()
            .name("search-walk".into())
            .spawn_scoped(scope, || {
                walk.run(|| {
                    let sender = sender.clone();
                    let matcher = &matcher;
                    let count = &count;
                    let files = &files;
                    let truncated = &truncated;
                    let mut searcher = SearcherBuilder::new()
                        .line_number(true)
                        .binary_detection(BinaryDetection::quit(0))
                        .build();
                    Box::new(move |entry| {
                        if cancel.load(Ordering::Relaxed) || truncated.load(Ordering::Relaxed) {
                            return WalkState::Quit;
                        }
                        let entry = match entry {
                            Ok(entry) => entry,
                            Err(error) => {
                                let _ = sender.send(Found::Error(error.to_string()));
                                return WalkState::Continue;
                            }
                        };
                        if !entry.file_type().is_some_and(|t| t.is_file()) {
                            return WalkState::Continue;
                        }
                        let path = entry
                            .path()
                            .strip_prefix(root)
                            .expect("遍历结果位于根目录内")
                            .to_string_lossy()
                            .replace('\\', "/");
                        files.fetch_add(1, Ordering::Relaxed);
                        let result = std::fs::File::open(entry.path()).and_then(|file| {
                            searcher.search_reader(
                                matcher,
                                CancelReader { file, cancel },
                                Results {
                                    matcher,
                                    path: &path,
                                    sender: &sender,
                                    cancel,
                                    count,
                                    truncated,
                                },
                            )
                        });
                        if let Err(error) = result {
                            let _ = sender.send(Found::Error(format!("{path}: {error}")));
                        }
                        WalkState::Continue
                    })
                });
                drop(sender);
            })?;
        loop {
            if cancel.load(Ordering::Relaxed) {
                break;
            }
            let done = match receiver.recv_timeout(INTERVAL.saturating_sub(flushed.elapsed())) {
                Ok(Found::Hit(path, hit)) => {
                    groups.entry(path).or_default().push(hit);
                    pending += 1;
                    false
                }
                Ok(Found::Error(message)) => {
                    if !reported_error {
                        emit(Packet::Error(message));
                        reported_error = true;
                    }
                    false
                }
                Err(mpsc::RecvTimeoutError::Timeout) => false,
                Err(mpsc::RecvTimeoutError::Disconnected) => true,
            };
            if pending >= BATCH || flushed.elapsed() >= INTERVAL || done {
                if pending > 0 {
                    emit(Packet::Hits(
                        std::mem::take(&mut groups)
                            .into_iter()
                            .map(|(path, hits)| FileHits { path, hits })
                            .collect(),
                    ));
                }
                pending = 0;
                flushed = Instant::now();
            }
            if done {
                break;
            }
        }
        drop(receiver);
        worker.join().expect("搜索遍历线程异常");
        Ok(())
    })?;
    Ok(Stats {
        files: files.load(Ordering::Relaxed),
        hits: count.load(Ordering::Relaxed),
        truncated: truncated.load(Ordering::Relaxed),
        ms: started.elapsed().as_millis(),
    })
}

#[cfg(test)]
mod tests;
