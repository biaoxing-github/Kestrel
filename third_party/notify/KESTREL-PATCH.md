# Kestrel 的 notify 9.0.0 补丁

日期：2026-12-04；执行者：Devil；上游 https://github.com/notify-rs/notify，crates.io 9.0.0，CC0-1.0（LICENSE-CC0）。

只修改 `src/windows.rs` 的 `dispatch_notifications`：同一个 Windows 完成通知缓冲中，同一订阅相邻的 OLD_NAME / NEW_NAME 以 `RenameMode::Both` 发出；未配对项继续原样 From/To。文件订阅不合并，不跨完成缓冲猜测关联。

Kestrel 使用工作区/外部父目录的目录订阅，并启用 `with_windows_extended_information(true)`，避免默认 create 通知为了判断类型查询文件属性；事件载荷仍不带 isDir。其余源码保持上游版本。升级 notify 时应优先采用上游等效实现并移除此补丁。
