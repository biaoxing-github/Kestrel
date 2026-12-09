//! 面板候选的字符缓存与统一排序；匹配算法仍是原样nucleo-matcher。
use std::collections::HashMap;

use super::atom;
use super::result::{Entry, Kind, Row, Snapshot};
use nucleo_matcher::{Config, Matcher, Utf32Str};

enum Text {
    Ascii(Vec<u8>),
    Unicode { chars: Vec<char>, offsets: Vec<u32> },
}

/// 下标始终映射回原title；路径替换只改变同宽分隔符。
struct Candidate {
    entry: Entry,
    text: Text,
    basename: usize,
    revision: u64,
    matched: Option<Matched>,
}

struct Matched {
    direct: bool,
    score: u16,
    positions: Vec<u32>,
}

impl Candidate {
    fn new(entry: Entry) -> Self {
        let title = if entry.kind == Kind::File {
            entry.title.replace('\\', "/")
        } else {
            entry.title.clone()
        };
        let basename = title.rfind('/').map_or(0, |i| title[..=i].chars().count());
        let text = if title.is_ascii() {
            Text::Ascii(title.into_bytes())
        } else {
            let mut offset = 0;
            let (chars, offsets) = title
                .chars()
                .map(|ch| {
                    let start = offset;
                    offset += ch.len_utf16() as u32;
                    (ch, start)
                })
                .unzip();
            Text::Unicode { chars, offsets }
        };
        Self {
            entry,
            text,
            basename,
            revision: 0,
            matched: None,
        }
    }

    fn matches(
        &self,
        pattern: &nucleo_matcher::pattern::Atom,
        matcher: &mut Matcher,
        indices: &mut Vec<u32>,
        start: usize,
        direct: bool,
    ) -> Option<Matched> {
        indices.clear();
        let haystack = match &self.text {
            Text::Ascii(bytes) => Utf32Str::Ascii(&bytes[start..]),
            Text::Unicode { chars, .. } => Utf32Str::Unicode(&chars[start..]),
        };
        let score = pattern.indices(haystack, matcher, indices)?;
        let positions = indices
            .iter()
            .map(|&i| match &self.text {
                Text::Ascii(_) => i + start as u32,
                Text::Unicode { offsets, .. } => offsets[i as usize + start],
            })
            .collect();
        Some(Matched {
            direct,
            score,
            positions,
        })
    }
}

/// 单个会话只缓存最新查询；revision只随文字变化，源追加不重算旧候选。
pub(super) struct Batch {
    candidates: Vec<Candidate>,
    explicit: usize,
    cursor: usize,
    pub query: String,
    pub generation: u64,
    revision: u64,
    plain: nucleo_matcher::pattern::Atom,
    path: nucleo_matcher::pattern::Atom,
    path_query: bool,
    matcher: Matcher,
    indices: Vec<u32>,
}

impl Batch {
    pub fn new() -> Self {
        Self {
            candidates: Vec::new(),
            explicit: 0,
            cursor: 0,
            query: String::new(),
            generation: 0,
            revision: 1,
            plain: atom(""),
            path: atom(""),
            path_query: false,
            matcher: Matcher::new(Config::DEFAULT.match_paths()),
            indices: Vec::new(),
        }
    }

    pub fn query(&mut self, generation: u64, query: String, entries: Vec<Entry>) {
        let files = self.candidates.split_off(self.explicit);
        let mut old: HashMap<_, _> = self
            .candidates
            .drain(..)
            .map(|candidate| (candidate.entry.id.clone(), candidate))
            .collect();
        for entry in entries {
            let mut candidate = match old.remove(&entry.id) {
                Some(c) if c.entry.kind == entry.kind && c.entry.title == entry.title => c,
                _ => Candidate::new(entry.clone()),
            };
            candidate.entry = entry;
            self.candidates.push(candidate);
        }
        self.explicit = self.candidates.len();
        self.candidates.extend(files);
        self.cursor = 0;
        self.generation = generation;
        if self.query != query {
            self.revision += 1;
            self.plain = atom(&query);
            self.path = atom(&query.replace('\\', "/"));
            self.path_query = query.contains(['/', '\\']);
            self.query = query;
        }
    }

    pub fn append(&mut self, title: String, path: String) {
        self.candidates.push(Candidate::new(Entry {
            id: format!("file:{title}"),
            kind: Kind::File,
            title,
            path: Some(path),
        }));
    }

    pub fn pending(&self) -> bool {
        self.cursor < self.candidates.len()
    }

    /// 每次只推进一个候选，外层负责批次/时间片和取消观察。
    pub fn step(&mut self) {
        let c = &mut self.candidates[self.cursor];
        self.cursor += 1;
        if c.revision == self.revision {
            return;
        }
        c.revision = self.revision;
        c.matched = if self.query.is_empty() {
            Some(Matched {
                direct: true,
                score: 0,
                positions: Vec::new(),
            })
        } else if c.entry.kind != Kind::File {
            c.matches(&self.plain, &mut self.matcher, &mut self.indices, 0, true)
        } else if self.path_query {
            c.matches(&self.path, &mut self.matcher, &mut self.indices, 0, true)
        } else {
            c.matches(
                &self.path,
                &mut self.matcher,
                &mut self.indices,
                c.basename,
                true,
            )
            .or_else(|| c.matches(&self.path, &mut self.matcher, &mut self.indices, 0, false))
        };
    }

    pub fn snapshot(&self) -> Snapshot {
        let mut rows: Vec<_> = self
            .candidates
            .iter()
            .enumerate()
            .filter(|(_, c)| c.revision == self.revision && c.matched.is_some())
            .collect();
        rows.sort_by(|&(ia, a), &(ib, b)| {
            let ma = a.matched.as_ref().expect("已过滤未命中项");
            let mb = b.matched.as_ref().expect("已过滤未命中项");
            let source_order = || match (ia < self.explicit, ib < self.explicit) {
                (true, true) => ia.cmp(&ib),
                (false, false) => a.entry.title.cmp(&b.entry.title),
                (true, false) => std::cmp::Ordering::Less,
                (false, true) => std::cmp::Ordering::Greater,
            };
            if self.query.is_empty() {
                source_order()
            } else {
                mb.direct
                    .cmp(&ma.direct)
                    .then_with(|| mb.score.cmp(&ma.score))
                    .then_with(source_order)
            }
        });
        let items = rows
            .into_iter()
            .map(|(_, c)| {
                let matched = c.matched.as_ref().expect("已过滤未命中项");
                Row {
                    entry: c.entry.clone(),
                    positions: matched.positions.clone(),
                }
            })
            .collect();
        Snapshot::new(items)
    }
}

/// 公开fzf输入及手工下标只验证本项目排序契约，不生成第三方算法期望。
#[cfg(test)]
pub(super) fn assert_contract_cases() {
    // 排序样例改写自junegunn/fzf的TestFuzzyMatch（MIT）。
    // Copyright (c) 2013-2026 Junegunn Choi；完整许可见third_party/licenses/fzf-MIT.txt。
    use Kind::{Command, File, Theme};
    for (query, rows, expected) in [
        (
            "fbb",
            vec![
                (Command, "foo barbaz"),
                (Command, "fooBarBaz"),
                (Command, "foo bar baz"),
            ],
            vec![
                ("2", vec![0, 4, 8]),
                ("1", vec![0, 3, 6]),
                ("0", vec![0, 4, 7]),
            ],
        ),
        (
            "editor",
            vec![(File, "editor/helpers.rs"), (File, "src/editor.rs")],
            vec![("1", vec![4, 5, 6, 7, 8, 9]), ("0", vec![0, 1, 2, 3, 4, 5])],
        ),
        (
            "中v",
            vec![(File, "src/😀中文View.cpp")],
            vec![("0", vec![6, 8])],
        ),
        (
            "src\\ed",
            vec![(File, "src\\Editor.rs")],
            vec![("0", vec![0, 1, 2, 3, 4, 5])],
        ),
        (
            "save",
            vec![(Theme, "save"), (Command, "save"), (File, "save")],
            vec![
                ("0", vec![0, 1, 2, 3]),
                ("1", vec![0, 1, 2, 3]),
                ("2", vec![0, 1, 2, 3]),
            ],
        ),
        (
            "",
            vec![(Command, "a"), (Theme, "b")],
            vec![("0", vec![]), ("1", vec![])],
        ),
        ("none", vec![(Command, "save")], vec![]),
    ] {
        let mut batch = Batch::new();
        batch.query(
            1,
            query.into(),
            rows.into_iter()
                .enumerate()
                .map(|(i, (kind, title))| Entry {
                    id: i.to_string(),
                    kind,
                    title: title.into(),
                    path: (kind == File).then(|| title.into()),
                })
                .collect(),
        );
        while batch.pending() {
            batch.step();
        }
        let snapshot = batch.snapshot();
        let page = snapshot.page(0, 128);
        let got: Vec<_> = page
            .iter()
            .map(|v| (v.entry.id.as_str(), v.positions.clone()))
            .collect();
        assert_eq!(got, expected, "查询{query}");
    }
    let mut batch = Batch::new();
    batch.append("z.rs".into(), "D:/z.rs".into());
    batch.append("a.rs".into(), "D:/a.rs".into());
    for (generation, query, title, path, expected) in [
        (1, "save", "save", "D:/one", vec!["x"]),
        (2, "save", "other", "D:/two", vec![]),
        (
            3,
            "",
            "other",
            "D:/two",
            vec!["x", "file:a.rs", "file:z.rs"],
        ),
    ] {
        batch.query(
            generation,
            query.into(),
            vec![Entry {
                id: "x".into(),
                kind: File,
                title: title.into(),
                path: Some(path.into()),
            }],
        );
        while batch.pending() {
            batch.step();
        }
        let snapshot = batch.snapshot();
        let page = snapshot.page(0, 128);
        if generation == 3 {
            assert_eq!(page[0].entry.path.as_deref(), Some("D:/two"));
        }
        let got: Vec<_> = page.iter().map(|v| v.entry.id.as_str()).collect();
        assert_eq!(got, expected, "候选/查询变化的缓存失效");
    }
    batch.query(
        4,
        "".into(),
        (0..201)
            .map(|i| Entry {
                id: i.to_string(),
                kind: Command,
                title: "item".into(),
                path: None,
            })
            .collect(),
    );
    while batch.pending() {
        batch.step();
    }
    assert_eq!(batch.snapshot().total(), 203);
}
