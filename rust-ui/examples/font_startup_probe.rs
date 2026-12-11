//! 不创建窗口的字体消融：每个新进程只构造一次 CPUI 同版本字体系统。
use cpui::{Font, FontSet, FontSpec, FontSystem};
use std::time::Instant;
#[path = "../src/fonts.rs"]
mod requests;

fn main() -> anyhow::Result<()> {
    let mode = std::env::args().nth(1).expect("指定字体消融模式");
    let clock = Instant::now();
    let mut set = FontSet::default();
    match mode.as_str() {
        "default" => {}
        "names" => {
            set.ui = vec![FontSpec::Name("Microsoft YaHei UI".into())];
            set.mono = vec![FontSpec::Name("NSimSun".into())];
        }
        "exact-files" => {
            set.ui = vec![requests::request("Microsoft YaHei UI")];
            set.mono = vec![requests::request("NSimSun")];
        }
        "parity" => return parity(),
        "ui-name" => set.ui = vec![FontSpec::Name("Microsoft YaHei UI".into())],
        "mono-name" => set.mono = vec![FontSpec::Name("NSimSun".into())],
        "paths" => {
            let fonts = std::path::PathBuf::from(std::env::var_os("WINDIR").expect("Windows目录"))
                .join("Fonts");
            set.ui = vec![FontSpec::Path(fonts.join("msyh.ttc"))];
            set.mono = vec![FontSpec::Path(fonts.join("simsun.ttc"))];
        }
        _ => anyhow::bail!("未知模式"),
    }
    let fonts = FontSystem::new(&set)?;
    let load = clock.elapsed().as_secs_f64() * 1000.0;
    let ui = fonts.metrics(Font::ui(14.0));
    let mono = fonts.metrics(Font::mono(14.0));
    println!(
        "{}",
        serde_json::json!({"mode":mode,"loadMs":load,
        "uiAscent":ui.ascent,"monoAscent":mono.ascent})
    );
    Ok(())
}

/// 比较同一套字体的度量与实际离屏像素，覆盖中文、英文、数字、粗体和斜体。
fn parity() -> anyhow::Result<()> {
    use cpui::Color;
    use cpui_render::Renderer;
    let mut named = FontSet::default();
    named.ui = vec![FontSpec::Name("Microsoft YaHei UI".into())];
    named.mono = vec![FontSpec::Name("NSimSun".into())];
    let mut exact = FontSet::default();
    exact.ui = vec![requests::request("Microsoft YaHei UI")];
    exact.mono = vec![requests::request("NSimSun")];
    for scale in [1.0, 1.75, 1.925, 2.0] {
        let draw = |set: &FontSet| -> anyhow::Result<Vec<u32>> {
            let mut renderer =
                Renderer::offscreen_with(800.0, 230.0, scale, Color::hex(0x18181b), set)?;
            renderer.draw(|frame| {
                let all = frame.bounds();
                for (line, font) in [
                    Font::ui(14.0),
                    Font::mono(14.0),
                    Font::ui(14.0).bold(),
                    Font::mono(14.0).italic(),
                ]
                .into_iter()
                .enumerate()
                {
                    frame.text(
                        font,
                        (8.0, 35.0 + line as f32 * 45.0),
                        "ABC xyz 0123 中文项目，。Kestrel { return 42; }",
                        Color::hex(0xe4e4e7),
                        all,
                    );
                }
            });
            Ok(renderer.snapshot().expect("离屏画面").pixels.clone())
        };
        let old = draw(&named)?;
        let new = draw(&exact)?;
        anyhow::ensure!(old == new, "缩放 {scale} 字体像素改变");
    }
    println!("同字体族文件解析：4 档缩放、中英文字形及字重像素完全一致");
    Ok(())
}
