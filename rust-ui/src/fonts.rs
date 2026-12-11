//! Windows 自带字体走已知集合文件，但仍按完整字体族解析，不把 TTC 第一张脸当作 UI 字体。
use cpui::FontSpec;

/// 只加速有确定系统文件的默认字体；自定义字体及缺失文件保持原有名称解析契约。
pub fn request(family: &str) -> FontSpec {
    let file = match family {
        "Microsoft YaHei UI" => Some("msyh.ttc"),
        "NSimSun" => Some("simsun.ttc"),
        _ => None,
    };
    if let Some(file) = file {
        let windows = std::env::var_os("SystemRoot").expect("Windows 系统目录");
        let spec = FontSpec::FamilyInFile {
            path: std::path::PathBuf::from(windows).join("Fonts").join(file),
            family: family.into(),
        };
        if spec.check().is_ok() {
            return spec;
        }
    }
    FontSpec::Name(family.into())
}
