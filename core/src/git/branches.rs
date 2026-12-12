//! 分支引用按完整名称标识；网络操作只由显式抓取请求发起。
use super::{Repo, git};
use anyhow::{Context, Result, ensure};
use serde_json::{Value, json};

impl Repo {
    /// 列表失败与空仓库分开交付，避免用旧行执行切换。
    pub(super) fn branches(&self, repo: u64) -> Value {
        let result = git(&self.program, &self.root, &[
            "for-each-ref", "--sort=refname",
            "--format=%(refname)%00%(HEAD)%00%(symref)%00%(upstream)%00%(objectname:short)%00%(committerdate:unix)%00%(subject)",
            "refs/heads", "refs/remotes"
        ], None, true).and_then(|bytes| parse(&bytes));
        let (state, message, branches) = match result {
            Ok(rows) => ("ready", String::new(), rows),
            Err(e) => ("error", format!("{e:#}"), Vec::new()),
        };
        json!({"repoGen":repo, "root": self.root.to_string_lossy().replace('\\', "/"),
            "state":state, "message":message, "branches":branches})
    }

    /// 无远程时 Git 的 --all 会空跑成功，先给出可操作的提示。
    pub(super) fn fetch_branches(&self) -> Result<()> {
        ensure!(
            !git(&self.program, &self.root, &["remote"], None, true)?.is_empty(),
            "当前仓库未配置远程"
        );
        git(
            &self.program,
            &self.root,
            &[
                "fetch",
                "--all",
                "--jobs=1",
                "--no-prune",
                "--no-tags",
                "--no-recurse-submodules",
            ],
            None,
            false,
        )?;
        Ok(())
    }

    /// 禁止隐式猜测同名远程；创建时用 -c 保证重名失败而非重置。
    pub(super) fn switch_branch(&self, name: &str, track: Option<&str>) -> Result<()> {
        ensure!(
            !name.is_empty() && !name.starts_with('-'),
            "不能切换到此分支名：{name}"
        );
        if let Some(remote) = track {
            git(
                &self.program,
                &self.root,
                &["switch", "--track", "-c", name, "--", remote],
                None,
                false,
            )?;
        } else {
            git(
                &self.program,
                &self.root,
                &["switch", "--no-guess", "--", name],
                None,
                false,
            )?;
        }
        Ok(())
    }
}

/// HEAD 列为空格或星号；按 NUL 分字段，标题允许空格和非 UTF-8 字节。
fn parse(bytes: &[u8]) -> Result<Vec<Value>> {
    let mut branches = Vec::new();
    for line in bytes.split(|&b| b == b'\n').filter(|s| !s.is_empty()) {
        let mut columns = line.splitn(7, |&b| b == 0);
        let mut field = || columns.next().context("Git 分支记录缺少字段");
        let full = std::str::from_utf8(field()?)?;
        let current = field()? == b"*";
        if !field()?.is_empty() {
            continue;
        }
        let upstream = std::str::from_utf8(field()?)?;
        let oid = std::str::from_utf8(field()?)?;
        let date = std::str::from_utf8(field()?)?;
        let subject = String::from_utf8_lossy(field()?);
        let (name, remote) = if let Some(name) = full.strip_prefix("refs/heads/") {
            (name, false)
        } else {
            (
                full.strip_prefix("refs/remotes/")
                    .context("无效 Git 分支引用")?,
                true,
            )
        };
        let time = (!date.is_empty())
            .then(|| date.parse::<i64>())
            .transpose()?;
        branches.push(
            json!({"name":name, "fullName":full, "current":current, "remote":remote,
            "upstream":(!upstream.is_empty()).then_some(upstream), "shortOid":oid,
            "committedAt":time, "subject":subject}),
        );
    }
    if let Some(index) = branches.iter().position(|b| b["current"] == true) {
        branches[..=index].rotate_right(1);
    }
    Ok(branches)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn branch_records() {
        for (input, expected) in [
            ("", json!([])),
            (
                "refs/heads/功能/a\0*\0\0refs/remotes/origin/功能/a\0abc1234\x00123\0中文 标题\n",
                json!([{"name":"功能/a","fullName":"refs/heads/功能/a","remote":false,"current":true,"upstream":"refs/remotes/origin/功能/a","shortOid":"abc1234","committedAt":123,"subject":"中文 标题"}]),
            ),
            (
                "refs/remotes/origin/HEAD\0 \0refs/remotes/origin/main\0\0abc\0\0\nrefs/remotes/origin/main\0 \0\0\0abc\0\0\n",
                json!([{"name":"origin/main","fullName":"refs/remotes/origin/main","remote":true,"current":false,"upstream":null,"shortOid":"abc","committedAt":null,"subject":""}]),
            ),
            (
                "refs/heads/main\0 \0\0\0abc\x0042\0detached\n",
                json!([{"name":"main","fullName":"refs/heads/main","remote":false,"current":false,"upstream":null,"shortOid":"abc","committedAt":42,"subject":"detached"}]),
            ),
        ] {
            assert_eq!(
                Value::Array(parse(input.as_bytes()).unwrap()),
                expected,
                "{input:?}"
            );
        }
        assert!(parse(b"refs/heads/main\0*").is_err());
    }
}
