//! 已编译的 gitignore 风格排除规则；匹配时只访问内存，不读目录或配置文件。

use anyhow::Result;
use ignore::gitignore::{Gitignore, GitignoreBuilder};
use std::path::Path;

pub struct Excludes(Gitignore);

impl Excludes {
    pub fn new<'a>(root: &Path, patterns: impl IntoIterator<Item = &'a str>) -> Result<Self> {
        let mut builder = GitignoreBuilder::new(root);
        for pattern in patterns {
            builder.add_line(None, pattern)?;
        }
        Ok(Self(builder.build()?))
    }

    // 调用方按目录层级逐项过滤，被排除目录的子树无需重复遍历。
    pub fn is_excluded(&self, path: &Path, is_dir: bool) -> bool {
        self.0.matched(path, is_dir).is_ignore()
    }

    // UI 传相对路径；先补齐根目录，避免与根目录末尾同名的路径前缀被误剥离。
    pub fn is_relative_excluded(&self, path: &Path, is_dir: bool) -> bool {
        self.is_excluded(&self.0.path().join(path), is_dir)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gitignore_patterns_match_files_and_directories() {
        for (pattern, path, is_dir, expected) in [
            ("**/target", "target", true, true),
            ("**/target", "nested/target", true, true),
            ("**/target", "target.rs", false, false),
            ("build/**", "build/out/app.exe", false, true),
            ("build/**", "build/obj", true, true),
            ("build/**", "nested/build/app.exe", false, false),
            ("*.pyc", "cache/main.pyc", false, true),
            ("*.pyc", "main.py", false, false),
            ("/cache/", "cache", true, true),
            ("/cache/", "cache", false, false),
            ("/cache/", "nested/cache", true, false),
        ] {
            let root = std::env::temp_dir().join("kestrel-excludes");
            let matcher = Excludes::new(&root, [pattern]).unwrap();
            assert_eq!(
                matcher.is_relative_excluded(Path::new(path), is_dir),
                expected,
                "{pattern}: {path}"
            );
        }
    }
}
