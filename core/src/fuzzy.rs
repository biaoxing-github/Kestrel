//! 复用 nucleo-matcher 的最优对齐；这里只负责 QString 边界与复用临时内存。
use nucleo_matcher::pattern::{Atom, AtomKind, CaseMatching, Normalization};
use nucleo_matcher::{Config, Matcher, Utf32Str};
use std::cell::RefCell;

mod batch;
#[cfg(not(test))]
mod catalog;
pub(crate) mod result;
#[cfg(not(test))]
pub(crate) use catalog::Catalog;

struct Scratch {
    matcher: Matcher,
    pattern: Vec<u16>,
    atom: Atom,
    text: Vec<char>,
    ascii: Vec<u8>,
    utf16_offsets: Vec<u32>,
    indices: Vec<u32>,
}
impl Scratch {
    fn new() -> Self {
        Self {
            matcher: Matcher::new(Config::DEFAULT.match_paths()),
            pattern: Vec::new(),
            atom: atom(""),
            text: Vec::new(),
            ascii: Vec::new(),
            utf16_offsets: Vec::new(),
            indices: Vec::new(),
        }
    }
    fn score(&mut self, pattern: &[u16], text: &[u16]) -> (i32, Vec<u32>) {
        if pattern.is_empty() {
            return (0, Vec::new());
        }
        if self.pattern != pattern {
            self.pattern.clear();
            self.pattern.extend_from_slice(pattern);
            self.atom = atom(&String::from_utf16_lossy(pattern));
        }
        self.indices.clear();
        // 使用上游 ASCII 快路径；路径列表中 ASCII 占多数，不构造 UTF-32 及下标映射。
        let ascii = text.iter().all(|&c| c < 128);
        let haystack = if ascii {
            self.ascii.clear();
            self.ascii.extend(text.iter().map(|&c| c as u8));
            Utf32Str::Ascii(&self.ascii)
        } else {
            self.text.clear();
            self.utf16_offsets.clear();
            let mut offset = 0;
            for ch in char::decode_utf16(text.iter().copied()) {
                let width = ch.as_ref().map_or(1, |c| c.len_utf16()) as u32;
                self.text.push(ch.unwrap_or(char::REPLACEMENT_CHARACTER));
                self.utf16_offsets.push(offset);
                offset += width;
            }
            Utf32Str::Unicode(&self.text)
        };
        let Some(score) = self
            .atom
            .indices(haystack, &mut self.matcher, &mut self.indices)
        else {
            return (-1, Vec::new());
        };
        (
            i32::from(score),
            self.indices
                .iter()
                .map(|&i| {
                    if ascii {
                        i
                    } else {
                        self.utf16_offsets[i as usize]
                    }
                })
                .collect(),
        )
    }
}
fn atom(pattern: &str) -> Atom {
    // 原接口把空格、^、$ 等当普通字符，不引入查询语法或去音符语义。
    Atom::new(
        pattern,
        CaseMatching::Ignore,
        Normalization::Never,
        AtomKind::Fuzzy,
        false,
    )
}
pub fn score(pattern: &[u16], text: &[u16]) -> (i32, Vec<u32>) {
    thread_local! {
        static SCRATCH: RefCell<Scratch> = RefCell::new(Scratch::new());
    }
    SCRATCH.with_borrow_mut(|scratch| scratch.score(pattern, text))
}

#[cfg(test)]
mod tests {
    #[test]
    fn adapts_utf16_indices_and_literal_queries() {
        // 独立手工下标：代理对占两个 UTF-16 单元；失败后不能遗留前一次高亮。
        for (pattern, text, positions) in [
            ("中v", "😀中文View.cpp", Some(vec![2, 4])),
            ("e\u{301}", "e\u{301}.py", Some(vec![0, 1])),
            ("^a", "a^A", Some(vec![1, 2])),
            ("ab", "a___ab", Some(vec![4, 5])),
            ("", "anything", Some(vec![])),
            ("zzz", "EditorView.cpp", None),
        ] {
            let (score, hits) = super::score(
                &pattern.encode_utf16().collect::<Vec<_>>(),
                &text.encode_utf16().collect::<Vec<_>>(),
            );
            match positions {
                Some(expected) => {
                    assert!(score >= 0);
                    assert_eq!(hits, expected);
                }
                None => {
                    assert_eq!(score, -1);
                    assert!(hits.is_empty());
                }
            }
        }
        super::batch::assert_contract_cases();
    }
}
