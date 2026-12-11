# Kestrel

Kestrel 是一款面向 **Windows 11 x64** 的原生代码编辑器。打开项目文件夹，就能在一个窗口里改代码、查找文件、查看 Git 改动、开终端和运行任务。

**[Kestrel v0.1.2 · Windows x64 下载与发布说明](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.2)** · [Qt 旧版 v0.1.1](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.1)

v0.1.2 默认使用 **Rust 工作台 + Rust 后台服务**。界面延续 Qt 版的布局和交互，运行不需要 Qt；编辑内核仍是原生 Scintilla，语法高亮使用 Lexilla。

## 打开项目后能做什么

| 想做什么 | 从哪里开始 |
| --- | --- |
| 在项目里找文件或命令 | `Ctrl+K` 打开命令面板，输入文件名的一部分或动作名称；用 `Ctrl+Shift+O` 回到最近项目。 |
| 在当前文件里定位或替换 | `Ctrl+F` 查找，`Ctrl+H` 替换；状态栏显示编码、换行符和光标位置。 |
| 查整份项目 | `Ctrl+Shift+F` 支持正则、全词、大小写和路径范围筛选；点击结果跳到对应位置。 |
| 查改动并提交 | 在 Git 面板查看改动、暂存或取消暂存，并创建本地提交。需要本机 Git。 |
| 调起 Shell 或项目任务 | `Ctrl+T` 显示或收起终端；收起不会停止 Shell。`F5` 选择任务，`Ctrl+F5` 重跑最近任务。 |
| 补全或跳到定义 | 在命令面板搜索「语言服务」。可管理 Go（gopls）、Python（basedpyright）、Java（JDT LS）和 C/C++（clangd）的服务；补全、诊断、跳转和格式化取决于服务及项目配置。 |
| 让编辑器适合自己 | `Ctrl+,` 打开设置，调整字号、换行、缩放和快捷键；支持导入 VS Code 的 JSON/JSONC 主题。 |

可以在独立窗口打开不同项目。重新打开项目时恢复会话布局和可恢复的标签。任务可以来自 Go、Python、Rust、Java、CMake 等项目，也可以把命令写进项目的 `.kestrel/tasks.json`；运行任务仍使用本机相应工具链。

### 大文件怎么打开

超过 **10 MiB** 的普通文本走按需文档路径：打开时创建磁盘快照，用稀疏行索引定位内容；编辑时记录改动片段，保存时分块编码和写入。这个路径避免为整份文档预先分配逐字节样式缓冲，并继续支持查找、撤销和保存。超过 **50 MiB** 的文件可确认后只读打开，仍可浏览和查找。

## 安装与从 Qt 升级

1. 在 [v0.1.2 Release](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.2) 下载 `Kestrel-0.1.2-windows-x64-setup.exe`，双击运行。安装包未签名，Windows 可能提示发布者未知；只从项目 Release 下载。
2. 如果装过 Qt 版，先保存并关闭旧窗口，再运行安装器。升级沿用原安装目录；首次启动只读迁入可识别的 Qt 设置和会话，继续使用已安装的语言服务。
3. 从开始菜单打开 Kestrel，点「打开文件夹」。新装默认面向当前用户，安装到 `%LOCALAPPDATA%\Programs\Kestrel`，无需管理员权限。

## 同机性能：Rust、Qt 与 Winc

**Rust 相比旧 Qt 打开项目的 P95 从 431.1 ms 降到 215.2 ms；打开 32 MiB 文本时，Rust 主进程的稳态工作集约为 Qt 优化候选的一半。** Winc 的 32 MiB 正文首帧和含子进程的内存峰值仍更低。

2026 年 12 月 11 日，在同一台 Windows 11 x64 主机（Core i7-12700H）上用真实 Kestrel 源码项目测量。P50 是中位数，P95 表示约 95% 的样本在该耗时内完成。下列三个实验使用的版本和完成条件不同。[启动与内存汇总数据（JSON）](docs/benchmarks/2026-12-11.json)。

### 启动：到目标窗口标题可见

Qt 是旧 **0.1.0 安装快照**，Rust 是已安装 **0.1.2**，Winc 是 **0.2.719 便携版**。每款每场景 40 次新进程，另有预热，交错测试，不清系统缓存。DPI 均为 144；Qt 客户区 2560×1528，Rust/Winc 为 2112×1320。本表测到正确标题的窗口可见，不含正文就绪。

| 场景（ms，P50 / P95） | Qt 0.1.0 | Rust 0.1.2 | Winc 0.2.719 |
| --- | ---: | ---: | ---: |
| 欢迎页 | 187.1 / 307.9 | **100.2 / 140.9** | 100.6 / 292.5 |
| 打开项目 | 236.8 / 431.1 | 112.3 / 215.2 | **103.4 / 201.7** |

Rust 相比旧 Qt 的 P95 在欢迎页缩短 **54%**，在项目场景缩短 **50%**。Winc 打开项目的 P95 比 Rust 短约 **13.5 ms**。

### 32 MiB 文本：到首批正文可见

Qt、Rust 均为带按需文档的 Release 候选；Winc 为 0.2.719。客户区均为 2112×1320、144 DPI。每款 40 次新进程，以捕获到正文中预设的条纹为完成条件，包含轮询和窗口捕获开销。

| 指标（ms） | Qt 优化候选 | Rust 优化候选 | Winc 0.2.719 |
| --- | ---: | ---: | ---: |
| 窗口可见 P95 | 309.2 | 208.4 | **129.4** |
| 正文可见 P50 | 421.5 | 267.6 | **153.1** |
| 正文可见 P95 | 546.1 | 335.9 | **183.0** |
| 正文可见最大值 | 556.1 | 354.8 | **204.2** |

Rust 的正文 P95 比 Qt 短 **38.5%**。Winc 对合法 UTF-8 可直接在原文件上建索引；Kestrel 使用磁盘快照，给编辑和保存提供稳定的内容视图。这是两条实现路径的差异；表中的总耗时包含界面和项目初始化，没有单独测出建索引的耗时。

### 内存：稳态与启动峰值

Rust 为 **0.1.2 安装版**、Qt 为 **优化候选**、Winc 为 **0.2.719**。每款每场景 5 个有效样本，客户区均为 2112×1320、144 DPI。Qt 优化候选在相同窗口条件下单独补测；旧 Qt 因恢复额外标签而剔除。表中是各次样本的中位数。

| 场景 / 指标（MiB） | Qt 优化候选 | Rust 0.1.2 | Winc 0.2.719 |
| --- | ---: | ---: | ---: |
| 打开项目 · 主进程稳态工作集 | 85.74 | **43.07** | 46.56 |
| 打开项目 · 主进程稳态私有提交 | 42.42 | **11.11** | 12.22 |
| 打开项目 · 主进程峰值工作集 | 85.76 | **53.71** | 57.20 |
| 打开项目 · 进程树峰值工作集 | 105.99 | 70.49 | **57.20** |
| 32 MiB · 主进程稳态工作集 | 87.84 | **43.97** | 58.35 |
| 32 MiB · 主进程稳态私有提交 | 43.77 | **11.48** | 23.23 |
| 32 MiB · 主进程峰值工作集 | 87.88 | **54.60** | 58.35 |
| 32 MiB · 进程树峰值工作集 | 142.00 | 74.56 | **58.35** |

工作集是驻留页，私有提交是另一项指标，不能直接相加。进程树峰值来自约 80 ms 间隔的采样，可能漏过更短的尖峰，也可能重复计入共享页。Rust 的峰值样本包含 Git 和控制台子进程；Qt 的部分样本另含 Java 探测。128 MiB 安装版和长时间编辑没有纳入这一轮。

## 从源码构建

准备 **Rust MSVC 工具链**、**Visual Studio 2022 Build Tools**（MSVC x64 和 Windows SDK）、Git 和 PowerShell 7。首次 Cargo 构建需要联网。Rust 版不需要安装 Qt。

```powershell
pwsh -NoProfile -File tools/dev.ps1 -Preset win-release -Deploy
.\dist\app-rust\kestrel.exe
```

默认构建入口为 `tools/dev.ps1`。Rust 工作台在 [`rust-ui/`](rust-ui)，后台在 [`core/`](core)；Windows 版 Scintilla/Lexilla 用 MSVC 编译，复用现有编辑器资源。自行打包见 [Windows 打包指南](packaging/windows/README.md)。

| 分支 / 标签 | 用途 |
| --- | --- |
| [`dev`](https://github.com/biaoxing-github/Kestrel/tree/dev) | 默认开发分支：Rust 工作台和 Rust 后台。 |
| [`qt`](https://github.com/biaoxing-github/Kestrel/tree/qt) | 原 Qt 主线。Qt 版的构建和旧版下载说明保留在该分支。 |
| [`release/v0.1.2`](https://github.com/biaoxing-github/Kestrel/tree/release/v0.1.2) / [`v0.1.2`](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.2) | 从 `dev` 切出的发布分支，以及对应发布标签。 |

## 实现与致谢

工作台使用 [CPUI](https://github.com/DEEIX-AI/cpui)；编辑与高亮使用 [Scintilla](https://www.scintilla.org/) 和 [Lexilla](https://www.scintilla.org/Lexilla.html)。Kestrel 的大文件路径参考了 [Winc](https://github.com/DEEIX-AI/winc) 的按需文档和稀疏索引思路，CPUI 的渲染层也保留了对 Winc 的上游署名。
