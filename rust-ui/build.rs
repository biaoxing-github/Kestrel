//! 编译现有编辑器内核及同版本的 Windows 平台层；工作台不链接 Qt。
use std::{
    env, fs,
    path::{Path, PathBuf},
};

fn files(directory: &Path, extension: &str) -> Vec<PathBuf> {
    let mut files: Vec<_> = fs::read_dir(directory)
        .unwrap()
        .map(|entry| entry.unwrap().path())
        .filter(|path| path.extension().is_some_and(|ext| ext == extension))
        .collect();
    files.sort();
    files
}

fn main() {
    let third = Path::new("../third_party");
    let sci = third.join("scintilla");
    let lex = third.join("lexilla");
    for path in [
        sci.join("include"),
        sci.join("src"),
        sci.join("win32"),
        lex.join("include"),
        lex.join("lexlib"),
        lex.join("lexers"),
        lex.join("src"),
    ] {
        println!("cargo:rerun-if-changed={}", path.display());
    }
    let mut constants = String::new();
    for header in [
        sci.join("include/Scintilla.h"),
        lex.join("include/SciLexer.h"),
    ] {
        for line in fs::read_to_string(header).unwrap().lines() {
            let mut fields = line.split_whitespace();
            if fields.next() == Some("#define")
                && let (Some(name), Some(value)) = (fields.next(), fields.next())
                && fields.next().is_none()
                && (value.parse::<i64>().is_ok()
                    || value
                        .strip_prefix("0x")
                        .is_some_and(|v| u32::from_str_radix(v, 16).is_ok()))
            {
                constants.push_str(&format!("pub const {name}: u32 = ({value}_i64) as u32;\n"));
            }
        }
    }
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    fs::write(out.join("sci.rs"), constants).unwrap();
    let langs = "../app/editor/Languages.cpp";
    println!("cargo:rerun-if-changed={langs}");
    let source = fs::read_to_string(langs).unwrap();
    let mut keywords = String::new();
    for (name, symbol) in [
        ("PYTHON_WORDS", "kPythonKeywords"),
        ("GO_WORDS", "kGoKeywords"),
        ("GO_TYPES", "kGoTypes"),
        ("JAVA_WORDS", "kJavaKeywords"),
        ("C_WORDS", "kCKeywords"),
        ("CPP_WORDS", "kCppKeywords"),
    ] {
        let text = source
            .split_once(&format!("const char* {symbol} ="))
            .unwrap()
            .1
            .split_once(';')
            .unwrap()
            .0;
        let joined = text.split('"').skip(1).step_by(2).collect::<String>();
        assert!(!joined.is_empty(), "Qt 关键词定义为空：{symbol}");
        keywords.push_str(&format!("const {name}: &str = {joined:?};\n"));
    }
    fs::write(out.join("keywords.rs"), keywords).unwrap();
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows") {
        return;
    }

    cc::Build::new()
        .cpp(true)
        .std("c++20")
        .flag_if_supported("/utf-8")
        .define("KESTREL_EXTERNAL_SCROLLBARS", None)
        .include(sci.join("include"))
        .include(sci.join("src"))
        .include(sci.join("win32"))
        .files(files(&sci.join("src"), "cxx"))
        .files(files(&sci.join("win32"), "cxx"))
        .compile("kestrel_scintilla_win");
    cc::Build::new()
        .cpp(true)
        .std("c++20")
        .flag_if_supported("/utf-8")
        .define("LEXILLA_NO_EXPORT", None)
        .include(sci.join("include"))
        .include(lex.join("include"))
        .include(lex.join("lexlib"))
        .files(files(&lex.join("lexlib"), "cxx"))
        .files(files(&lex.join("lexers"), "cxx"))
        .file(lex.join("src/Lexilla.cxx"))
        .compile("kestrel_lexilla");
    for library in [
        "user32", "gdi32", "ole32", "oleaut32", "imm32", "msimg32", "comctl32", "uuid",
    ] {
        println!("cargo:rustc-link-lib={library}");
    }
}
