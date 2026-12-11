# Kestrel · Qt 分支

这里保留原来的 C++ / Qt 界面和 Rust 后台。新版本使用 Rust 工作台；请看 [默认开发分支 `dev`](https://github.com/biaoxing-github/Kestrel/tree/dev) 的功能说明、升级方法和三方性能对比。

Kestrel 是一款面向 Windows 11 x64 的轻量代码编辑器。打开项目文件夹，就能在同一个窗口里改代码、找文件、运行任务和查看 Git 更改。

**[下载 Kestrel 0.1.1 · Windows x64 安装包](https://github.com/biaoxing-github/Kestrel/releases/download/v0.1.1/Kestrel-0.1.1-windows-x64-setup.exe)**

## 主要功能

- **编辑与恢复工作区**：在多个标签页里编辑代码，使用语法高亮和文件内查找替换（`Ctrl+F`）。重新打开项目时恢复标签和界面布局；大文件可只读打开，仍能查找文本。
- **快速打开**：用左侧文件树浏览目录，或按 `Ctrl+K` 输入部分文件名直接打开。也可以在同一个面板里查找命令、切换主题。
- **项目全文搜索**：按 `Ctrl+Shift+F` 搜索项目文件，支持正则、全词匹配、区分大小写和文件范围筛选。点击结果即可跳到对应位置。
- **终端与任务**：按 `Ctrl+T` 展开或收起集成终端；收起后 Shell 继续运行。按 `F5` 选择项目任务，可识别 Go、Python、Rust、Java 和 CMake 项目，使用本机工具链运行相应任务。
- **Git**：使用本机 Git 查看文件改动和差异，暂存或取消暂存文件，创建本地提交。
- **语言服务**：为 Go、Python、Java 和 C/C++ 接入对应服务后，可使用补全、悬停说明、诊断、跳转到定义和格式化。需要安装时，按 `Ctrl+K` 搜索「LSP: 安装语言服务…」；具体能力取决于所用服务。
- **主题与设置**：内置亮色和深色主题，可导入 VS Code 的 JSON / JSONC 主题文件。按 `Ctrl+,` 调整字号、自动换行和界面缩放。

## 安装

双击安装包，按向导完成安装后，从开始菜单打开 Kestrel，点击欢迎页的「打开文件夹」。安装仅针对当前账户，默认目录为 `%LOCALAPPDATA%\Programs\Kestrel`，无需管理员权限。安装包内含 Qt 和 Visual C++ 运行库，编辑、搜索和终端无需另外安装开发工具。

安装包未签名，Windows 可能提示发布者未知。第三方许可随安装包提供。

## 性能基准

2026 年 12 月 9 日发布前复测（`e93a22d`）：热缓存下打开项目到窗口首帧的中位数为 **272.29 ms**，p95 为 **297.11 ms**。打开项目、未打开文件时，编辑器主进程的工作集 / 私有提交量为 **75.45 / 38.53 MB**。

实测环境：Windows 11 x64（10.0.26300）、Core i7-12700H、68.43 GB 内存、Qt 6.8.3。全量基线和发布前复测均使用 Release 源码构建，项目场景打开 Kestrel 源码仓库。v0.1.1 安装包未重跑全量基准。

<details>
<summary>查看耗时、内存和语言服务数据</summary>


### 耗时

结果为 p50 / p95（中位数 / 第 95 百分位），终端为单轮耗时。两轮首帧测量的设备像素比（DPR）不同。「—」表示该轮未测。

| 场景 | 全量基线 `2d1ae92` | 发布前复测 `e93a22d` |
| --- | ---: | ---: |
| 打开项目到窗口首帧（各 20 轮） | 325.67 / 405.05 ms（DPR 1.925） | 272.29 / 297.11 ms（DPR 1.65） |
| 10 MB Go 文件滚动到视口绘制完成 | 6.03 / 7.94 ms | 1.44 / 2.61 ms |
| 10 MB Go 文件键入到视口绘制完成 | 8.53 / 21.60 ms | 3.15 / 5.92 ms |
| 项目全文搜索完成（907 个文件） | 28.75 / 30.34 ms | — |
| 取消搜索到遍历线程退出 | 5.47 / 8.79 ms | 4.86 / 9.92 ms |
| 快速打开到第一页结果 | 58.40 / 63.18 ms | — |
| Git 刷新到完整状态 | 265.41 / 277.79 ms | — |
| 保存 10 MB Rust 文件（5 轮） | 33.47 / 38.73 ms | — |
| 只读打开 50 MiB + 1 B 文件到首次绘制（5 轮） | 162.54 / 187.27 ms | — |
| 终端输出 100,000 行（8.2 MB，单轮） | 2.04 s（4.03 MB/s） | 1.53 s（5.36 MB/s） |

最后一次启动调整另做了同 DPR 1.65 的交错对照（各 20 轮）：首帧从 308.78 / 335.63 ms 降至 282.20 / 310.69 ms。

### 内存

每格为编辑器主进程的 **工作集 / 私有提交量**（MB，十进制）。驻留场景取 10 次采样的中位数，不含语言服务和 Shell 子进程。

| 场景 | 全量基线 `2d1ae92` | 发布前复测 `e93a22d` |
| --- | ---: | ---: |
| 无项目，停留在欢迎页 | 71.11 / 36.59 | — |
| 打开项目，未打开文件 | 89.88 / 42.78 | 75.45 / 38.53 |
| 打开项目和一个 100 KB Go 文件 | 91.90 / 44.63 | 78.89 / 40.91 |
| 编辑压测后的终端输出阶段 | 131.99 / 88.54 | 120.30 / 85.02 |
| 只读打开 50 MiB + 1 B 文件（整场峰值） | 355.77 / 319.33 | — |

### 语言服务

全量基线的小文件专项：各服务单次测量，自打开文件起计时；内存只取语言服务自身进程的峰值。

| 语言服务 | 就绪 / 首条诊断（ms） | 峰值工作集 / 私有提交量（MB） |
| --- | ---: | ---: |
| Go · gopls 0.24.0 | 71.86 / 540.46 | 126.71 / 259.70 |
| Python · basedpyright 1.40.2 | 360.36 / 888.12 | 139.85 / 152.67 |
| Java · jdtls 1.61.0 | 3,103.27 / 5,228.80 | 960.43 / 1,268.08 |
| C++ · clangd 23.1.0 | 89.50 / 151.24 | 26.37 / 198.91 |

大 Go 文件的混合压测中，另有一轮采到 `gopls` 工作集约 2.18 GB。

</details>

仓库的[标准采样脚本](tools/bench.ps1)覆盖启动、编辑交互、搜索取消、终端和驻留内存，输出 `summary.json` 与原始样本。全量基线中的文件打开、项目搜索、Git 和语言服务数据来自额外专项测量。

## 从源码构建

在 Windows x64 上准备 Visual Studio 2022 Build Tools（MSVC x64、Windows SDK、CMake 3.25+ 和 Ninja）、Rust MSVC 工具链、Git、PowerShell 7 和 Qt 6.8.3（MSVC 2022 64-bit，含 Qt 5 Compatibility 模块）。首次构建需要联网下载依赖。

在仓库根目录运行，将 Qt 路径换成你的安装位置：

```powershell
$env:KESTREL_QT_DIR = 'C:\Qt\6.8.3\msvc2022_64'
pwsh -NoProfile -File tools/dev.ps1 -Preset win-release -Run
```

要生成安装包，用 `tools/package.ps1 -Iscc <ISCC.exe 路径>` 指定 Inno Setup 6.7.4 的编译器，输出位于 `dist/installer/`。

## 参考项目

[Huncrow](https://github.com/Licoy/huncrow)、[Winc](https://github.com/DEEIX-AI/Winc)、[Lite XL](https://github.com/lite-xl/lite-xl)、[Lapce](https://github.com/lapce/lapce)、[Zed](https://github.com/zed-industries/zed)、[Helix](https://github.com/helix-editor/helix)、[VS Code（Code - OSS）](https://github.com/microsoft/vscode)。
