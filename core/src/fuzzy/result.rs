//! 完整结果仅由清单线程持有；事件只带元数据或最多一页行。
use std::collections::HashMap;

use serde::Deserialize;

/// 仅三类数据源；动作、图标和快捷键由Qt按id关联。
#[derive(Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Kind {
    Command,
    Theme,
    File,
}

#[derive(Clone, Deserialize)]
pub struct Entry {
    pub id: String,
    pub kind: Kind,
    pub title: String,
    pub path: Option<String>,
}

#[derive(Clone)]
pub struct Row {
    pub entry: Entry,
    pub positions: Vec<u32>,
}

pub(crate) struct Snapshot {
    rows: Vec<Row>,
    by_id: HashMap<String, u32>,
}
impl Snapshot {
    pub fn new(rows: Vec<Row>) -> Self {
        let by_id = rows
            .iter()
            .enumerate()
            .map(|(i, row)| (row.entry.id.clone(), i as u32))
            .collect();
        Self { rows, by_id }
    }
    pub fn total(&self) -> u32 {
        self.rows.len() as u32
    }
    pub fn page(&self, start: u32, count: u32) -> Vec<Row> {
        let start = (start as usize).min(self.rows.len());
        let end = (start + count.min(128) as usize).min(self.rows.len());
        self.rows[start..end].to_vec()
    }
    pub fn locate(&self, id: &str) -> Option<u32> {
        self.by_id.get(id).copied()
    }
}

pub struct SnapshotInfo {
    pub session: u64,
    pub generation: u64,
    pub snapshot: u64,
    pub total: u32,
    pub query: String,
    pub done: bool,
    pub error: String,
}
#[cfg(not(test))]
pub struct Page {
    pub session: u64,
    pub generation: u64,
    pub snapshot: u64,
    pub request: u64,
    pub start: u32,
    pub total: u32,
    pub stale: bool,
    pub rows: Vec<Row>,
}
#[cfg(not(test))]
pub struct Location {
    pub session: u64,
    pub generation: u64,
    pub snapshot: u64,
    pub request: u64,
    pub stale: bool,
    pub found: bool,
    pub row: u32,
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn bounded_ranges_and_id_lookup_keep_the_complete_snapshot() {
        let snapshot = Snapshot::new(
            (0..257)
                .map(|i| Row {
                    entry: Entry {
                        id: i.to_string(),
                        kind: Kind::Command,
                        title: "item".into(),
                        path: None,
                    },
                    positions: Vec::new(),
                })
                .collect(),
        );
        for (start, count, expected) in [
            (0, 1000, (0..128).collect::<Vec<_>>()),
            (128, 128, (128..256).collect()),
            (256, 128, vec![256]),
            (257, 128, vec![]),
            (u32::MAX, u32::MAX, vec![]),
            (0, 0, vec![]),
        ] {
            let got: Vec<_> = snapshot
                .page(start, count)
                .iter()
                .map(|row| row.entry.id.parse::<u32>().unwrap())
                .collect();
            assert_eq!(got, expected, "范围{start}/{count}");
        }
        assert_eq!(
            (
                snapshot.total(),
                snapshot.locate("256"),
                snapshot.locate("missing")
            ),
            (257, Some(256), None)
        );
    }
}
