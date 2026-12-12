# Kestrel

Kestrel 是一款轻量的 **Windows 11 x64 代码编辑器**。打开项目文件夹，就能写代码、搜全文、看 Git 改动、开终端，不用来回切换窗口。

**[下载 Windows 安装包 v0.1.3](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.3)** · [v0.1.3 修复说明](docs/releases/v0.1.3.md)

## 适合什么工作

- **快速回到手头的项目。** 从「最近项目」打开文件夹，恢复上次的标签和布局。按 `Ctrl+K` 找文件和命令，按 `Ctrl+Shift+F` 搜整个项目。
- **大文本也能查。** 打开日志和大文本后，可以直接搜索、浏览；超过默认 50 MiB 的文件，确认后以只读方式打开，避免误改。
- **常用开发操作在一个窗口里。** 装有 Git 时，可在面板里查看差异、暂存和提交。用 `Ctrl+T` 开终端，按 `F5` 运行项目任务。
- **保留自己的用法。** 可调整快捷键、字号、换行和缩放，也可导入 VS Code 主题。配置对应语言服务后，可使用 Go、Python、Java 和 C/C++ 的补全、诊断和跳转。

## 安装与升级

从上方下载 Windows x64 安装器，安装后在开始菜单打开 Kestrel，选择「打开文件夹」。安装包未签名，Windows 可能提示发布者未知；请从项目 Release 下载。

如果已安装 [Qt 版](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.1)，先保存并关闭旧窗口，再运行安装器。Rust 版首次启动会迁入可识别的设置和会话，并沿用已安装的语言服务。

## 性能：Rust 对比 Qt

打开项目时，Rust 候选的 P95 耗时比 Qt 候选短 **46%**；打开 32 MiB 文本后，主进程稳定工作集少 **49%**。

| 指标 | Rust 0.1.3 候选 | Qt 优化候选 |
| --- | ---: | ---: |
| 打开项目：标题可见 P50 / P95 | 101.6 / 124.0 ms | 190.6 / 229.7 ms |
| 打开 32 MiB 文本：正文可见 P50 / P95 | 222.1 / 317.8 ms | 367.4 / 493.8 ms |
| 打开项目：主进程稳定工作集 | 43.63 MiB | 84.31 MiB |
| 打开 32 MiB 文本：主进程稳定工作集 | 44.21 MiB | 86.30 MiB |
| 打开 32 MiB 文本：含子进程的峰值工作集 | 83.31 MiB | 115.88 MiB |

2026-12-12 同机测试（Windows 11、i7-12700H、相同窗口尺寸和项目）。Qt 用 Release 探针测量，Rust 用 0.1.3 候选构建。每版每场景测 40 次启动：P50 是中位数，约 95% 的样本在 P95 耗时内完成。内存取 5 次测量的中位数。

[复测启动、正文显示和内存，并与 Winc 对照](docs/性能对照.md)

## 从源码构建

准备 Rust MSVC 工具链、Visual Studio 2022 Build Tools（MSVC x64 和 Windows SDK）、Git 和 PowerShell 7。

```powershell
pwsh -NoProfile -File tools/dev.ps1 -Preset win-release -Deploy
.\dist\app-rust\kestrel.exe
```

[`dev`](https://github.com/biaoxing-github/Kestrel/tree/dev) 是默认 Rust 开发分支，[`qt`](https://github.com/biaoxing-github/Kestrel/tree/qt) 保留 Qt 版。另见 [Windows 打包](packaging/windows/README.md)和[第三方组件与许可](third_party/VERSIONS.md)。
