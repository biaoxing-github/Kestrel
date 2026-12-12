//! Kestrel 的 Rust/CPUI 工作台入口。
#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

fn main() -> anyhow::Result<()> {
    if let Err(error) = kestrel_rust_ui::run() {
        // 发布版没有控制台；迁移和次进程转发失败都必须能看到原因。
        use windows_sys::Win32::UI::WindowsAndMessaging::{MB_ICONERROR, MessageBoxW};
        let body: Vec<_> = format!("{error:#}").encode_utf16().chain([0]).collect();
        let title: Vec<_> = "Kestrel 无法启动".encode_utf16().chain([0]).collect();
        unsafe {
            MessageBoxW(
                std::ptr::null_mut(),
                body.as_ptr(),
                title.as_ptr(),
                MB_ICONERROR,
            )
        };
        return Err(error);
    }
    Ok(())
}
