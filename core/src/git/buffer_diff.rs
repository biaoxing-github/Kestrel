//! HEAD 基准和缓冲区行差异：仅 Git worker 持有，不接触 Qt 或磁盘正文。
//! 参考 Helix 的基准 token 复用结构（不复制 MPL 源码）；直接使用 Apache-2.0 imara-diff。
use super::{Membership, Repo, git};
use anyhow::{Context, Result, ensure};
use imara_diff::{Algorithm, Diff, InternedInput};
use serde_json::{Value, json};
use std::time::Instant;

/// 版本化请求；合并后在后台解析对应的点时正文。
pub struct Input {
    pub repo: u64,
    pub generation: u64,
    pub doc: u64,
    pub version: i32,
    pub path: String,
    pub encoding: String,
    pub context: u64,
}

/// 过滤与解码都依赖路径/编码；相同 blob 不能跨这些条件共用。
#[derive(Clone, PartialEq, Eq)]
struct Base {
    path: String,
    blob: Option<String>,
    mode: String,
}

/// 单槽只保存最近文档；状态变化重查资格，正文相同则继续复用基准分词。
#[derive(Default)]
pub(super) struct Cache {
    path: String,
    encoding: String,
    context: u64,
    epoch: u64,
    head: Option<String>,
    base: Option<Base>,
    membership: Option<Membership>,
    input: InternedInput<String>,
    base_tokens: u32,
    diff: Diff,
    state: Option<(&'static str, &'static str)>,
    last: Option<(u64, i32, Value)>,
}

/// 换行差异不影响边栏；终止换行仍留在 token 内，使 EOF 换行修改可见。
fn lines(text: &str) -> impl Iterator<Item = String> + '_ {
    let mut remaining = text;
    std::iter::from_fn(move || {
        if remaining.is_empty() {
            return None;
        }
        if let Some(pos) = remaining.find(['\r', '\n']) {
            let count = if remaining[pos..].starts_with("\r\n") {
                2
            } else {
                1
            };
            let line = format!("{}\n", &remaining[..pos]);
            remaining = &remaining[pos + count..];
            Some(line)
        } else {
            let line = remaining.to_owned();
            remaining = "";
            Some(line)
        }
    })
}

impl Cache {
    /// 加载已按工作树过滤的HEAD字节；取文仍在现有worker调度分支完成。
    fn load(&mut self, bytes: &[u8], encoding: &str) -> Result<()> {
        // HEAD 旧版本独立于当前缓冲区；超限不进入解码、分词和diff。
        if bytes.len() > 10 * 1024 * 1024 {
            self.state = Some(("skipped", "tooLarge"));
            return Ok(());
        }
        let decoded = crate::textio::decode_with_encoding(bytes, encoding)?;
        self.state = if decoded.binary {
            Some(("binary", "binary"))
        } else {
            self.input.update_before(lines(&decoded.text));
            self.base_tokens = self.input.interner.num_tokens();
            Some(("ready", ""))
        };
        Ok(())
    }

    fn compare(&mut self, text: &str) -> Value {
        let prepare = Instant::now();
        self.input.after.clear();
        self.input
            .interner
            .erase_tokens_after(self.base_tokens.into());
        self.input.update_after(lines(text));
        let prepare_ms = prepare.elapsed().as_secs_f64() * 1000.0;
        let compute = Instant::now();
        self.diff.compute_with(
            Algorithm::Histogram,
            &self.input.before,
            &self.input.after,
            self.input.interner.num_tokens(),
        );
        self.diff.postprocess_lines(&self.input);
        let hunks = json!(self.diff.hunks().map(|hunk| {
            let deleted = hunk.after.is_empty();
            json!({"kind": if deleted {"del"} else if hunk.before.is_empty() {"add"} else {"mod"},
                "start": if deleted {hunk.after.start.saturating_sub(1)} else {hunk.after.start},
                "count": hunk.after.end - hunk.after.start})
        }).collect::<Vec<_>>());
        log::debug!(
            "git-diff-lines prepare_ms={prepare_ms:.3} compute_ms={:.3}",
            compute.elapsed().as_secs_f64() * 1000.0
        );
        hunks
    }

    fn resolve_base(&self, repo: &Repo, request: &Input) -> Result<Base> {
        let state = &repo.snapshot.as_ref().context("Git 状态尚未读取成功")?.1;
        let file = state["files"]
            .as_array()
            .expect("状态文件列表")
            .iter()
            .find(|file| file["path"] == request.path);
        let base_path = file
            .and_then(|file| file["originalPath"].as_str())
            .filter(|path| !path.is_empty())
            .unwrap_or(&request.path);
        let head = state["headOid"].as_str();
        if head.is_none() || file.is_some_and(|file| file["x"] == "?") {
            return Ok(Base {
                path: base_path.into(),
                blob: None,
                mode: "000000".into(),
            });
        }
        if let Some(file) = file.filter(|file| file["_mH"].is_string()) {
            return Ok(Base {
                path: base_path.into(),
                blob: file["hH"].as_str().map(str::to_owned),
                mode: file["_mH"].as_str().expect("普通记录模式").into(),
            });
        }
        // 干净路径不会出现在 porcelain 中；同 HEAD/路径沿用先前解析结果。
        if self.head.as_deref() == head
            && let Some(base) = &self.base
            && base.path == base_path
        {
            return Ok(base.clone());
        }
        let bytes = git(
            &repo.program,
            &repo.root,
            &[
                "ls-tree",
                "-z",
                "--full-tree",
                head.expect("非 unborn"),
                "--",
                base_path,
            ],
            None,
            true,
        )?;
        parse_tree(&bytes, base_path)
    }

    fn run(&mut self, repo: &mut Repo, request: &Input, text: &str) -> Result<Value> {
        let start = Instant::now();
        if self.path != request.path
            || self.encoding != request.encoding
            || self.context != request.context
        {
            *self = Self {
                path: request.path.clone(),
                encoding: request.encoding.clone(),
                context: request.context,
                ..Self::default()
            };
        }
        let head = repo.snapshot.as_ref().context("Git 状态尚未读取成功")?.1["headOid"]
            .as_str()
            .map(str::to_owned);
        let previous_membership = self.membership;
        let base = self.resolve_base(repo, request)?;
        if self.membership.is_none() || self.epoch != repo.status_epoch {
            self.membership = Some(repo.membership(&request.path, &base.mode)?);
            self.epoch = repo.status_epoch;
        }
        let membership = self.membership.expect("已查询资格");
        let unsupported = membership == Membership::Unsupported
            || !matches!(base.mode.as_str(), "000000" | "100644" | "100755");
        let allowed = membership != Membership::Ignored && !unsupported;
        if self.base.as_ref() != Some(&base) || !allowed || previous_membership != self.membership {
            self.input.clear();
            self.base_tokens = 0;
            self.last = None;
            self.state = None;
        }
        self.head = head;
        if !allowed {
            self.state = Some(if unsupported {
                ("skipped", "unsupportedType")
            } else {
                ("ready", "ignored")
            });
        } else if self.state.is_none() {
            let bytes = if let Some(blob) = &base.blob {
                let revision = format!(
                    "{}:{}",
                    self.head.as_deref().expect("有 blob 时存在 HEAD"),
                    base.path
                );
                let target = format!("--path={}", request.path);
                let args = if base.path == request.path {
                    vec!["cat-file", "--filters", revision.as_str()]
                } else {
                    vec!["cat-file", "--filters", target.as_str(), blob.as_str()]
                };
                git(&repo.program, &repo.root, &args, None, true)?
            } else {
                Vec::new()
            };
            self.load(&bytes, &request.encoding)?;
        }
        self.base = Some(base.clone());
        let (state, reason) = self.state.expect("已加载基准或跳过");
        let loaded_ms = start.elapsed().as_secs_f64() * 1000.0;
        let hunks = if state != "ready" || reason == "ignored" {
            json!([])
        } else if let Some((doc, version, hunks)) = &self.last
            && *doc == request.doc
            && *version == request.version
        {
            hunks.clone()
        } else {
            let hunks = self.compare(text);
            self.last = Some((request.doc, request.version, hunks.clone()));
            hunks
        };
        log::debug!(
            "git-buffer-diff doc={} version={} bytes={} base_ms={:.3} diff_ms={:.3}",
            request.doc,
            request.version,
            text.len(),
            loaded_ms,
            start.elapsed().as_secs_f64() * 1000.0 - loaded_ms
        );
        Ok(
            json!({"headOid":self.head,"basePath":base.path,"baseBlob":base.blob,
            "state":state,"reason":reason,"message":"","hunks":hunks}),
        )
    }
}

/// ls-tree 的 NUL 分隔记录保留含空格/制表符的路径，空输出才表示 HEAD 无此文件。
fn parse_tree(bytes: &[u8], path: &str) -> Result<Base> {
    if bytes.is_empty() {
        return Ok(Base {
            path: path.into(),
            blob: None,
            mode: "000000".into(),
        });
    }
    let record = std::str::from_utf8(bytes)?.trim_end_matches('\0');
    let (header, actual) = record.split_once('\t').context("无效 ls-tree 记录")?;
    let parts: Vec<_> = header.split(' ').collect();
    ensure!(parts.len() == 3 && actual == path, "无效 ls-tree 文件身份");
    Ok(Base {
        path: path.into(),
        blob: Some(parts[2].into()),
        mode: parts[0].into(),
    })
}

pub(super) fn calculate(repo: &mut Repo, input: &Input, text: &str) -> Value {
    let mut cache = std::mem::take(&mut repo.diff_cache);
    let result = cache.run(repo, input, text);
    // 失败不缓存部分加载结果，下次用户编辑/刷新按正常入口重算。
    if result.is_ok() {
        repo.diff_cache = cache;
    }
    result.unwrap_or_else(|error| json!({"headOid":repo.snapshot.as_ref().map(|s| &s.1["headOid"]),
        "basePath":null,"baseBlob":null,"state":"error","reason":"","message":format!("{error:#}"),"hunks":[]}))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn line_hunks_and_reused_baseline() {
        let cases = [
            ("", "", json!([])),
            ("中文\n尾\n", "中文\r\n尾\r\n", json!([])),
            ("中文\n尾\n", "中文\r\n尾\r", json!([])),
            ("", "a\nb\n", json!([{"kind":"add","start":0,"count":2}])),
            ("a\nb\n", "", json!([{"kind":"del","start":0,"count":0}])),
            (
                "a\nb\n",
                "x\na\nb\n",
                json!([{"kind":"add","start":0,"count":1}]),
            ),
            (
                "a\nb\n",
                "a\nx\nb\n",
                json!([{"kind":"add","start":1,"count":1}]),
            ),
            (
                "a\nb\n",
                "a\nb\nx\n",
                json!([{"kind":"add","start":2,"count":1}]),
            ),
            (
                "a\nb\nc\n",
                "b\nc\n",
                json!([{"kind":"del","start":0,"count":0}]),
            ),
            (
                "a\nb\nc\n",
                "a\nc\n",
                json!([{"kind":"del","start":0,"count":0}]),
            ),
            (
                "a\nb\nc\n",
                "a\nb\n",
                json!([{"kind":"del","start":1,"count":0}]),
            ),
            (
                "a\nb\n",
                "a\n中文\nc\n",
                json!([{"kind":"mod","start":1,"count":2}]),
            ),
            (
                "a\nb",
                "a\nb\n",
                json!([{"kind":"mod","start":1,"count":1}]),
            ),
            (
                "a\na\nb\n",
                "a\nb\n",
                json!([{"kind":"del","start":0,"count":0}]),
            ),
        ];
        for (before, after, expected) in cases {
            let mut cache = Cache::default();
            cache.input.update_before(lines(before));
            cache.base_tokens = cache.input.interner.num_tokens();
            assert_eq!(cache.compare(after), expected, "{before:?} → {after:?}");
            assert_eq!(cache.compare(before), json!([]));
            assert_eq!(cache.input.interner.num_tokens(), cache.base_tokens);
        }
        // 手工构造精确边界，单条断言覆盖10 MiB允许与多1字节跳过。
        let states: Vec<_> = [10 * 1024 * 1024, 10 * 1024 * 1024 + 1]
            .map(|length| {
                let mut cache = Cache::default();
                cache.load(&vec![b'a'; length], "UTF-8").unwrap();
                cache.state
            })
            .into();
        assert_eq!(states, [Some(("ready", "")), Some(("skipped", "tooLarge"))]);
    }

    #[test]
    fn tree_identity_and_object_types() {
        for (record, path, blob, mode) in [
            ("", "new", None, "000000"),
            (
                "100644 blob abc\t中文 file\0",
                "中文 file",
                Some("abc"),
                "100644",
            ),
            ("120000 blob def\tlink\0", "link", Some("def"), "120000"),
            ("160000 commit fed\tsub\0", "sub", Some("fed"), "160000"),
        ] {
            let base = parse_tree(record.as_bytes(), path).unwrap();
            assert_eq!(base.blob.as_deref(), blob);
            assert_eq!(base.mode, mode);
        }
        assert!(parse_tree(b"100644 blob abc\tother\0", "file").is_err());
    }

    #[test]
    fn baseline_cache_identity_and_status_epoch() {
        let program = std::sync::Arc::new(super::super::GitProgram {
            executable: "not-called".into(),
            path: Default::default(),
        });
        let mut repo = Repo {
            program,
            root: Default::default(),
            git_dir: String::new(),
            common_dir: String::new(),
            index_stamp: None,
            tracked: Default::default(),
            status_epoch: 1,
            snapshot: Some((
                super::super::Fingerprint {
                    index: None,
                    head: vec![],
                    branch_ref: vec![],
                },
                json!({"headOid":"commit-a","files":[{"path":"a","originalPath":"","x":"M","y":".","hH":"blob-a","_mH":"100644","_mI":"100644"}]}),
            )),
            diff_cache: Cache::default(),
        };
        let base = Base {
            path: "a".into(),
            blob: Some("blob-a".into()),
            mode: "100644".into(),
        };
        let make_cache = || {
            let mut cache = Cache {
                path: "a".into(),
                encoding: "UTF-8".into(),
                context: 1,
                epoch: 1,
                membership: Some(Membership::Tracked),
                head: Some("commit-a".into()),
                base: Some(base.clone()),
                state: Some(("ready", "")),
                ..Cache::default()
            };
            cache.input.update_before(lines("before\n"));
            cache.base_tokens = cache.input.interner.num_tokens();
            cache
        };
        let mut cache = make_cache();
        let mut input = Input {
            repo: 1,
            generation: 2,
            doc: 1,
            version: 1,
            path: "a".into(),
            encoding: "UTF-8".into(),
            context: 1,
        };
        let first = cache.run(&mut repo, &input, "after\n").unwrap();
        assert_eq!(first["hunks"][0]["kind"], "mod");
        repo.snapshot.as_mut().unwrap().1["headOid"] = json!("commit-b");
        repo.status_epoch += 1;
        assert_eq!(
            cache.run(&mut repo, &input, "after\n").unwrap()["hunks"],
            first["hunks"]
        );
        // 不同doc的同version必须计算新缓冲，不能复用旧结果。
        input.doc = 2;
        assert_eq!(
            cache.run(&mut repo, &input, "before\n").unwrap()["hunks"],
            json!([])
        );
        // 每个键维度改变都必须尝试重新加载，而不是命中先前分词；外部命令不可用则真实返回错。
        for change in 0..4 {
            let mut cache = make_cache();
            let mut input = Input {
                repo: 1,
                generation: 3,
                doc: 2,
                version: 2,
                path: "a".into(),
                encoding: "UTF-8".into(),
                context: 1,
            };
            match change {
                0 => input.context = 2,
                1 => input.encoding = "GBK".into(),
                2 => input.path = "b".into(),
                _ => {
                    repo.snapshot.as_mut().unwrap().1["files"][0]["hH"] = json!("blob-b");
                }
            }
            assert!(cache.run(&mut repo, &input, "after\n").is_err());
        }
        // 不支持的模式不得进入 cat-file；不存在的外部命令证明没有偷偷读正文。
        for mode in ["120000", "160000"] {
            let mut cache = make_cache();
            repo.snapshot.as_mut().unwrap().1["files"][0]["_mH"] = json!(mode);
            let result = cache.run(&mut repo, &input, "after\n").unwrap();
            assert_eq!(result["reason"], "unsupportedType");
            assert_eq!(result["hunks"], json!([]));
        }
    }
}
