//! Kestrel 的 Rust/CPUI 工作台入口。
#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

fn main() -> anyhow::Result<()> {
    kestrel_rust_ui::run()
}
