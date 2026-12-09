# Kestrel

面向 Windows 11 的轻量代码编辑器。支持打开文件和项目、项目内文本搜索、集成终端，以及可选的 Git 和语言服务。

## 安装

在 [v0.1.1 发布页](https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.1) 下载 **Kestrel-0.1.1-windows-x64-setup.exe**，双击安装。安装仅针对当前账户，默认目录为 `%LOCALAPPDATA%\Programs\Kestrel`，无需管理员权限。安装完成后可从开始菜单打开 Kestrel。

安装包已包含 Qt 和 Visual C++ 运行库；编辑、搜索和终端无需另外安装开发工具。Git 功能使用本机 Git，补全、跳转等功能使用对应的语言服务。发布页的源码附件供开发者和许可查阅，使用编辑器不需要下载。安装包未作代码签名，Windows 可能提示发布者未知。

## 从源码构建

使用 Windows x64、Visual Studio 2022 Build Tools（含 MSVC x64、Windows SDK、CMake 3.25+ 和 Ninja）、Rust MSVC 工具链、Git、PowerShell 7，以及 Qt 6.8.3 的 MSVC 2022 64-bit 版（含 Qt 5 Compatibility 模块）。首次构建需要联网下载 CMake 和 Cargo 依赖。

```powershell
$env:KESTREL_QT_DIR = 'C:\Qt\6.8.3\msvc2022_64'
pwsh -NoProfile -File tools/dev.ps1 -Preset win-release -Run
```

需要生成安装程序时，将 Inno Setup 6.7.4 的 `ISCC.exe` 路径传给 `tools/package.ps1 -Iscc`。结果位于源码目录下的 `dist/installer/`。

安装后，可在程序目录查看第三方许可和源码说明。

## 第三方许可

Kestrel 0.1.1 · 第三方许可 / Third-party notices

本程序动态链接 Qt 6.8.3（GNU LGPL v3）。安装目录中的 QT-SOURCE.txt
列出了对应源码、许可正文、构建和替换 Qt 库的方法。
Qt Windows EntryPoint 采用 BSD-3-Clause。Qt 与其内含组件的许可原文
在仓库的 third_party/licenses/Qt-6.8.3，安装后在 licenses/Qt-6.8.3。
This software is based in part on the work of the Independent JPEG Group.
Portions of this software are copyright © 2025 The FreeType Project
(www.freetype.org). All rights reserved.

源码中的 Scintilla 5.6.9、Lexilla 5.5.5 使用各自的 Scintilla License。
Scintilla Qt 适配层的 PlatQt.cpp 包含 Kestrel 的短文本绘制缓存修改。
QWindowKit 1.5.0（35e88f3）使用 Apache-2.0。
alacritty_terminal 0.26.0（Apache-2.0）包含 Kestrel 的 Windows ConPTY
进程组补丁；notify 9.0.0（CC0-1.0）包含 Windows 文件重命名事件配对补丁。
上述组件的许可原件随源码和安装包提供。

Rust 编译器运行库及所用 crate 的原始许可见 licenses/ 下各组件版本目录；
源码依赖版本见 core/Cargo.lock。程序包含 MPL-2.0 许可的 nucleo-matcher 0.3.1，
未修改该库。其源码可从同一发布页下载 nucleo-matcher-0.3.1.crate（tar.gz 格式）：
https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.1

JetBrains Mono 2.304 和 IBM Plex Sans 1.3.6 使用 SIL Open Font License 1.1。
Lucide 图标使用 ISC License，源自 Feather 的图标部分使用 MIT License。
字体、图标的版权及许可原件在源码资源目录，安装后见 licenses/。

安装程序使用 Inno Setup 6.7.4（Jordan Russell、Martijn Laan）。
应用本地 Visual C++ 14.44 运行库属 Microsoft，再分发条款见：
https://learn.microsoft.com/cpp/windows/redistributing-visual-cpp-files

## Qt 对应源码

Kestrel 0.1.1 uses Qt 6.8.3 under the GNU LGPL version 3.
The LGPL v3 and GNU GPL v3 texts are in licenses/Qt-6.8.3/qtbase/LICENSES/.
Qt libraries and plugins are dynamically loaded and distributed unmodified.

Corresponding Qt source / Qt 对应源码

Download the applicable archives from the same page as the Windows installer:
https://github.com/biaoxing-github/Kestrel/releases/tag/v0.1.1

* qtbase-everywhere-src-6.8.3.tar.xz
  c07c2d5a527a644d36e7853d55132ae38921682f
  Qt Core, GUI, Widgets and Network; Windows, image and style plugins.
* qt5compat-everywhere-src-6.8.3.tar.xz
  00aa5892e6342469717435839ef17584c27e6618
  Qt Core5Compat.
* qtsvg-everywhere-src-6.8.3.tar.xz
  c75099a75e81df35e7347a65e301bbf1011831a5
  Qt SVG and its icon and image plugins.

Build and replace Qt / 构建并替换 Qt

Use an x64 Visual Studio 2022 developer prompt with CMake, Ninja, and Python.
Extract the three archives, build shared release Qt from qtbase, then build
qt5compat and qtsvg against the same installed Qt prefix. The Qt source archives
include the build scripts. In an empty build directory, run (substitute paths):

    C:\src\qtbase-everywhere-src-6.8.3\configure.bat -opensource -confirm-license -release -shared -nomake examples -nomake tests -prefix C:\Qt\local-6.8.3
    cmake --build . --parallel
    cmake --install .

For each of qt5compat and qtsvg, in a new build directory, run:

    C:\Qt\local-6.8.3\bin\qt-configure-module.bat C:\src\<module>-everywhere-src-6.8.3
    cmake --build . --parallel
    cmake --install .

Qt build reference: https://doc.qt.io/qt-6/windows-building.html

Close Kestrel, then copy its installed program directory to a user-writable
location. Replace the Qt6*.dll files beside kestrel.exe and the corresponding
plugins in platforms, styles, imageformats, and iconengines with the matching
files from the Qt build. Keep the plugin subdirectories and qt.conf. Use Qt
6.8.3 with compatible x64 MSVC ABI, matching features and shared release builds;
replace the DLLs and plugins as a set. Launch kestrel.exe from the copy.
You may modify the Qt libraries and reverse engineer the combined work for
debugging those modifications as permitted by the LGPL.
