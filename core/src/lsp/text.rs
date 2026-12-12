use serde_json::{Value, json};
use std::sync::Arc;

/// 单线程正文与行首字节索引；CRLF 只算一个换行。
pub(super) struct Text {
    pub version: i32,
    /// Git 读同一版本只借用正文；只有快照尚未释放时的编辑才分离副本。
    pub value: Arc<String>,
    starts: Vec<usize>,
}

fn line_starts(text: &str) -> impl Iterator<Item = usize> + '_ {
    let bytes = text.as_bytes();
    text.match_indices(['\r', '\n'])
        .filter_map(move |(i, eol)| {
            if eol == "\r" && bytes.get(i + 1) == Some(&b'\n') {
                None
            } else {
                Some(i + 1)
            }
        })
}

impl Text {
    pub fn new(version: i32, value: Vec<u8>) -> Self {
        let value = String::from_utf8(value).expect("Scintilla 正文为 UTF-8");
        let starts = std::iter::once(0).chain(line_starts(&value)).collect();
        Self {
            version,
            value: Arc::new(value),
            starts,
        }
    }

    fn position(&self, byte: usize) -> Value {
        let line = self.starts.partition_point(|&start| start <= byte) - 1;
        let character = self.value[self.starts[line]..byte].encode_utf16().count();
        json!({"line":line,"character":character})
    }

    pub fn replacement(&self, next: &Text) -> Value {
        json!({"range":{"start":{"line":0,"character":0},"end":self.position(self.value.len())},"text":next.value.as_str()})
    }

    /// 先在旧正文算 UTF-16 范围，再替换正文和受影响的行索引。
    pub fn edit(
        &mut self,
        version: i32,
        start: usize,
        deleted: usize,
        insert: &[u8],
        incremental: bool,
    ) -> Option<Value> {
        assert_eq!(version, self.version + 1, "镜像不能漏掉字节编辑");
        let insert = std::str::from_utf8(insert).expect("Scintilla 插入文本为 UTF-8");
        let end = start + deleted;
        let bytes = self.value.as_bytes();
        let between_crlf =
            |pos: usize| pos > 0 && bytes[pos - 1] == b'\r' && bytes.get(pos) == Some(&b'\n');
        let change = incremental.then(|| {
            // LSP 无法表达 CRLF 中间的位置；扩范围并带回未被删除的半个换行。
            let from = start - usize::from(between_crlf(start));
            let to = end + usize::from(between_crlf(end));
            let text = [&self.value[from..start], insert, &self.value[end..to]].concat();
            json!({"range":{"start":self.position(from),"end":self.position(to)},"text":text})
        });
        // 编辑可拆开或拼入 CRLF，因此连同相邻字节一起重新索引。
        let first = self
            .starts
            .partition_point(|&p| p <= start.saturating_sub(1));
        let last = self.starts.partition_point(|&p| p <= end + 1);
        let scan_from = self.starts[first - 1];
        let tail = self.starts.get(last).copied();
        let shift = |p| p - deleted + insert.len();
        Arc::make_mut(&mut self.value).replace_range(start..end, insert);
        let scan_to = tail.map_or(self.value.len(), shift);
        let starts: Vec<_> = line_starts(&self.value[scan_from..scan_to])
            .map(|p| scan_from + p)
            .filter(|&p| tail.is_none() || p < scan_to)
            .collect();
        for p in &mut self.starts[last..] {
            *p = shift(*p);
        }
        self.starts.splice(first..last, starts);
        self.version = version;
        change
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sequential_edits_use_old_utf16_positions_and_preserve_crlf() {
        let mut mirror = Text::new(1, "中😀\r\n第二行\nend".as_bytes().into());
        let git_snapshot = mirror.value.clone();
        let changes = [
            mirror.edit(2, 7, 0, b"x", true).unwrap(),
            mirror.edit(3, 8, 2, b"", true).unwrap(),
            mirror.edit(4, 14, 0, "🙂".as_bytes(), true).unwrap(),
        ];
        assert_eq!(git_snapshot.as_str(), "中😀\r\n第二行\nend");
        assert_eq!(
            (changes, mirror.value.as_str(), mirror.version),
            (
                [
                    json!({"range":{"start":{"line":0,"character":3},"end":{"line":0,"character":3}},"text":"x"}),
                    json!({"range":{"start":{"line":0,"character":4},"end":{"line":1,"character":0}},"text":""}),
                    json!({"range":{"start":{"line":0,"character":6},"end":{"line":0,"character":6}},"text":"🙂"}),
                ],
                "中😀x第二🙂行\nend",
                4
            )
        );
    }
}
