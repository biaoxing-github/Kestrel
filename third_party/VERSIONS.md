# 三方依赖版本

更新：2026-12-11，Devil。升级任何一项时同步修改本表，并重新跑 `pwsh tools/dev.ps1 -SelfTest`。

## C++（源码随仓库）

| 库 | 版本 | 来源 | 许可 | 引入方式 | 说明 |
| --- | --- | --- | --- | --- | --- |
| Scintilla | 5.6.9 | https://www.scintilla.org/scintilla569.zip | Scintilla License（`scintilla/License.txt`） | 复制源码 | 只保留 `include/`、`src/`、`qt/ScintillaEditBase/`；删除了 `.pro`、makefile 等构建脚本 |
| Lexilla | 5.5.5 | https://www.scintilla.org/lexilla555.zip | Scintilla License（`lexilla/License.txt`） | 复制源码 | 只保留 `include/`、`lexlib/`、`lexers/`、`src/Lexilla.cxx` |
| QWindowKit | 1.5.0（`35e88f3`） | https://github.com/stdware/qwindowkit | Apache-2.0 | git submodule | 依赖子模块 qmsetup（`85c6c3c`），`git submodule update --init --recursive` |

### Scintilla 5.6.9 本地绘制补丁（2026-12-07，Devil）

文件：scintilla/qt/ScintillaEditBase/PlatQt.cpp。保留原版权头和 scintilla/License.txt，不升级版本。按字体缓存短文本的 QTextLayout，避免同一可见片段每帧重复塑形；沿用 Qt 当前 painter 的颜色、不透明背景、裁剪和变换，按本次基线绘制。缓存随字体释放，DPI 或布局方向变化时清空；每字体 QCache 成本上限 8192（文本 UTF-16 长度加每项 64），长度超过 2048 的片段走原绘制路径，不截断内容。不是缓存整篇文档或关闭字体回退。

Scintilla 原生页布局缓存已先做对照，未得到稳定的整轮收益，未保留该设置；位置缓存维持默认 1024。新补丁独立使用 Qt 6.8.3 公开 API，未复制 Qt 或 QScintilla 代码；QScintilla 2.14.1（Sonic Pi 固定快照）的 GPL 源码仅核对逐段绘制/测宽结构，不复制或改写。对照实验、像素比对、来源和仍未达标项见方案第 6/9.8 节及 docs/验收记录.md。

### 分数 DPI 视口滚动补丁（2026-12-09，Devil）

文件：`scintilla/qt/ScintillaEditBase/{ScintillaQt,ScintillaEditBase,PlatQt}*`。沿用原版的 PixelAligned 设备像素布局，不修改 Qt 或全窗 DPR。只保留一张活动视口 QPixmap；整数位移后绘制暴露条带，非滚动失效和中止绘制按实际脏区/整页更新。切标签、跨屏、销毁或连续滚动结束 250 ms 后释放缓存；普通绘制复用 Qt 自带 backing store，不常驻第二张位图。Qt 逻辑坐标边界（拖放、IME、弹窗）单独换算。保留版权和原许可，不引入外部源码。

### 大文件样式缓冲补丁（2026-12-11，Devil）

Scintilla 的 `src/{CellBuffer,Document}.{h,cxx}` 和 `ScintillaBase.cxx` 增加按需恢复样式。超过 10 MiB 的可编辑纯文本沿用已有 `SC_DOCUMENTOPTION_STYLES_NONE`，不再分配逐字节样式；非空词法器安装时分配零样式并从头标记待着色，缩小保存不换文档、不丢撤销重做。重载跨阈值则按新大小安装内部文档并复用编辑窗口。保留原版权与许可，不复制 Winc 应用源码；未改变大文件确认/只读阈值。

独立 `kestrel-largefile-probe` 已验证输入撤销、缩小保存真实着色与重做、跨阈值重载、确认只读。完整 Qt 自检本轮未执行，详情见 `verification.md`；对照与性能证据在 `.codex/rust-ui-comparison/worktree/docs/Rust界面对照.md`。

### 折叠栏纯色绘制补丁（2026-12-12，Devil）

`scintilla/src/MarginView.cxx`：主题将两种折叠栏背景色设为同一颜色时，用纯色填充取代 8×8 位图平铺；双色折叠栏仍沿用上游绘制。未改变折叠标记和命中区。保留原版权和许可证。

### 大文件磁盘存储与稀疏行索引（2026-12-11，Devil）

`DiskText` 通过 1 MiB 滑动映射读取不可变 UTF-8 快照；正文编辑由 Scintilla 字节片段及其既有撤销记录承载。`DiskLines` 对未编辑原文每 64 行记录行检查点，并以约 64 KiB 的字节检查点缩短长行回扫。补丁保留 Scintilla 5.6.9 原许可证，仅借鉴 Winc 的设计，不复制应用源码。两端沿用 10 MiB 纯文本和独立大文件确认策略；超长行不按 Winc 的行长上限截断。兼容与性能证据见项目 `verification.md`。

## Rust 工作台

| 依赖 | 固定版本 / 来源 | 许可 | 用途 |
| --- | --- | --- | --- |
| CPUI / cpui-render / cpui-icons | 0.2.0；https://github.com/DEEIX-AI/cpui/tree/v0.2.0 | Apache-2.0 | cpui/cpui-icons 为 Cargo 原样依赖；cpui-render vendor 到同名目录并保留 LICENSE/NOTICE，新增指定文件内匹配字体族的请求，避免默认 Windows 字体全库枚举。`licenses/cpui-0.2.0/{LICENSE,NOTICE}` 保留渲染层的 Winc 来源及商标说明 |
| resvg / usvg | 0.45.1；https://github.com/linebender/resvg/tree/v0.45.1 | Apache-2.0 OR MIT | 转换现有 SVG 图标，不新增图标风格；`licenses/resvg-0.45.1/{LICENSE-APACHE,LICENSE-MIT}` |
| winit（传递） | 0.30.13；https://github.com/rust-windowing/winit/tree/v0.30.13 | Apache-2.0 | CPUI 窗口/事件依赖；`licenses/winit-0.30.13/LICENSE` |

本地字体补丁见 [cpui-render/KESTREL-PATCH.md](cpui-render/KESTREL-PATCH.md)。Winc v0.2.719 的 GPL-3.0-or-later 应用仅作为研究参考；与 CPUI 渲染层的 Apache-2.0 许可分开。

## 构建期下载

### 4.9 设置单键 JSONC 写回（2026-12-08，Devil）

新增 `jsonc-parser =0.33.1`，关闭默认 feature，MIT，发布源码提交 `041f112d0dd6ffb7e181a471c2de5a15e9420b69`；来源 https://crates.io/crates/jsonc-parser/0.33.1 与 https://github.com/dprint/jsonc-parser 。只依赖原样发布包，不修改或复制解析器实现；使用 `src/{ast,parse_to_ast,tokens,common}.rs` 的源跨度和 token，对用户原文做单键标量局部编辑。显式关闭宽松键名、漏逗号、单引号、十六进制与一元加号，不启用 CST 格式化；serde_json 只序列化新值。无新增传递依赖，原有手写 JSONC 注释词法器移除。版权及许可原文保留在 `licenses/jsonc-parser-0.33.1/LICENSE`；版本/许可按实际下载包核对，验证和界面交接见开发方案4.9/9.8。

### Phase 4 安装工具与运行库部署（2026-12-08，Devil）

| 项目 | 固定版本 / 来源 | 许可与本地用途 |
| --- | --- | --- |
| Inno Setup | 6.7.4；[官方发布](https://github.com/jrsoftware/issrc/releases/tag/is-6_7_4)，源码 `c2913c993858a781fcb455bac8b8949c1c366cb8`；URL/摘要只维护在 `packaging/windows/toolchain.json` | Inno Setup License，原文 `licenses/Inno-Setup.txt`；构建工具不随产品安装，编译器自报版本核对。官方安装器实际文件经 Get-FileHash 与官方 asset.digest 一致。本机以官方 portable 模式展开到 `.codex`，未安装到全局或改变 PATH |
| Inno 简体中文 | 同一提交 `Files/Languages/Unofficial/ChineseSimplified.isl` | 原样纳入 `packaging/windows/languages`，保留 Zhenghan Yang 等原文件头；6.7.4 的工具包没有该语言文件，不依赖本机额外翻译 |
| VC 应用本地运行库 | MSVC Redist 目录 14.44.35112，实际 DLL 14.44.35211.0 | Microsoft 再分发条款；只从授权 Redist 目录提取。实际递归导入需要 MSVCP140、MSVCP140_1、MSVCP140_2、VCRUNTIME140、VCRUNTIME140_1 共5个DLL；不从 System32/编译器bin复制，不运行提权安装器 |

Qt维持6.8.3，主程序部署Core/Core5Compat/Gui/Network/Svg/Widgets与动态插件。核对 `qt/qtbase@v6.8.3` 的 `src/tools/windeployqt/main.cpp` 第977行：插件排除条件带 `optVerboseLevel`，`--list` 或 verbose=0 不走该分支。`tools/deploy.ps1` 显式 `--verbose 1`，真实部署核实 generic/networkinformation/tls 未复制；未修改 Qt 源码。实际加载的Qt和上述VC DLL来自安装目录，Windows系统DLL保持系统来源。

安装脚本独立实现，沿用方案P4-I1–7的只读设计；Notepad++ GPL脚本没有复制或改写。Inno包内license.txt允许商业应用，但6.7.4工具显示 `Non-commercial use only`，官方网站请求商业用户购买许可；本轮仅内部验收，正式商业分发前由用户处理许可选择。完整发布通知、Qt源码获取说明和许可目录是后续交付，本轮包明确标记不得外发。

### 4.18 R2 POM 读取（2026-12-07，Devil）

新增 `quick-xml =0.42.0`，`default-features=false`，MIT；原包与 crates.io 元数据核对，源码提交 `36a2c52a4f6c90878c3f60c3c3b5c62efaef28a9`，最低 Rust 1.86，本机 1.95 可编译。只用同步 XML reader 读取 local-name 与层级，不启用 serde/encoding/async。唯一必需传递依赖 `memchr 2.8.3`（MIT OR Unlicense）已在 Cargo.lock，无新增传递包；MIT 原文保留于 `third_party/licenses/quick-xml-0.42.0/LICENSE-MIT.md`。来源：https://crates.io/crates/quick-xml/0.42.0 。R2 已通过同候选四门禁，验证见方案9.8。

| 依赖 | 版本 | 说明 |
| --- | --- | --- |
| Corrosion | v0.6.1 | CMake `FetchContent` 在首次配置时下载 |
| cxxbridge | 1.0.205 | Corrosion 首次配置时自动 `cargo install` 到 `build/<preset>/corrosion/`，版本跟随 `cxx` |
| Rust crates | 见 `core/Cargo.lock` | `cxx`、`alacritty_terminal` 锁精确版本 |

## Phase 0.3 / 0.4 实际使用的 Rust 库

核实日期：2026-12-03；执行者：Devil。均为已有依赖，本轮没有新增 crate 或更改锁文件。

| 库 | 精确版本 | 来源 | 许可 | 核实依据 |
| --- | --- | --- | --- | --- |
| alacritty_terminal | =0.26.0 | https://github.com/alacritty/alacritty；上游提交 `94e7c8874e526b1e67b349d9ba30ddf81669119e` | Apache-2.0 | `third_party/alacritty_terminal`，Cargo patch 固定本地源码；4.18 R1 Windows 创建时绑定 Job 补丁见下文 |
| encoding_rs | 0.8.44 | https://github.com/hsivonen/encoding_rs | (Apache-2.0 OR MIT) AND BSD-3-Clause | Cargo.lock 与本机 crate Cargo.toml |
| chardetng | 1.0.0 | https://github.com/hsivonen/chardetng | Apache-2.0 OR MIT | Cargo.lock 与本机 crate Cargo.toml |

终端适配和按键表为本项目实现，仅调用 alacritty_terminal 上游 API，没有复制 GPL/AGPL 代码。自检借用 Git for Windows 自带 Vim 可执行程序验证全屏 TUI，不复制、链接或分发 Vim 代码。C++ 自检的独立 GBK 样例使用已安装的 Qt6::Core5Compat（QTextCodec），主程序现在显式链接该已有组件。

## 2026-12-04 成熟匹配器复用（Devil）

| 库 | 精确版本 | 来源 | 许可 | 引入方式 |
| --- | --- | --- | --- | --- |
| nucleo-matcher | =0.3.1 | https://github.com/helix-editor/nucleo；crates.io nucleo-matcher 0.3.1 | MPL-2.0 | 原样 Cargo 依赖，不复制或修改其源码；替换原 C++ 贪心算法 |

API 对照下载的 0.3.1 crate 源码；开启 unicode-casefold、unicode-normalization（此版本关闭后无法编译），实际查询用 Normalization::Never，不做去音符或字素折叠，查询与候选均按 Unicode 标量匹配。复用 Matcher 工作内存、Atom 查询和 ASCII 快路径，桥接转换 UTF-16 命中下标。无新增传递依赖（memchr 已有）。Git 请求合并与终端按行链接解析只参考 VS Code MIT 源码的组织方式，没有复制实现：
- https://github.com/microsoft/vscode/blob/main/extensions/git/src/repository.ts
- https://github.com/microsoft/vscode/blob/main/src/vs/workbench/contrib/terminalContrib/links/browser/terminalLinkParsing.ts

## 2026-12-04 文件监听迁移准备（Devil）

| 库 | 精确版本 | 来源 | 许可 | 引入方式 / 状态 |
| --- | --- | --- | --- | --- |
| notify | =9.0.0 | https://github.com/notify-rs/notify；https://crates.io/crates/notify/9.0.0 | CC0-1.0 | vendor 至 third_party/notify，Cargo path patch；同缓冲、同目录订阅相邻 OLD/NEW rename 配对，用户已确认，详见 KESTREL-PATCH.md |
| notify-types（传递依赖） | 2.3.1（Cargo.lock） | https://github.com/notify-rs/notify | MIT OR Apache-2.0 | 事件类型 |
| xxhash-rust | =0.8.21（Cargo.toml / Cargo.lock） | https://github.com/DoumanAsh/xxhash-rust | BSL-1.0 | 原为notify的传递依赖；现开启xxh3作为直接依赖，用固定XXH3-128生成jdtls按根隔离的数据目录，无新增包；许可在licenses/xxhash-rust-0.8.21/LICENSE |

版本、许可和 Windows API 对照本机 `.cargo/registry/src/index.crates.io-1949cf8c6b5b557f/notify-9.0.0/` 等 Cargo.toml 与源码。锁文件还含其他平台依赖，不在 Windows 启用；精确版本以 Cargo.lock 为准。vendor 保留上游 src、Cargo.toml、build.rs、README 和 LICENSE-CC0；仅 windows.rs 的 dispatch_notifications 有上述补丁。

## 2026-12-05 安全保存（Devil）

| 库 | 精确版本 | 来源 | 许可 | 引入方式 / features |
| --- | --- | --- | --- | --- |
| windows-sys | =0.61.2 | https://github.com/microsoft/windows-rs；https://crates.io/crates/windows-sys/0.61.2 | MIT OR Apache-2.0 | 从已有传递依赖升级为精确直接依赖；仅 Win32_Foundation、Win32_Storage_FileSystem；按本机 0.61.2 绑定调用 GetFileInformationByHandle / GetFinalPathNameByHandleW / FlushFileBuffers / ReplaceFileW / MoveFileExW |

保存流程依据微软官方 ReplaceFileW 文档独立实现。上游源码参考位置、固定提交及许可边界见方案第 6 节和 9.8；未复制 dotnet/runtime、VS Code、Neovim 或 Zed 的代码。

## 2026-12-05 进程内 Git diff（Devil）

| 库 | 精确版本 | 来源 | 许可 | 引入方式 |
| --- | --- | --- | --- | --- |
| imara-diff | =0.2.0 | https://github.com/pascalkuthe/imara-diff；crates.io 0.2.0 | Apache-2.0 | 原样 Cargo 依赖，关闭 unified_diff；Histogram 行区间，复用基准 token |
| hashbrown（传递） | 0.15.5 | https://github.com/rust-lang/hashbrown | MIT OR Apache-2.0 | Cargo.lock，与已有其他版本并存 |
| foldhash（传递） | 0.1.5 | https://github.com/orlp/foldhash | Zlib | Cargo.lock，与已有其他版本并存 |

许可证保存在 `licenses/imara-diff-0.2.0/`、`licenses/hashbrown-0.15.5/`、`licenses/foldhash-0.1.5/`。版本和许可按实际下载的发布包核对。VS Code/gitsigns 仅参考事件和行映射；Helix 仅参考后台与 token 复用结构；Zed 仅借鉴基准缓存思路，未复制上游实现，固定来源见方案 4.16。

## 本机安装（不随仓库）

| 依赖 | 版本 | 位置 | 安装方式 |
| --- | --- | --- | --- |
| Qt | 6.8.3（MSVC 2022 64-bit）+ Qt5Compat 模块 | `D:\Qt\6.8.3\msvc2022_64` | `uvx --from aqtinstall aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 --outputdir D:\Qt -m qt5compat` |

## 资源文件（`app/resources/`）

| 资源 | 版本 | 来源 | 许可 |
| --- | --- | --- | --- |
| JetBrains Mono（Regular / Medium / Italic，仅用户指定时加载） | 2.304 | GitHub JetBrains/JetBrainsMono release | OFL-1.1（`fonts/OFL-JetBrainsMono.txt`） |
| IBM Plex Sans（Regular / Medium / SemiBold，仅用户指定时加载） | 1.3.6 | GitHub IBM/plex release `@ibm/plex-sans@1.3.6`（2.0 只有 woff/woff2，没有 TTF） | OFL-1.1（`fonts/OFL-IBMPlexSans.txt`） |
| Lucide 图标（minus / square / copy / x） | 1.87.0 | npm `lucide-static` | ISC（`icons/LICENSE-lucide.txt`） |

2026-12-04（Devil）：默认界面字体使用 Windows 的 Microsoft YaHei UI，默认代码、终端和等宽界面字体使用 NSimSun（新宋体），不复制分发系统字体。以上六个 TTF 保留供已有 editor.fontFamily 设置按需加载，默认启动不注册。未引入字体 A/B 实验中的 Sarasa 字体。

## 2026-12-05 LSP 基础设施候选（Devil）

| 库 | 精确版本 | 来源 | 许可 | 引入方式 |
| --- | --- | --- | --- | --- |
| percent-encoding | =2.3.2 | https://github.com/servo/rust-url/；crates.io percent-encoding 2.3.2 | MIT OR Apache-2.0 | Cargo原样依赖，无传递依赖，file URI百分号编解码；配合既有lsp-types 0.97.0的Uri解析 |

许可原文在 licenses/percent-encoding-2.3.2/{LICENSE-MIT,LICENSE-APACHE}，按实际下载crate的Cargo.toml核实。上游LSP实现均阅读后独立实现，未整文件拷贝MPL源码，也未复制GPL代码；路径、提交及借鉴点见开发方案9.8。

本机工具：用户追加授权后安装Go1.27.4 Windows amd64与gopls v0.24.0，分别为官方Go zip和go install golang.org/x/tools/gopls@v0.24.0。2026-12-05另获授权，以现有uv隔离工具环境安装basedpyright==1.40.2（基于pyright 1.1.414，附nodejs-wheel-binaries==24.19.0），入口`C:\Users\27404\.local\bin\basedpyright-langserver.exe`；现有PATH可用，未改项目依赖或持久PATH。这些工具不随仓库分发；jdtls仍未安装。Python自检使用uv/Python及缓存packaging==25.0，只在临时.venv离线安装。用户已将总预算正式改为20秒、单项等待仍15秒；最新含Python整合候选四项门禁通过（36项Rust测试，自检46/46、19.464秒），人工Python闭环待验，见开发方案9.8。


## 2026-12-06 语言服务按需安装（4.17功能候选；Devil）

产品Cargo.toml/Cargo.lock已按下表引入并在Windows编译通过。相对8e3c9ae锁文件新增57个(name,version)身份，与独立研究清单完全一致；既有包未移除或替换。直接6项均default-features=false：ureq=3.6.0（native-tls-no-default，显式NativeTls+PlatformVerifier）、sha2=0.11.3（无）、zip=9.9.0（deflate-flate2）、flate2=1.1.11（rust_backend）、tar=0.4.46（无）、getrandom=0.4.3（无）。getrandom复用zip已带包，不额外增加包；windows-sys沿用=0.61.2，仅追加Security（CreateJobObjectW绑定所需）、JobObjects/Threading feature。

新增包为Windows34项（6直接、28传递），全平台锁文件57项；其他目标23项不在本次Windows构建启用。表中version是解析到的精确版本，直接依赖使用=约束，传递依赖由实施时Cargo.lock固定。原始LICENSE/NOTICE按实际crate逐份保留，共112文件；r-efi在AUTHORS内给出原始MIT全文和版权，选择MIT。各crate来源为https://crates.io/crates/<name>/<version>，本机对应发布包Cargo.toml核实许可；其他平台openssl依赖不在Windows启用。

| 包 | 精确版本 | 关系 | 本次目标 | 许可 | 原文目录 |
| --- | --- | --- | --- | --- | --- |
| adler2 | 2.0.1 | 传递 | Windows | 0BSD OR MIT OR Apache-2.0 | licenses/adler2-2.0.1/ |
| base64 | 0.23.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/base64-0.23.1/ |
| base64ct | 1.8.3 | 传递 | Windows | Apache-2.0 OR MIT | licenses/base64ct-1.8.3/ |
| block-buffer | 0.12.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/block-buffer-0.12.1/ |
| bumpalo | 3.20.4 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/bumpalo-3.20.4/ |
| bytes | 1.12.2 | 传递 | Windows | MIT | licenses/bytes-1.12.2/ |
| cfg_aliases | 0.2.2 | 传递 | 仅锁文件其他目标 | MIT | licenses/cfg_aliases-0.2.2/ |
| constant_time_eq | 0.6.2 | 传递 | Windows | CC0-1.0 OR MIT-0 OR Apache-2.0 | licenses/constant_time_eq-0.6.2/ |
| core-foundation | 0.10.1 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/core-foundation-0.10.1/ |
| core-foundation-sys | 0.8.7 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/core-foundation-sys-0.8.7/ |
| cpufeatures | 0.3.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/cpufeatures-0.3.1/ |
| crc32fast | 1.5.6 | 传递 | Windows | MIT OR Apache-2.0 | licenses/crc32fast-1.5.6/ |
| crypto-common | 0.2.2 | 传递 | Windows | MIT OR Apache-2.0 | licenses/crypto-common-0.2.2/ |
| der | 0.8.3 | 传递 | Windows | Apache-2.0 OR MIT | licenses/der-0.8.3/ |
| digest | 0.11.3 | 传递 | Windows | MIT OR Apache-2.0 | licenses/digest-0.11.3/ |
| filetime | 0.2.30 | 传递 | Windows | MIT OR Apache-2.0 | licenses/filetime-0.2.30/ |
| flate2 | 1.1.11 | 直接 | Windows | MIT OR Apache-2.0 | licenses/flate2-1.1.11/ |
| foreign-types | 0.3.2 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/foreign-types-0.3.2/ |
| foreign-types-shared | 0.1.1 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/foreign-types-shared-0.1.1/ |
| getrandom | 0.4.3 | 直接（复用 zip 传递包） | Windows | MIT OR Apache-2.0 | licenses/getrandom-0.4.3/ |
| http | 1.6.0 | 传递 | Windows | MIT OR Apache-2.0 | licenses/http-1.6.0/ |
| httparse | 1.10.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/httparse-1.10.1/ |
| hybrid-array | 0.4.15 | 传递 | Windows | MIT OR Apache-2.0 | licenses/hybrid-array-0.4.15/ |
| js-sys | 0.3.107 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/js-sys-0.3.107/ |
| miniz_oxide | 0.9.1 | 传递 | Windows | MIT OR Zlib OR Apache-2.0 | licenses/miniz_oxide-0.9.1/ |
| native-tls | 0.2.18 | 传递 | Windows | MIT OR Apache-2.0 | licenses/native-tls-0.2.18/ |
| nix | 0.32.0 | 传递 | 仅锁文件其他目标 | MIT | licenses/nix-0.32.0/ |
| once_cell | 1.21.4 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/once_cell-1.21.4/ |
| openssl | 0.10.82 | 传递 | 仅锁文件其他目标 | Apache-2.0 | licenses/openssl-0.10.82/ |
| openssl-macros | 0.1.1 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/openssl-macros-0.1.1/ |
| openssl-probe | 0.2.2 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/openssl-probe-0.2.2/ |
| openssl-sys | 0.9.118 | 传递 | 仅锁文件其他目标 | MIT | licenses/openssl-sys-0.9.118/ |
| pem-rfc7468 | 1.0.0 | 传递 | Windows | Apache-2.0 OR MIT | licenses/pem-rfc7468-1.0.0/ |
| pkg-config | 0.3.34 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/pkg-config-0.3.34/ |
| r-efi | 6.0.0 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 OR LGPL-2.1-or-later；选择 MIT，原文见 AUTHORS | licenses/r-efi-6.0.0/ |
| rustls-pki-types | 1.16.0 | 传递 | Windows | MIT OR Apache-2.0 | licenses/rustls-pki-types-1.16.0/ |
| schannel | 0.1.30 | 传递 | Windows | MIT | licenses/schannel-0.1.30/ |
| security-framework | 3.7.0 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/security-framework-3.7.0/ |
| security-framework-sys | 2.17.0 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/security-framework-sys-2.17.0/ |
| sha2 | 0.11.3 | 直接 | Windows | MIT OR Apache-2.0 | licenses/sha2-0.11.3/ |
| simd-adler32 | 0.3.10 | 传递 | Windows | MIT | licenses/simd-adler32-0.3.10/ |
| syn | 2.0.119 | 传递 | Windows | MIT OR Apache-2.0 | licenses/syn-2.0.119/ |
| tar | 0.4.46 | 直接 | Windows | MIT OR Apache-2.0 | licenses/tar-0.4.46/ |
| tempfile | 3.27.0 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/tempfile-3.27.0/ |
| typed-path | 0.13.0 | 传递 | Windows | MIT OR Apache-2.0 | licenses/typed-path-0.13.0/ |
| typenum | 1.20.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/typenum-1.20.1/ |
| ureq | 3.6.0 | 直接 | Windows | MIT OR Apache-2.0 | licenses/ureq-3.6.0/ |
| ureq-proto | 0.7.2 | 传递 | Windows | MIT OR Apache-2.0 | licenses/ureq-proto-0.7.2/ |
| utf8-zero | 0.8.1 | 传递 | Windows | MIT OR Apache-2.0 | licenses/utf8-zero-0.8.1/ |
| vcpkg | 0.2.15 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/vcpkg-0.2.15/ |
| wasm-bindgen | 0.2.130 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/wasm-bindgen-0.2.130/ |
| wasm-bindgen-macro | 0.2.130 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/wasm-bindgen-macro-0.2.130/ |
| wasm-bindgen-macro-support | 0.2.130 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/wasm-bindgen-macro-support-0.2.130/ |
| wasm-bindgen-shared | 0.2.130 | 传递 | 仅锁文件其他目标 | MIT OR Apache-2.0 | licenses/wasm-bindgen-shared-0.2.130/ |
| zeroize | 1.9.2 | 传递 | Windows | Apache-2.0 OR MIT | licenses/zeroize-1.9.2/ |
| zeroize_derive | 1.5.0 | 传递 | Windows | Apache-2.0 OR MIT | licenses/zeroize_derive-1.5.0/ |
| zip | 9.9.0 | 直接 | Windows | MIT | licenses/zip-9.9.0/ |

### 固定服务发行物（已通过Kestrel正常入口安装）

| 服务/运行时 | 固定版本 | 许可/来源 | 已核实的发行物 |
| --- | --- | --- | --- |
| gopls | v0.24.0 | BSD-3-Clause；golang.org/x/tools/gopls | go install；Go模块sumdb，不另设二进制SHA256；该版本要求Go1.27.0 |
| basedpyright | 1.40.2 | MIT；PyPI DetachHead/basedpyright | basedpyright-1.40.2-py3-none-any.whl，13694487 bytes；SHA256 3a53aeb93a86675ded0e12bc27bd8476c1742356de07ad8cab67bff18110c690 |
| nodejs-wheel-binaries | 24.19.0 win_amd64 | Node.js及其随包许可原样保留；PyPI nodejs-wheel-binaries | nodejs_wheel_binaries-24.19.0-py2.py3-none-win_amd64.whl，42448503 bytes；SHA256 67e3abeb9c3830cae8c8487ae8a2af7cc27dfa75af06145cee5ca7d1857c81bd |
| Eclipse JDT LS | 1.61.0-202609031315 | EPL-2.0及发行物内各组件许可原样保留；官方milestones/1.61.0 | jdt-language-server-1.61.0-202609031315.tar.gz，51037522 bytes；SHA256 338e7e73d61836651ba2453919a0d34fa763eb4e7c03342092309bffb8934c64；Windows/JDK21.0.9实测可用 |

完整固定HTTPS地址、实包入口、官方摘要出处及Get-FileHash核验见方案4.17/9.8。wheel直接node.exe运行不依赖Python；jdtls直接Java，不走Python包装、不附Lombok。三服务已从真实来源经正常入口安装，下载包不放入仓库。按用户保持JDK21的决定从1.63.0改为1.61.0：1.62.0/1.63.0必需filesystem插件要求Java25；1.61.0以Windows/JDK21实际运行证明可用。参考源码固定提交与只读设计边界见第6节/9.8，nvim-jdtls实核GPL-3.0，不复制实现。

## 2026-12-06 单实例本地 IPC（4.13 第 3 条，Devil）

Qt 仍为 **6.8.3**，新增使用已有 **Qt6::Network**（QLocalServer / QLocalSocket），LGPLv3 动态链接；QtCore 的 QLockFile 负责实例锁。Windows advapi32/user32 为系统库，分别用于当前 SID 和前台授权。不新增 Rust crate 或第三方单实例库。

参考固定提交与取舍见方案 4.13.3 / 第 6 节：Qt Creator、FocusWriter（GPL 部分）仅借鉴思路；KDAB KDSingleApplication 两文件源码头为 MIT，本轮也只读设计，不复制/改写/分发其代码。SingleApplication 的固定提交附加许可条款保持原记录，不误写成标准 MIT。

## 2026-12-06 后台模糊批量查询（4.13第5条，Devil）

继续使用nucleo-matcher =0.3.1及既有feature，不新增nucleo/Rayon、crate或传递依赖，不改第三方源码。Helix picker（MPL-2.0）、VS Code fuzzyScorer（MIT）、Lapce palette（Apache-2.0）仅参考结构与机制，未复制代码。固定提交及取舍见方案4.13.5、第6节、9.8。

Rust表驱动测试的三个fbb输入/独立排序期望改写自junegunn/fzf `src/algo/algo_test.go`的TestFuzzyMatch，提交`4ed1e6e8ce1d92845c2639cd7a6c7d8246f46238`；原版权Copyright (c) 2013-2026 Junegunn Choi及MIT许可原文保存在`licenses/fzf-MIT.txt`，测试旁注明来源。不引入fzf运行时、算法实现或查询语法。


## 2026-12-07 R3 clangd（用户确认后实施；Devil）

- 固定版本：clangd23.1.0，Windows x86_64；官方release https://github.com/clangd/clangd/releases/tag/23.1.0 ，非prerelease，发布2026-09-02，本轮2026-12-07核实latest及实包。
- 下载：https://github.com/clangd/clangd/releases/download/23.1.0/clangd-windows-23.1.0.zip ，29690805字节；SHA256 `23412a240756a162e7b98a282f36aa2a23a88db5ce16a0cbc4fef7253768c810`（Get-FileHash与官方asset.digest一致）。
- 原布局：clangd_23.1.0/bin/clangd.exe、lib/clang/23/{include,lib,share}、LICENSE.TXT；374条目、未压缩总101011414字节，ZIP Stored/Deflate。安装完整保留资源，不只复制exe。
- 许可：Apache-2.0 WITH LLVM-exception，以实包LICENSE.TXT为准；--version对应llvm-project@ea7d852a70e8bdfaf601d6626a760f9771b2c4b4。原文收录于licenses/clangd-23.1.0/LICENSE.TXT，安装保留包内许可。无LLVM源码修改。
- 复用4.17的ureq3.6.0/sha2 0.11.3/zip9.9.0及现有feature，无新增传递依赖。官方固定URL实际302至release-assets.githubusercontent.com再200，所需一次重定向、languageAliases共享安装与zip方法见4.17第9小节，已实施，验证见开发方案9.8。
- 原始证据`.codex/tasks-r3-contract-20261207`；--version/initialize/shutdown成功，已通过localFile真实官方包的正常安装入口及本项目诊断/补全/悬停/定义/格式化撤销专项；联网安装与门禁结果见9.8。借鉴固定来源及边界见开发方案4.18 R3-1–5/9.8。

## 4.18 R1 ConPTY 创建时绑定 Job（2026-12-07，Devil）

以 crates.io 的 alacritty_terminal 0.26.0 原包为源（`.cargo_vcs_info.json` 记录上游提交 `94e7c8874e526b1e67b349d9ba30ddf81669119e`），不升级依赖。保留产品 `src/`、原 Cargo 描述、README、CHANGELOG 和 LICENSE-APACHE；不纳入约46MB的上游终端录制测试数据，相应移除 Cargo 的 ref 测试目标。原许可和源码版权头不变。

本地补丁限 `src/tty/mod.rs`、`src/tty/windows/{mod,conpty}.rs`：Options 增加可空 Job 句柄；有 Job 时为 CreateProcessW 同时设置 PROC_THREAD_ATTRIBUTE_JOB_LIST 与 ConPTY 属性，失败向调用方返回错误；没有 Job 时保持原启动行为。句柄由本项目 Terminals 的共享 ProcessTree 持有，覆盖整个 PTY 生命周期，不增加第二个终端实现。argv 引用及环境合并继续复用上游，普通终端 raw args 保持不变。构建及真实父子进程回收结果见方案9.8。
