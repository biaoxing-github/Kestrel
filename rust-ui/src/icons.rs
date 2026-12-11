//! Qt 工作台的同一批 Lucide 资源，按当前设备像素比着色并缓存。
use cpui::{Bitmap, Color, Ui};
use std::{cell::RefCell, collections::HashMap, path::Path};

macro_rules! assets {
    ($($name:literal),+ $(,)?) => {
        fn source(name: &str) -> &'static str {
            match name {
                $($name => include_str!(concat!("../../app/resources/icons/", $name, ".svg")),)+
                _ => panic!("未知工作台图标：{name}"),
            }
        }
    };
}
assets!(
    "arrow-up-right",
    "case-sensitive",
    "check",
    "chevron-down",
    "chevron-right",
    "chevron-up",
    "code-xml",
    "copy",
    "file",
    "file-code",
    "file-cog",
    "file-json",
    "file-sliders",
    "file-text",
    "folder",
    "folder-open",
    "git-branch",
    "minus",
    "moon",
    "panel-bottom",
    "panel-left",
    "refresh-cw",
    "regex",
    "replace",
    "replace-all",
    "search",
    "square",
    "sun",
    "terminal",
    "triangle-alert",
    "upload",
    "whole-word",
    "x",
);

#[derive(Default)]
struct Cache {
    scale: f32,
    theme: String,
    bitmaps: HashMap<(&'static str, u32, [u8; 3]), Bitmap>,
}
thread_local! {
    static CACHE: RefCell<Cache> = RefCell::new(Cache::default());
}

/// 只保留本窗口当前主题和 DPI 的光栅图。
pub(crate) fn begin_frame(ui: &Ui<'_>, theme: &str) {
    let scale = ui.scale_factor();
    CACHE.with_borrow_mut(|cache| {
        if scale != cache.scale || theme != cache.theme {
            cache.scale = scale;
            cache.theme = theme.to_owned();
            cache.bitmaps.clear();
        }
    });
}

pub(crate) fn bitmap(name: &'static str, color: Color, size: u32) -> Bitmap {
    let rgb = [color.r, color.g, color.b].map(|channel| (channel * 255.0).round() as u8);
    CACHE.with_borrow_mut(|cache| {
        let pixels = (cache.scale * size as f32).round() as u32;
        cache
            .bitmaps
            .entry((name, pixels, rgb))
            .or_insert_with(|| {
                let [r, g, b] = rgb;
                let svg = source(name).replace("currentColor", &format!("#{r:02x}{g:02x}{b:02x}"));
                let tree = resvg::usvg::Tree::from_str(&svg, &Default::default())
                    .expect("工作台内置 SVG 必须能解析");
                let ratio = pixels as f32 / tree.size().width();
                let mut pixmap =
                    resvg::tiny_skia::Pixmap::new(pixels, pixels).expect("图标尺寸有效");
                resvg::render(
                    &tree,
                    resvg::tiny_skia::Transform::from_scale(ratio, ratio),
                    &mut pixmap.as_mut(),
                );
                let mut rgba = pixmap.take();
                for pixel in rgba.chunks_exact_mut(4) {
                    // 内置图标都是单色；CPUI 的输入是非预乘 RGBA。
                    pixel[..3].copy_from_slice(&rgb);
                }
                Bitmap::from_rgba(pixels, pixels, rgba).expect("图标像素完整")
            })
            .clone()
    })
}

pub(crate) fn draw(ui: &mut Ui<'_>, name: &'static str, color: Color, size: u32) {
    let image = bitmap(name, color, size);
    ui.image(&image).w(size as f32).h(size as f32);
}

/// 图案与着色使用 Qt FileIcons 的扩展名映射。
pub(crate) fn file(path: &Path) -> (&'static str, &'static str) {
    match path
        .extension()
        .and_then(|ext| ext.to_str())
        .unwrap_or("")
        .to_ascii_lowercase()
        .as_str()
    {
        "py" | "pyi" => ("file-code", "syn-fn"),
        "java" => ("file-code", "syn-keyword"),
        "go" => ("file-code", "syn-type"),
        "json" | "jsonc" => ("file-json", "syn-number"),
        "yaml" | "yml" => ("file-sliders", "syn-macro"),
        "xml" => ("code-xml", "syn-keyword"),
        "md" | "markdown" => ("file-text", "status-info"),
        "toml" => ("file-cog", "syn-string"),
        "gradle" | "kts" => ("file-code", "syn-string"),
        _ => ("file", "fg-secondary"),
    }
}
