# Windows 安装包

更新：2026-12-12；执行者：Devil。

在已有 Windows 构建环境中执行：

```powershell
pwsh -NoProfile -File tools/package.ps1 -Iscc 'C:\tools\Inno Setup 6\ISCC.exe'
```

也可设置当前进程的 `KESTREL_ISCC`，或将 ISCC 放在 PATH。脚本不会下载或安装构建工具。Inno Setup **6.7.4** 的固定下载地址和 SHA256 在本目录 `toolchain.json`；下载后用 `Get-FileHash -Algorithm SHA256` 核对。

默认打包 Rust，从 `rust-ui/Cargo.toml` 读取版本。打包重建 `dist/app-rust`，收集主程序、图标及应用本地运行库，生成：

- `dist/installer/Kestrel-0.1.4-windows-x64-setup.exe`（文件名跟随项目版本）；
- `dist/deployment-rust-manifest.json`（实际部署文件、大小、版本）。

若需 Qt 回退包，指定 `-Ui Qt`；它使用 `CMakeLists.txt` 版本和 `dist/app`，不覆盖 Rust 0.1.4 包。

不打包构建目录中的 probe、PDB 或用户数据，不修改历史 `dist` 根文件。Qt 6.8.3 的插件排除依赖 `--verbose 1`；不能改成 `--verbose 0` 或 `--list` 后把输出当作实际部署结果，原因见 `third_party/VERSIONS.md`。

## 安装和卸载

- Windows 11 x64，当前用户安装。首次安装默认 `%LOCALAPPDATA%\Programs\Kestrel`；升级沿用原安装目录和已有入口。本机已从 Qt 0.1.0 原位升级到 Rust 0.1.2。
- 默认添加“打开方式”及经典文件/目录/目录背景右键菜单，不接管默认应用。桌面快捷方式默认不选；重装取消选项会移除对应产品登记。
- 运行中安装/卸载会提示先保存并正常退出；安装器不结束 Kestrel 或语言服务进程。
- 默认卸载保留设置、会话、备份、日志和语言服务。交互卸载可单独勾选清除 `%LOCALAPPDATA%\Kestrel\servers`，静默卸载始终保留。用户项目和 `.kestrel/tasks.json` 不动。
- Rust 首次启动只读迁入 Qt 会话及设置，使用独立的 `%LOCALAPPDATA%\Kestrel Rust` 保存新资料。语言服务沿用两版共享的 `%LOCALAPPDATA%\Kestrel\servers`。
- 安装目录中用户新增的未知文件保留；实际占用或清理失败报告路径，不记为成功。

安装/卸载日志用 Inno 的 `/LOG="绝对日志路径"` 写在安装目录之外。本次 Rust 原位升级与启动实测见项目 `verification.md`；Rust 干净机安装及卸载仍按开发方案 4.13.6.5 验收。

## 发布附件

Rust 安装包未签名。安装后可在程序目录查看 `THIRD-PARTY-NOTICES.txt` 和 `licenses/`，其中包括 Windows x64 锁定构建依赖、编辑内核和图标的许可原文。发布页同时提供未修改的 `nucleo-matcher-0.3.1.crate` 源码。

中文向导文件完整取自 `jrsoftware/issrc@c2913c993858a781fcb455bac8b8949c1c366cb8`（tag `is-6_7_4`）的 `Files/Languages/Unofficial/ChineseSimplified.isl`，保留维护者头；Inno 原许可位于 `third_party/licenses/Inno-Setup.txt`。Inno 编译器当前显示 `Non-commercial use only`，商业用途的许可决定在外部分发前单独处理，本脚本不购买或激活工具。
