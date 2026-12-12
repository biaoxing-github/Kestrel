//! 沿用现有主题资产、主题编译器与 settings.json 标量写回。
use anyhow::{Context, Result, bail};
use cpui::{Appearance, Color, Options, Theme};
use kestrel_core::{jsonc, textio, theme};
use serde_json::{Value, json};
use std::{
    collections::HashMap,
    fs,
    path::{Path, PathBuf},
};

const BUILTINS: &[(&str, &str)] = &[
    (
        "shadcn-zinc",
        include_str!("../../app/resources/themes/shadcn-zinc.json"),
    ),
    (
        "shadcn-paper",
        include_str!("../../app/resources/themes/shadcn-paper.json"),
    ),
    (
        "github-dark",
        include_str!("../../app/resources/themes/github-dark.json"),
    ),
    (
        "github-light",
        include_str!("../../app/resources/themes/github-light.json"),
    ),
    (
        "one-dark-pro",
        include_str!("../../app/resources/themes/one-dark-pro.json"),
    ),
    (
        "tokyo-night",
        include_str!("../../app/resources/themes/tokyo-night.json"),
    ),
    (
        "catppuccin-mocha",
        include_str!("../../app/resources/themes/catppuccin-mocha.json"),
    ),
    (
        "catppuccin-latte",
        include_str!("../../app/resources/themes/catppuccin-latte.json"),
    ),
    (
        "rose-pine-dawn",
        include_str!("../../app/resources/themes/rose-pine-dawn.json"),
    ),
    (
        "vitesse-light",
        include_str!("../../app/resources/themes/vitesse-light.json"),
    ),
];

/// 界面直接消费 Kestrel 编译后的令牌，而不是另存一套配色。
#[derive(Clone)]
pub(crate) struct Palette {
    pub name: String,
    pub dark: bool,
    pub id: String,
    tokens: HashMap<String, Color>,
    ansi: [u32; 16],
}

fn rgb(hex: &str) -> u32 {
    u32::from_str_radix(hex.trim_start_matches('#'), 16).expect("主题编译器输出六位 RGB")
}

impl Palette {
    pub(crate) fn compile(id: String, text: &str) -> Result<Self> {
        let value = theme::compile(text, &id)?;
        let tokens = value["colors"]
            .as_object()
            .expect("主题颜色对象")
            .iter()
            .map(|(key, value)| {
                (
                    key.clone(),
                    Color::hex(rgb(value.as_str().expect("颜色字符串"))),
                )
            })
            .collect();
        let ansi = std::array::from_fn(|index| {
            0xff000000 | rgb(value["ansi"][index].as_str().expect("主题 ANSI 颜色"))
        });
        Ok(Self {
            id,
            name: value["name"].as_str().expect("主题名称").into(),
            dark: value["dark"].as_bool().expect("主题明暗"),
            tokens,
            ansi,
        })
    }

    pub fn c(&self, key: &str) -> Color {
        self.tokens[key]
    }

    /// 与 Qt 主题管理器一致：导入、内置亮色、内置深色。
    pub fn group(&self) -> u8 {
        if self.id.starts_with("imported:") {
            0
        } else if self.dark {
            2
        } else {
            1
        }
    }

    pub fn native_theme(&self) -> Theme {
        let mut out = if self.dark {
            Theme::dark()
        } else {
            Theme::light()
        };
        out.background = self.c("bg-canvas");
        out.foreground = self.c("fg-primary");
        out.surface = self.c("bg-elevated");
        out.muted = self.c("bg-hover");
        out.muted_foreground = self.c("fg-muted");
        out.border = self.c("border-default");
        out.border_strong = self.c("border-strong");
        out.accent = self.c("accent-bg");
        out.accent_foreground = self.c("accent-fg");
        out.accent_hover = self.c("fg-secondary");
        out.accent_active = self.c("fg-muted");
        out.secondary = self.c("bg-subtle");
        out.secondary_foreground = self.c("fg-secondary");
        out.selection = self.c("bg-selection");
        out.ring = self.c("ring");
        out.danger = self.c("status-error");
        out.success = self.c("status-added");
        out.warning = self.c("status-modified");
        out.radius = 4.0;
        out.radius_sm = 4.0;
        out.radius_lg = 8.0;
        out
    }

    pub fn terminal(&self) -> kestrel_core::term::Palette {
        let to_argb = |c: Color| {
            let channel = |v: f32| (v * 255.0).round() as u8;
            u32::from_be_bytes([255, channel(c.r), channel(c.g), channel(c.b)])
        };
        kestrel_core::term::Palette {
            ansi: self.ansi,
            fg: to_argb(self.c("term-fg")),
            bg: to_argb(self.c("term-bg")),
        }
    }
}

#[derive(Clone)]
pub(crate) struct Preferences {
    pub directory: PathBuf,
    pub values: Value,
    pub palettes: Vec<std::rc::Rc<Palette>>,
    pub theme: usize,
    pub settings_error: String,
    theme_errors: Vec<String>,
    pub active_scale: f32,
    pub overrides: std::collections::HashSet<String>,
}
pub(crate) const SETTINGS_COMMENT: &str = "{\n    // 在这里覆盖默认设置\n}\n";

impl Preferences {
    pub fn open(directory: PathBuf) -> Result<Self> {
        fs::create_dir_all(&directory)?;
        let path = directory.join("settings.json");
        let raw = match fs::read_to_string(&path) {
            Ok(raw) => Some(raw),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
            Err(e) => return Err(e.into()),
        };
        let palettes = BUILTINS
            .iter()
            .map(|&(id, data)| Palette::compile(id.into(), data).map(std::rc::Rc::new))
            .collect::<Result<Vec<_>>>()?;
        let mut prefs = Self {
            directory,
            values: default_values(),
            palettes,
            theme: 0,
            settings_error: String::new(),
            theme_errors: Vec::new(),
            active_scale: 1.1,
            overrides: Default::default(),
        };
        let custom = prefs.directory.join("themes");
        if custom.is_dir() {
            for entry in fs::read_dir(custom)? {
                let entry = entry?;
                let file = entry.path();
                if matches!(
                    file.extension().and_then(|e| e.to_str()),
                    Some("json" | "jsonc")
                ) {
                    let id = format!("imported:{}", entry.file_name().to_string_lossy());
                    match fs::read_to_string(&file)
                        .map_err(anyhow::Error::from)
                        .and_then(|raw| Palette::compile(id, &raw))
                    {
                        Ok(palette) => prefs.palettes.push(std::rc::Rc::new(palette)),
                        Err(error) => prefs
                            .theme_errors
                            .push(format!("无法读取 {}：{error}", file.display())),
                    }
                }
            }
        }
        if let Some(raw) = raw
            && let Err(error) = prefs.apply_text(&raw)
        {
            prefs.settings_error = error.to_string();
        }
        prefs.sort_palettes();
        prefs.active_scale = prefs.values["ui.scale"].as_u64().unwrap() as f32 / 100.0;
        prefs.theme = prefs
            .palettes
            .iter()
            .position(|p| prefs.values["ui.theme"] == p.id)
            .unwrap_or_else(|| prefs.default_theme(true));
        Ok(prefs)
    }

    pub fn error_message(&self) -> Option<String> {
        let errors: Vec<_> = std::iter::once(&self.settings_error)
            .chain(&self.theme_errors)
            .filter(|e| !e.is_empty())
            .map(String::as_str)
            .collect();
        (!errors.is_empty()).then(|| errors.join("；"))
    }

    pub fn apply_text(&mut self, raw: &str) -> Result<()> {
        let mut base = default_values();
        let parsed: Value = serde_json::from_str(&jsonc::to_json(raw)?)?;
        let map = parsed.as_object().context("设置顶层必须为对象")?;
        for (key, value) in map {
            if let Some(default) = base.get(key)
                && std::mem::discriminant(default) != std::mem::discriminant(value)
            {
                bail!("设置 {key} 的类型无效");
            }
            match key.as_str() {
                "ui.scale" if !value.as_u64().is_some_and(|n| (100..=150).contains(&n)) => {
                    bail!("界面缩放必须在 100%–150% 内")
                }
                "editor.fontSize" | "editor.tabSize" | "files.largeFileMB"
                    if !value
                        .as_u64()
                        .is_some_and(|n| (1..=i32::MAX as u64).contains(&n)) =>
                {
                    bail!("{key} 必须为正整数")
                }
                "editor.fontFamily" | "terminal.shell"
                    if value
                        .as_str()
                        .is_some_and(|v| v.trim().is_empty() || v.contains('\0')) =>
                {
                    bail!("{key} 不能为空")
                }
                "search.exclude" | "files.exclude" => {
                    let patterns = value
                        .as_array()
                        .expect("设置类型已检查")
                        .iter()
                        .map(|v| v.as_str().context("排除规则必须是字符串"))
                        .collect::<Result<Vec<_>>>()?;
                    kestrel_core::exclude::Excludes::new(Path::new(""), patterns)?;
                }
                "ui.theme" if !self.palettes.iter().any(|p| value == &p.id) => {
                    bail!("找不到设置指定的主题：{value}");
                }
                "keybindings" => {
                    for (id, value) in value.as_object().expect("设置类型已检查") {
                        let binding = value
                            .as_str()
                            .with_context(|| format!("快捷键 {id} 必须是字符串"))?;
                        if !binding.is_empty() && crate::commands::parse_binding(binding).is_none()
                        {
                            bail!("快捷键 {id} 无法解析：{binding}");
                        }
                    }
                }
                "lsp" => {
                    for (name, settings) in value.as_object().expect("设置类型已检查") {
                        if let Some(config) =
                            base["lsp"].get_mut(name).and_then(Value::as_object_mut)
                        {
                            config.extend(
                                settings.as_object().context("语言设置必须为对象")?.clone(),
                            );
                        } else if name == "idleShutdownMinutes" {
                            if !settings.as_f64().is_some_and(|n| n > 0.0 && n <= 1440.0) {
                                bail!("lsp.idleShutdownMinutes 必须大于 0 且不超过 1440");
                            }
                            base["lsp"][name] = settings.clone();
                        } else {
                            bail!("未知的 LSP 语言：{name}");
                        }
                    }
                    continue;
                }
                _ => {}
            }
            base[key] = value.clone();
        }
        self.values = base;
        self.overrides = map.keys().cloned().collect();
        self.settings_error.clear();
        Ok(())
    }

    pub fn settings_path(&self) -> PathBuf {
        self.directory.join("settings.json")
    }

    /// 复用同一原子写入入口，保留用户已有 JSONC 注释和其他键。
    pub fn set(&mut self, key: &str, value: Value) -> Result<String> {
        self.write_scalar(key, &value.to_string())
    }

    pub fn reset(&mut self, key: &str) -> Result<String> {
        self.write_scalar(key, "")
    }

    fn write_scalar(&mut self, key: &str, value: &str) -> Result<String> {
        let _lock = crate::instance::lock_profile(&self.directory)?;
        let path = self.settings_path();
        let old = match fs::read_to_string(&path) {
            Ok(text) => text,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => SETTINGS_COMMENT.into(),
            Err(e) => return Err(e.into()),
        };
        let new = jsonc::edit_top_level(&old, key, value)?;
        let mut pending = self.clone();
        pending.apply_text(&new)?;
        let warning = textio::write(&path.to_string_lossy(), new.as_bytes(), "UTF-8", false)?;
        self.values = pending.values;
        self.overrides = pending.overrides;
        self.settings_error.clear();
        Ok(warning)
    }

    pub fn use_theme(&mut self, index: usize) {
        self.theme = index;
    }

    fn sort_palettes(&mut self) {
        self.palettes
            .sort_by_cached_key(|palette| (palette.group(), palette.name.to_lowercase()));
    }

    /// 第一次切回该明暗模式时用 Qt 的默认主题，而不是排序首项。
    pub fn default_theme(&self, dark: bool) -> usize {
        let id = if dark { "shadcn-zinc" } else { "shadcn-paper" };
        self.palettes
            .iter()
            .position(|palette| palette.id == id)
            .expect("内置 Everforest 和 Flexoki Light 主题均存在")
    }

    pub fn import(&mut self, path: &Path) -> Result<String> {
        let file = path.file_name().context("主题没有文件名")?;
        let data = fs::read_to_string(path)?;
        let compiled = std::rc::Rc::new(Palette::compile(
            format!("imported:{}", file.to_string_lossy()),
            &data,
        )?);
        let _lock = crate::instance::lock_profile(&self.directory)?;
        let themes = self.directory.join("themes");
        fs::create_dir_all(&themes)?;
        let warning = textio::write(
            &themes.join(file).to_string_lossy(),
            data.as_bytes(),
            "UTF-8",
            false,
        )?;
        let id = compiled.id.clone();
        let index = self
            .palettes
            .iter()
            .position(|p| p.id == compiled.id)
            .unwrap_or(self.palettes.len());
        if index == self.palettes.len() {
            self.palettes.push(compiled);
        } else {
            self.palettes[index] = compiled;
        }
        self.sort_palettes();
        self.theme = self
            .palettes
            .iter()
            .position(|palette| palette.id == id)
            .expect("已加入当前导入主题");
        Ok(warning)
    }

    pub fn scale(&self) -> f32 {
        self.active_scale
    }

    pub fn options(&self) -> Options {
        let p = &self.palettes[self.theme];
        Options::new("Kestrel")
            .size(1280.0 * self.scale(), 800.0 * self.scale())
            .min_size(740.0 * self.scale(), 510.0 * self.scale())
            .decorations(false)
            .appearance(if p.dark {
                Appearance::Dark
            } else {
                Appearance::Light
            })
            .theme(p.native_theme())
            .font(crate::fonts::request("Microsoft YaHei UI"))
            .mono_font(crate::fonts::request(
                self.values["editor.fontFamily"]
                    .as_str()
                    .expect("已校验字体"),
            ))
            .zoom(self.scale())
    }
}

fn default_values() -> Value {
    json!({
        "editor.fontFamily":"NSimSun","editor.fontSize":14,"editor.tabSize":4,
        "ui.scale":110,"ui.theme":"shadcn-zinc","editor.wordWrap":false,"editor.insertSpaces":true,
        "editor.formatOnSave":false,"terminal.shell":"pwsh.exe","files.largeFileMB":50,
        "search.exclude":["node_modules","target","dist","build",".venv"],"files.exclude":[],
        "keybindings":{},
        "lsp":{
            "go":{"command":["gopls"],"roots":["go.work","go.mod"],"settings":{}},
            "python":{"command":["basedpyright-langserver","--stdio"],"roots":["pyproject.toml","setup.py","setup.cfg","requirements.txt"],"settings":{}},
            "java":{"command":["jdtls","-data","${dataDir}"],"roots":["pom.xml","build.gradle","build.gradle.kts","settings.gradle"],"settings":{}},
            "c":{"command":["clangd"],"roots":["CMakePresets.json","CMakeUserPresets.json","compile_commands.json",".clangd","CMakeLists.txt"],"compileCommandsDir":"","settings":{}},
            "cpp":{"command":["clangd"],"roots":["CMakePresets.json","CMakeUserPresets.json","compile_commands.json",".clangd","CMakeLists.txt"],"compileCommandsDir":"","settings":{}},
            "idleShutdownMinutes":10
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn invalid_settings_are_rejected_without_losing_theme_errors() -> Result<()> {
        let mut prefs = Preferences {
            directory: PathBuf::new(),
            values: default_values(),
            palettes: vec![std::rc::Rc::new(Palette::compile(
                BUILTINS[0].0.into(),
                BUILTINS[0].1,
            )?)],
            theme: 0,
            settings_error: "旧设置错误".into(),
            theme_errors: vec!["主题甲无效".into(), "主题乙无效".into()],
            active_scale: 1.1,
            overrides: Default::default(),
        };
        for raw in [
            r#"{"ui.theme":"missing"}"#,
            r#"{"keybindings":{"editor.complete":42}}"#,
            r#"{"keybindings":{"editor.complete":"Ctrl+not-a-key"}}"#,
            r#"{"lsp":{"unknown":{}}}"#,
            r#"{"lsp":{"idleShutdownMinutes":"10"}}"#,
        ] {
            assert!(prefs.apply_text(raw).is_err(), "{raw}");
        }
        prefs.apply_text(
            r#"{"keybindings":{"editor.complete":""},"lsp":{"idleShutdownMinutes":15}}"#,
        )?;
        assert_eq!(
            prefs.error_message().as_deref(),
            Some("主题甲无效；主题乙无效")
        );
        Ok(())
    }
}
