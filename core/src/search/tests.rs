use super::*;
use std::fs;

// 测试目录由进程号与递增序号区分；退出只删除本例创建的目录。
struct Temp(PathBuf);
impl Temp {
    fn new() -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let path = std::env::temp_dir().join(format!(
            "kestrel-search-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir(&path).unwrap();
        Self(path)
    }
    fn write(&self, path: &str, bytes: impl AsRef<[u8]>) {
        let path = self.0.join(path);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, bytes).unwrap();
    }
}
impl Drop for Temp {
    fn drop(&mut self) {
        fs::remove_dir_all(&self.0).unwrap();
    }
}

#[test]
fn unicode_ranges_preview_and_matching_options() {
    let temp = Temp::new();
    let unicode = "😀 猫 猫 cat CAT scatter\r\n";
    for (text, query, regex, case, word, expected) in [
        (
            unicode,
            "猫",
            false,
            false,
            false,
            vec![vec![[3, 4], [5, 6]]],
        ),
        (unicode, "cat", false, true, true, vec![vec![[7, 10]]]),
        (
            unicode,
            "c.t",
            true,
            false,
            true,
            vec![vec![[7, 10], [11, 14]]],
        ),
        (unicode, "c.t", false, false, false, vec![]),
        (
            "foo\r\nbar foo\r\n",
            "foo$",
            true,
            true,
            false,
            vec![vec![[0, 3]], vec![[4, 7]]],
        ),
    ] {
        temp.write("input.txt", text);
        let opts = Options {
            query: query.into(),
            regex,
            case_sensitive: case,
            whole_word: word,
            ..Default::default()
        };
        let mut ranges = Vec::new();
        let stats = run(&temp.0, &opts, &AtomicBool::new(false), |packet| {
            if let Packet::Hits(files) = packet {
                ranges.extend(
                    files
                        .into_iter()
                        .flat_map(|f| f.hits.into_iter().map(|h| h.ranges)),
                );
            }
        })
        .unwrap();
        assert_eq!(stats.hits, expected.len(), "{query}");
        assert_eq!(ranges, expected, "{query}");
    }
    let opts = Options {
        query: "needle".into(),
        ..Default::default()
    };
    let text = format!("{}needle{}", "猫".repeat(350), "z".repeat(400));
    let hit = line_hit(&matcher(&opts).unwrap(), 1, text.as_bytes())
        .unwrap()
        .unwrap();
    assert_eq!(hit.col, 1050);
    assert_eq!(hit.text.chars().count(), 300);
    assert_eq!(hit.ranges, [[30, 36]]);
}

#[test]
fn walk_rules_shared_by_search_and_file_list() {
    let temp = Temp::new();
    for path in [
        "keep/a.rs",
        "keep/b.py",
        "skip/a.rs",
        "ignored.rs",
        ".hidden.rs",
        "target/a.rs",
    ] {
        temp.write(path, "needle\n");
    }
    temp.write(".gitignore", "ignored.rs\n");
    for (include, exclude, expected) in [
        ("*.rs", "skip/**", vec!["keep/a.rs"]),
        ("*.rs,*.py", "skip/**", vec!["keep/a.rs", "keep/b.py"]),
    ] {
        let opts = Options {
            query: "needle".into(),
            include: include.into(),
            exclude: exclude.into(),
            excludes: vec!["target".into()],
            ..Default::default()
        };
        let mut paths = Vec::new();
        run(
            &temp.0,
            &opts,
            &AtomicBool::new(false),
            |packet| match packet {
                Packet::Hits(files) => paths.extend(files.into_iter().map(|f| f.path)),
                Packet::Error(error) => panic!("{error}"),
            },
        )
        .unwrap();
        paths.sort();
        let mut listed: Vec<_> = walker(&temp.0, &opts)
            .unwrap()
            .build()
            .map(Result::unwrap)
            .filter(|e| e.file_type().is_some_and(|t| t.is_file()))
            .map(|e| {
                e.path()
                    .strip_prefix(&temp.0)
                    .unwrap()
                    .to_string_lossy()
                    .replace('\\', "/")
            })
            .collect();
        listed.sort();
        let expected: Vec<String> = expected.into_iter().map(str::to_owned).collect();
        assert_eq!((paths, listed), (expected.clone(), expected));
    }
}

#[test]
fn binary_utf16_batch_limit_and_cancellation() {
    let temp = Temp::new();
    temp.write("binary", b"\0needle\n");
    let utf16: Vec<u8> = [0xff, 0xfe]
        .into_iter()
        .chain("猫 needle\r\n".encode_utf16().flat_map(u16::to_le_bytes))
        .collect();
    temp.write("utf16", utf16);
    let opts = Options {
        query: "needle".into(),
        ..Default::default()
    };
    let mut got = Vec::new();
    let stats = run(&temp.0, &opts, &AtomicBool::new(false), |p| {
        if let Packet::Hits(batch) = p {
            got.extend(batch);
        }
    })
    .unwrap();
    assert_eq!(stats.hits, 1);
    assert_eq!(got[0].path, "utf16");
    assert_eq!(got[0].hits[0].col, 4);
    temp.write("many", "needle\n".repeat(LIMIT + 10));
    let mut count = 0;
    let stats = run(&temp.0, &opts, &AtomicBool::new(false), |p| {
        if let Packet::Hits(batch) = p {
            let n: usize = batch.iter().map(|f| f.hits.len()).sum();
            assert!(n <= BATCH);
            count += n;
        }
    })
    .unwrap();
    assert_eq!(count, LIMIT);
    assert!(stats.truncated);
    let cancel = AtomicBool::new(false);
    let mut batches = 0;
    run(&temp.0, &opts, &cancel, |_| {
        batches += 1;
        cancel.store(true, Ordering::Relaxed);
    })
    .unwrap();
    assert_eq!(batches, 1);
}
