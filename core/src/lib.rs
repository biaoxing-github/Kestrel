//! Kestrel 后台核心：由 C++ 主程序以静态库方式链接。
//!
//! 跨语言接口全部在 `bridge.rs`；其余模块是不依赖 C++ 的纯 Rust 逻辑，可直接 `cargo test`。

pub mod disk_snapshot;
pub mod exclude;
pub mod fuzzy;
pub mod git;
pub mod hub;
pub mod jsonc;
pub mod lsp;
mod proc;
mod process_tree;
pub mod search;
pub mod tasks;
pub mod term;
pub mod textio;
pub mod theme;
pub mod watch;

// 桥接模块引用了 C++ 侧符号（Waker），纯 Rust 的测试二进制无法链接，测试时排除。
#[cfg(all(not(test), feature = "qt-bridge"))]
mod bridge;
