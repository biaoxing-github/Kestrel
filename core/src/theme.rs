//! VS Code color-theme.json → Kestrel 主题令牌。
//!
//! 逐项移植自原型 `design-prototype.html` 的 `compileVsCodeTheme()`：令牌名、回退色、混色比例保持一致，
//! 单测用原型导出的结果（`testdata/prototype_themes.json`，由 `tools/export-prototype-themes.mjs` 生成）逐项比对。
//! 与原型有意不同的两处：
//! - `type` 为 `hcLight`（高对比度亮色）时按亮色处理，原型会误判为深色；
//! - 查找语法色时先找作用域完全相同的规则，再按前缀匹配。原型只按前缀匹配，
//!   会让 `punctuation` 命中注释规则里的 `punctuation.definition.comment`，标点被染成注释色。
//!
//! 输出 JSON：`{name, dark, colors: {令牌名: "#rrggbb"}, ansi: ["#rrggbb"; 16]}`。

use anyhow::{Result, bail};
use serde_json::{Map, Value, json};

/// 编译 JSONC 格式的 VS Code 主题；`fallback_name` 在主题没有 `name` 时使用（通常是文件名）。
pub fn compile(jsonc: &str, fallback_name: &str) -> Result<Value> {
    let theme: Value = serde_json::from_str(&crate::jsonc::to_json(jsonc)?)?;
    let Some(obj) = theme.as_object() else {
        bail!("主题文件顶层不是 JSON 对象")
    };
    if !obj.contains_key("colors") && !obj.contains_key("tokenColors") {
        bail!("未检测到有效的 VS Code colors 或 tokenColors 字段");
    }
    Ok(compile_value(obj, fallback_name))
}

#[derive(Clone, Copy)]
struct Rgba {
    r: f64,
    g: f64,
    b: f64,
    a: f64,
}

fn parse_hex(hex: &str) -> Option<Rgba> {
    let h = hex.trim();
    let h = h.strip_prefix('#').unwrap_or(h);
    if !h.is_ascii() {
        return None;
    }
    let h: String = match h.len() {
        3 | 4 => h.chars().flat_map(|c| [c, c]).collect(),
        6 | 8 => h.to_string(),
        _ => return None,
    };
    let byte = |i: usize| u8::from_str_radix(&h[i..i + 2], 16).ok().map(f64::from);
    let a = if h.len() == 8 { byte(6)? / 255.0 } else { 1.0 };
    Some(Rgba {
        r: byte(0)?,
        g: byte(2)?,
        b: byte(4)?,
        a,
    })
}

fn to_hex(r: f64, g: f64, b: f64) -> String {
    let c = |v: f64| v.round().clamp(0.0, 255.0) as u8;
    format!("#{:02x}{:02x}{:02x}", c(r), c(g), c(b))
}

fn mix(a: &str, b: &str, ratio: f64) -> String {
    match (parse_hex(a), parse_hex(b)) {
        (Some(x), Some(y)) => to_hex(
            x.r + (y.r - x.r) * ratio,
            x.g + (y.g - x.g) * ratio,
            x.b + (y.b - x.b) * ratio,
        ),
        _ => a.to_string(),
    }
}

/// 半透明色（#RRGGBBAA）预先与底色混合成实色；无法解析时用 fallback。
fn solid(hex: Option<&str>, base: &str, fallback: String) -> String {
    let Some(c) = hex.and_then(parse_hex) else {
        return fallback;
    };
    if c.a >= 0.99 {
        return to_hex(c.r, c.g, c.b);
    }
    let base = parse_hex(base).unwrap_or(Rgba {
        r: 20.0,
        g: 20.0,
        b: 24.0,
        a: 1.0,
    });
    to_hex(
        base.r + (c.r - base.r) * c.a,
        base.g + (c.g - base.g) * c.a,
        base.b + (c.b - base.b) * c.a,
    )
}

fn is_dark(hex: &str) -> bool {
    parse_hex(hex).is_none_or(|c| (0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b) / 255.0 < 0.5)
}

/// 依次取第一个非空字符串值（对应原型里的 `a || b || c`）。
fn first<'a>(colors: &'a Map<String, Value>, keys: &[&str]) -> Option<&'a str> {
    keys.iter().find_map(|k| {
        colors
            .get(*k)
            .and_then(Value::as_str)
            .filter(|s| !s.is_empty())
    })
}

fn rule_scopes(rule: &Value) -> Vec<&str> {
    match rule.get("scope") {
        Some(Value::Array(a)) => a.iter().filter_map(Value::as_str).collect(),
        Some(Value::String(s)) => s.split(',').map(str::trim).collect(),
        _ => Vec::new(),
    }
}

fn find_foreground<'a>(
    rules: &'a [Value],
    wanted: &[&str],
    matches: impl Fn(&str, &str) -> bool,
) -> Option<&'a str> {
    wanted.iter().find_map(|w| {
        rules.iter().find_map(|rule| {
            let fg = rule
                .pointer("/settings/foreground")
                .and_then(Value::as_str)
                .filter(|s| !s.is_empty())?;
            rule_scopes(rule)
                .iter()
                .any(|s| matches(s, w))
                .then_some(fg)
        })
    })
}

fn token_color(rules: &[Value], wanted: &[&str], fallback: String) -> String {
    let fg = find_foreground(rules, wanted, |s, w| s == w).or_else(|| {
        find_foreground(rules, wanted, |s, w| {
            s.strip_prefix(w).is_some_and(|r| r.starts_with('.'))
        })
    });
    match fg {
        Some(fg) => solid(Some(fg), "#000000", fallback),
        None => fallback,
    }
}

// 缺省终端 16 色（主题未提供 terminal.ansi* 时使用），取自 VS Code 内置深色 / 浅色主题的终端配色。
const ANSI_KEYS: [&str; 16] = [
    "terminal.ansiBlack",
    "terminal.ansiRed",
    "terminal.ansiGreen",
    "terminal.ansiYellow",
    "terminal.ansiBlue",
    "terminal.ansiMagenta",
    "terminal.ansiCyan",
    "terminal.ansiWhite",
    "terminal.ansiBrightBlack",
    "terminal.ansiBrightRed",
    "terminal.ansiBrightGreen",
    "terminal.ansiBrightYellow",
    "terminal.ansiBrightBlue",
    "terminal.ansiBrightMagenta",
    "terminal.ansiBrightCyan",
    "terminal.ansiBrightWhite",
];
const ANSI_DARK: [&str; 16] = [
    "#000000", "#cd3131", "#0dbc79", "#e5e510", "#2472c8", "#bc3fbc", "#11a8cd", "#e5e5e5",
    "#666666", "#f14c4c", "#23d18b", "#f5f543", "#3b8eea", "#d670d6", "#29b8db", "#e5e5e5",
];
const ANSI_LIGHT: [&str; 16] = [
    "#000000", "#cd3131", "#00bc00", "#949800", "#0451a5", "#bc05bc", "#0598bc", "#555555",
    "#666666", "#cd3131", "#14ce14", "#b5ba00", "#0451a5", "#bc05bc", "#0598bc", "#a5a5a5",
];

fn compile_value(theme: &Map<String, Value>, fallback_name: &str) -> Value {
    let empty = Map::new();
    let c = theme
        .get("colors")
        .and_then(Value::as_object)
        .unwrap_or(&empty);
    let get = |keys: &[&str]| first(c, keys);

    let dark = match theme
        .get("type")
        .and_then(Value::as_str)
        .filter(|t| !t.is_empty())
    {
        Some(t) => t != "light" && t != "hcLight",
        None => is_dark(get(&["editor.background"]).unwrap_or("#0c0c0f")),
    };
    let pick = |d: f64, l: f64| if dark { d } else { l };
    let pick_s = |d: &str, l: &str| if dark { d.to_string() } else { l.to_string() };

    let canvas = solid(
        get(&["editor.background"]),
        &pick_s("#0c0c0f", "#fcfcfd"),
        pick_s("#0c0c0f", "#fcfcfd"),
    );
    let fg = solid(
        get(&["editor.foreground", "foreground"]),
        &canvas,
        pick_s("#f2f2f5", "#18181b"),
    );
    let chrome = solid(
        get(&[
            "sideBar.background",
            "titleBar.activeBackground",
            "activityBar.background",
        ]),
        &canvas,
        mix(&canvas, &fg, 0.035),
    );
    let elevated = solid(
        get(&[
            "editorWidget.background",
            "editorSuggestWidget.background",
            "quickInput.background",
        ]),
        &canvas,
        if dark {
            mix(&canvas, &fg, 0.06)
        } else {
            "#ffffff".into()
        },
    );
    let border_subtle = solid(
        get(&["panel.border", "sideBar.border", "editorGroup.border"]),
        &canvas,
        mix(&canvas, &fg, pick(0.13, 0.12)),
    );
    let border_strong = mix(&border_subtle, &fg, pick(0.14, 0.12));
    let hover = solid(
        get(&["list.hoverBackground"]),
        &chrome,
        mix(&chrome, &fg, pick(0.065, 0.06)),
    );
    let active = solid(
        get(&[
            "list.activeSelectionBackground",
            "list.inactiveSelectionBackground",
        ]),
        &chrome,
        mix(&chrome, &fg, pick(0.11, 0.095)),
    );
    let subtle = mix(&chrome, &fg, pick(0.045, 0.03));
    let line_hl = solid(
        get(&["editor.lineHighlightBackground"]),
        &canvas,
        mix(&canvas, &fg, 0.035),
    );
    let selection = solid(
        get(&["editor.selectionBackground"]),
        &canvas,
        mix(&canvas, "#3b82f6", pick(0.28, 0.18)),
    );
    let fg_secondary = solid(
        get(&["descriptionForeground", "sideBar.foreground"]),
        &chrome,
        mix(&fg, &canvas, pick(0.34, 0.28)),
    );
    let fg_muted = solid(
        get(&["editorLineNumber.foreground"]),
        &canvas,
        mix(&fg, &canvas, pick(0.54, 0.48)),
    );

    let status = |keys: &[&str], d: &str, l: &str| solid(get(keys), &canvas, pick_s(d, l));
    let added = status(
        &[
            "gitDecoration.addedResourceForeground",
            "terminal.ansiGreen",
        ],
        "#4ade80",
        "#15803d",
    );
    let modified = status(
        &[
            "gitDecoration.modifiedResourceForeground",
            "terminal.ansiYellow",
        ],
        "#eab308",
        "#b45309",
    );
    let error = status(
        &["editorError.foreground", "terminal.ansiRed"],
        "#fb7185",
        "#be123c",
    );
    let info = status(&["terminal.ansiBlue"], "#93c5fd", "#1d4ed8");

    let rules: &[Value] = theme
        .get("tokenColors")
        .and_then(Value::as_array)
        .map_or(&[], Vec::as_slice);
    let syn = |scopes: &[&str], fallback: String| token_color(rules, scopes, fallback);
    let keyword = syn(
        &["keyword", "keyword.control", "storage.type", "storage"],
        pick_s("#e08277", "#b4362a"),
    );
    let func = syn(
        &[
            "entity.name.function",
            "support.function",
            "meta.function-call",
        ],
        pick_s("#91b8f0", "#1d5fa7"),
    );
    let ty = syn(
        &[
            "entity.name.type",
            "support.type",
            "entity.name.class",
            "storage.type.class",
        ],
        pick_s("#e2be82", "#945d14"),
    );
    let string = syn(&["string", "string.quoted"], pick_s("#84c59b", "#1f7447"));
    let number = syn(
        &["constant.numeric", "constant.language", "constant"],
        pick_s("#d8a273", "#9a4b1c"),
    );
    let macro_ = syn(
        &[
            "meta.attribute",
            "support.macro",
            "entity.name.tag",
            "meta.preprocessor",
        ],
        keyword.clone(),
    );
    let comment = syn(
        &["comment", "punctuation.definition.comment"],
        fg_muted.clone(),
    );
    let punct = syn(&["punctuation", "keyword.operator"], fg_secondary.clone());

    let term_bg = solid(get(&["terminal.background"]), &canvas, canvas.clone());
    let term_fg = solid(get(&["terminal.foreground"]), &term_bg, fg.clone());
    let defaults = if dark { &ANSI_DARK } else { &ANSI_LIGHT };
    let ansi: Vec<String> = ANSI_KEYS
        .iter()
        .zip(defaults)
        .map(|(k, d)| solid(get(&[k]), &term_bg, d.to_string()))
        .collect();

    // 第二层：按固定比例从基础色派生的语义令牌（参照 Zed 分层与 Winc 派生策略），
    // 10 套内置主题只维护基础色即可保持风格统一，用户导入主题提供对应键时优先采用。
    let border_default = mix(&border_subtle, &fg, pick(0.08, 0.07));
    let ring = mix(&fg, &canvas, 0.15);
    let border_focused = solid(get(&["focusBorder"]), &canvas, ring.clone());
    let ghost_hover = mix(&chrome, &fg, pick(0.065, 0.055));
    let ghost_active = mix(&chrome, &fg, pick(0.115, 0.095));
    let fg_placeholder = solid(
        get(&["input.placeholderForeground"]),
        &canvas,
        mix(&fg_muted, &canvas, pick(0.28, 0.25)),
    );
    let icon_secondary = mix(&fg_secondary, &fg_muted, 0.35);
    let tab_active_bg = solid(get(&["tab.activeBackground"]), &canvas, canvas.clone());
    let tab_inactive_bg = solid(get(&["tab.inactiveBackground"]), &chrome, chrome.clone());
    let scrollbar_thumb = solid(
        get(&["scrollbarSlider.background"]),
        &canvas,
        mix(&canvas, &fg, pick(0.18, 0.16)),
    );
    let scrollbar_thumb_hover = solid(
        get(&["scrollbarSlider.hoverBackground"]),
        &canvas,
        mix(&canvas, &fg, pick(0.32, 0.28)),
    );
    let status_added_bg = mix(&canvas, &added, pick(0.16, 0.12));
    let status_modified_bg = mix(&canvas, &modified, pick(0.16, 0.12));
    let status_error_bg = mix(&canvas, &error, pick(0.16, 0.12));
    let status_info_bg = mix(&canvas, &info, pick(0.16, 0.12));
    let selection_inactive = solid(
        get(&["editor.inactiveSelectionBackground"]),
        &canvas,
        mix(&canvas, &selection, pick(0.45, 0.42)),
    );
    let active_file = mix(&chrome, &fg, pick(0.10, 0.085));

    let name = theme
        .get("name")
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty())
        .unwrap_or(fallback_name);
    let mut colors = Map::new();
    for (k, v) in [
        // 基础层（与既有原型 32 令牌完全兼容）
        ("bg-canvas", canvas.clone()),
        ("bg-chrome", chrome),
        ("bg-elevated", elevated),
        ("bg-hover", hover),
        ("bg-active", active),
        ("bg-subtle", subtle),
        ("bg-line-hl", line_hl),
        ("bg-selection", selection),
        ("border-subtle", border_subtle),
        ("border-strong", border_strong),
        ("fg-primary", fg.clone()),
        ("fg-secondary", fg_secondary),
        ("fg-muted", fg_muted),
        ("accent-bg", fg.clone()),
        ("accent-fg", canvas.clone()),
        ("ring", ring),
        ("status-added", added),
        ("status-modified", modified),
        ("status-error", error),
        ("status-info", info),
        ("syn-keyword", keyword),
        ("syn-fn", func),
        ("syn-type", ty),
        ("syn-string", string),
        ("syn-number", number),
        ("syn-macro", macro_),
        ("syn-comment", comment),
        ("syn-punct", punct),
        ("syn-inlay-bg", mix(&canvas, &fg, pick(0.065, 0.055))),
        ("syn-inlay-fg", mix(&fg, &canvas, pick(0.45, 0.40))),
        ("term-bg", term_bg),
        ("term-fg", term_fg),
        // 语义派生层（边框三档 / 透明控件交互 / 占位与次要图标 / 标签与滚动条 / 状态淡底 / 失焦选区与当前文件）
        ("border-default", border_default),
        ("border-focused", border_focused),
        ("ghost-hover", ghost_hover),
        ("ghost-active", ghost_active),
        ("fg-placeholder", fg_placeholder),
        ("icon-secondary", icon_secondary),
        ("tab-active-bg", tab_active_bg),
        ("tab-inactive-bg", tab_inactive_bg),
        ("scrollbar-thumb", scrollbar_thumb),
        ("scrollbar-thumb-hover", scrollbar_thumb_hover),
        ("status-added-bg", status_added_bg),
        ("status-modified-bg", status_modified_bg),
        ("status-error-bg", status_error_bg),
        ("status-info-bg", status_info_bg),
        ("bg-selection-inactive", selection_inactive),
        ("bg-active-file", active_file),
    ] {
        colors.insert(k.into(), Value::String(v));
    }

    json!({
        "name": name,
        "dark": dark,
        "colors": Value::Object(colors),
        "ansi": ansi,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn punct_rule_color(theme: &Value) -> String {
        theme["tokenColors"]
            .as_array()
            .unwrap()
            .iter()
            .find(|r| r["name"] == "Punctuation")
            .and_then(|r| r["settings"]["foreground"].as_str())
            .unwrap()
            .to_string()
    }

    /// 与原型 compileVsCodeTheme() 的输出逐项比对（syn-punct 见模块说明）。
    #[test]
    fn matches_prototype_output() {
        let cases: Vec<Value> =
            serde_json::from_str(include_str!("../testdata/prototype_themes.json")).unwrap();
        assert_eq!(cases.len(), 10);
        for case in &cases {
            let id = case["id"].as_str().unwrap();
            let out = compile(&case["theme"].to_string(), "x").unwrap();
            assert_eq!(out["dark"], case["mode"] == "dark", "{id} mode");
            for (key, want) in case["expected"].as_object().unwrap() {
                let want = if key == "syn-punct" {
                    punct_rule_color(&case["theme"])
                } else {
                    want.as_str().unwrap().into()
                };
                assert_eq!(out["colors"][key], want, "{id} {key}");
            }
        }
    }

    #[test]
    fn premixes_alpha_and_fills_defaults() {
        let out = compile(r##"{"colors": {"editor.background": "#000000", "editor.selectionBackground": "#ffffff80"}}"##, "导入主题").unwrap();
        assert_eq!(out["name"], "导入主题");
        assert_eq!(out["dark"], true);
        assert_eq!(out["colors"]["bg-selection"], "#808080");
        assert_eq!(out["ansi"].as_array().unwrap().len(), 16);
        assert_eq!(out["ansi"][1], "#cd3131");
        assert_eq!(out["colors"]["term-bg"], "#000000");
    }

    #[test]
    fn high_contrast_light_is_light() {
        let out = compile(
            r##"{"type": "hcLight", "colors": {"editor.background": "#ffffff"}}"##,
            "x",
        )
        .unwrap();
        assert_eq!(out["dark"], false);
    }

    #[test]
    fn rejects_non_theme_json() {
        assert!(compile(r#"{"editor.fontSize": 14}"#, "x").is_err());
        assert!(compile("[1, 2]", "x").is_err());
    }

    #[test]
    fn short_and_invalid_hex() {
        assert_eq!(solid(Some("#fff"), "#000000", "fb".into()), "#ffffff");
        assert_eq!(solid(Some("#12345"), "#000000", "fb".into()), "fb");
        assert_eq!(solid(Some("#gg0000"), "#000000", "fb".into()), "fb");
    }

    #[test]
    fn derives_semantic_layer_tokens_consistently() {
        let cases: Vec<Value> =
            serde_json::from_str(include_str!("../testdata/prototype_themes.json")).unwrap();
        for case in &cases {
            let id = case["id"].as_str().unwrap();
            let out = compile(&case["theme"].to_string(), "x").unwrap();
            let colors = out["colors"].as_object().unwrap();
            assert_ne!(
                colors["bg-selection-inactive"], colors["bg-selection"],
                "{id} 失焦选区色应淡于激活选区色"
            );
        }

        // 用户主题显式声明 VS Code 对应键时应优先使用
        let custom = compile(
            r##"{"colors": {
                "editor.background": "#101010",
                "focusBorder": "#3366ff",
                "editor.inactiveSelectionBackground": "#223344"
            }}"##,
            "custom",
        )
        .unwrap();
        assert_eq!(custom["colors"]["border-focused"], "#3366ff");
        assert_eq!(custom["colors"]["bg-selection-inactive"], "#223344");
    }
}
