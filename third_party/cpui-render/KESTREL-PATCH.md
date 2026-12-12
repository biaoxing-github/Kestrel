# Kestrel 对 cpui-render 的补丁

2026-12-11 · Devil

基于 CPUI v0.2.0 发布的 cpui-render，保留原 LICENSE 和 NOTICE，以及上游 rustfmt 配置。修改集中在 `src/text/{font_path,font_list,outline}.rs`。

`FontSpec::FamilyInFile` 把字体族搜索限定到已知集合文件，仍用原有的字体族、字重、TTC face index 和 PostScript 名称解析。Kestrel 默认中文字体优先用已知的 Windows 字体文件，其他字体继续按名称解析。未复制 Winc 应用代码。
