//! JSONC读取与顶层标量局部编辑；源跨度由jsonc-parser提供，不重新排版用户文件。

use anyhow::{Context, Result, ensure};
use jsonc_parser::{
    CollectOptions, CommentCollectionStrategy, ParseOptions, ParseResult, ast::Value as AstValue,
    common::Ranged, tokens::Token,
};
use serde_json::Value;

fn parse(text: &str) -> Result<ParseResult<'_>> {
    jsonc_parser::parse_to_ast(
        text,
        &CollectOptions {
            comments: CommentCollectionStrategy::AsTokens,
            tokens: true,
        },
        &ParseOptions {
            allow_comments: true,
            allow_trailing_commas: true,
            allow_loose_object_property_names: false,
            allow_missing_commas: false,
            allow_single_quoted_strings: false,
            allow_hexadecimal_numbers: false,
            allow_unary_plus_numbers: false,
        },
    )
    .context("JSON 格式错误")
}

fn is_comment(token: &Token<'_>) -> bool {
    matches!(token, Token::CommentLine(_) | Token::CommentBlock(_))
}

pub fn to_json(text: &str) -> Result<String> {
    let text = text.trim_start_matches('\u{feff}');
    let parsed = parse(text)?;
    let tokens = parsed.tokens.expect("已要求收集token");
    let mut out = text.as_bytes().to_vec();
    // 用空格替换完整token，保留原行/字节位置，不碰字符串内的注释符号。
    for (i, token) in tokens.iter().enumerate() {
        let trailing = matches!(token.token, Token::Comma)
            && tokens[i + 1..]
                .iter()
                .find(|next| !is_comment(&next.token))
                .is_some_and(|next| matches!(next.token, Token::CloseBrace | Token::CloseBracket));
        if is_comment(&token.token) || trailing {
            for byte in &mut out[token.range.start..token.range.end] {
                if !matches!(*byte, b'\n' | b'\r') {
                    *byte = b' ';
                }
            }
        }
    }
    let out = String::from_utf8(out).expect("仅完整token变为ASCII空格");
    serde_json::from_str::<Value>(&out).context("JSON 格式错误")?;
    Ok(out)
}

/// 空value_json删除键；字符串空值须传JSON文本双引号，而不是空参数。
pub fn edit_top_level(text: &str, key: &str, value_json: &str) -> Result<String> {
    to_json(text)?;
    let src = text.trim_start_matches('\u{feff}');
    let offset = text.len() - src.len();
    let parsed = parse(src)?;
    let object = match parsed.value.as_ref() {
        Some(AstValue::Object(object)) => object,
        _ => anyhow::bail!("settings.json 顶层必须是对象"),
    };
    let tokens = parsed.tokens.as_ref().expect("已要求收集token");
    let replacement = if value_json.is_empty() {
        None
    } else {
        let value: Value = serde_json::from_str(value_json).context("设置值不是有效JSON标量")?;
        ensure!(
            value.is_boolean() || value.is_number() || value.is_string(),
            "设置 {key} 只支持布尔、数字或字符串"
        );
        Some(value)
    };
    let mut found = object
        .properties
        .iter()
        .enumerate()
        .filter(|(_, p)| p.name.as_str() == key);
    let target = found.next();
    ensure!(
        found.next().is_none(),
        "设置 {key} 存在重复键，请在JSON中处理"
    );
    let mut edits = Vec::new();
    if let Some((index, property)) = target {
        ensure!(
            matches!(
                property.value,
                AstValue::StringLit(_) | AstValue::NumberLit(_) | AstValue::BooleanLit(_)
            ),
            "设置 {key} 不是可编辑的标量，请在JSON中处理"
        );
        if let Some(value) = replacement {
            let current: Value = serde_json::from_str(property.value.text(src))?;
            // 14.0与14按数值相等；整数比较不转f64，避免大整数精度丢失后误判。
            let same_number = match (&current, &value) {
                (Value::Number(a), Value::Number(b)) if a.is_f64() != b.is_f64() => {
                    let (float, integer) = if a.is_f64() { (a, b) } else { (b, a) };
                    let float = float.as_f64().expect("浮点JSON数字");
                    float.fract() == 0.0
                        && Some(float as i128)
                            == integer
                                .as_i64()
                                .map(i128::from)
                                .or_else(|| integer.as_u64().map(i128::from))
                }
                _ => false,
            };
            if current == value || same_number {
                return Ok(text.to_owned());
            }
            edits.push((
                property.value.start(),
                property.value.end(),
                serde_json::to_string(&value)?,
            ));
        } else {
            // 删除语法token但保留其间的空白/注释，不能把整段属性直接抹掉。
            for token in tokens.iter().filter(|token| {
                token.range.start >= property.range.start
                    && token.range.end <= property.range.end
                    && !is_comment(&token.token)
            }) {
                edits.push((token.range.start, token.range.end, String::new()));
            }
            let after = tokens
                .iter()
                .find(|token| token.range.start >= property.range.end && !is_comment(&token.token));
            let comma = after
                .filter(|token| matches!(token.token, Token::Comma))
                .or_else(|| {
                    (index > 0).then(|| {
                        tokens
                            .iter()
                            .rev()
                            .find(|token| {
                                token.range.end <= property.range.start
                                    && matches!(token.token, Token::Comma)
                            })
                            .expect("非首成员前有逗号")
                    })
                });
            if let Some(comma) = comma {
                edits.push((comma.range.start, comma.range.end, String::new()));
            }
        }
    } else if let Some(value) = replacement {
        let close = object.range.end - 1;
        let line_start = src[..close].rfind('\n').map_or(close, |at| at + 1);
        let insert_at = if src[line_start..close]
            .bytes()
            .all(|b| matches!(b, b' ' | b'\t'))
        {
            line_start
        } else {
            close
        };
        let newline = if src.contains("\r\n") { "\r\n" } else { "\n" };
        let indent = object
            .properties
            .first()
            .and_then(|property| {
                let start = src[..property.range.start].rfind('\n')? + 1;
                let indent = &src[start..property.range.start];
                indent
                    .bytes()
                    .all(|b| matches!(b, b' ' | b'\t'))
                    .then_some(indent)
            })
            .unwrap_or("  ");
        if let Some(last) = object.properties.last()
            && !tokens.iter().any(|token| {
                token.range.start >= last.range.end && matches!(token.token, Token::Comma)
            })
        {
            edits.push((last.range.end, last.range.end, ",".to_owned()));
        }
        let prefix = if insert_at > 0 && src.as_bytes()[insert_at - 1] == b'\n' {
            ""
        } else {
            newline
        };
        edits.push((
            insert_at,
            insert_at,
            format!(
                "{prefix}{indent}{}: {}{newline}",
                serde_json::to_string(key)?,
                serde_json::to_string(&value)?
            ),
        ));
    } else {
        return Ok(text.to_owned());
    }
    // 按源跨度稳定排序后逆序应用；同位置插入也须逆生成顺序，保持逗号在新属性之前。
    edits.sort_by_key(|edit| (edit.0, edit.1));
    let mut out = text.to_owned();
    for (start, end, replacement) in edits.into_iter().rev() {
        out.replace_range(start + offset..end + offset, &replacement);
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    fn value(s: &str) -> Value {
        serde_json::from_str(&to_json(s).unwrap()).unwrap()
    }

    #[test]
    fn strips_comments_and_trailing_commas() {
        let src = "\u{feff}{\n  // 行注释\n  \"a\": 1, /* 块\n注释 */\n  \"b\": [1, 2, ],\n}\n";
        assert_eq!(value(src), json!({"a": 1, "b": [1, 2]}));
    }
    #[test]
    fn keeps_string_content() {
        let src =
            r#"{"url": "https://x//y", "c": "/* no */", "q": "say \"hi\", // ok", "t": ",}"}"#;
        assert_eq!(
            value(src),
            json!({"url":"https://x//y","c":"/* no */","q":"say \"hi\", // ok","t":",}"})
        );
    }
    #[test]
    fn keeps_line_numbers_in_errors() {
        let err = to_json("{\n// c\n/* a\nb */\n\"a\": }").unwrap_err();
        assert!(format!("{err:#}").contains("line 5"), "{err:#}");
    }

    #[test]
    fn edits_one_top_level_scalar_without_reformatting() {
        // 输出手写；新增/删除只改变本项目承诺的源片段。
        for (name, source, key, next, expected) in [
            (
                "替换",
                "{\"a\": 1, /*注释*/ \"b\":true}",
                "a",
                "14",
                "{\"a\": 14, /*注释*/ \"b\":true}",
            ),
            (
                "BOM换行",
                "\u{feff}{\r\n\t\"a\":1,\r\n}\r\n",
                "a",
                "false",
                "\u{feff}{\r\n\t\"a\":false,\r\n}\r\n",
            ),
            (
                "字符串",
                r#"{"a":"//中文"}"#,
                "a",
                r#""转义\"\\中""#,
                r#"{"a":"转义\"\\中"}"#,
            ),
            ("删除首项", "{\"a\":1,\"b\":2}", "a", "", "{\"b\":2}"),
            (
                "删除中项",
                "{\"a\":1, \"b\":2, \"c\":3}",
                "b",
                "",
                "{\"a\":1,  \"c\":3}",
            ),
            ("删除末项", "{\"a\":1,\"b\":2}", "b", "", "{\"a\":1}"),
            ("删除唯一项", "{\"a\":1,}", "a", "", "{}"),
            (
                "夹注释",
                "{\"a\" /*x*/ : /*y*/ 1, //z\n}",
                "a",
                "",
                "{ /*x*/  /*y*/  //z\n}",
            ),
            ("新增空对象", "{}", "a", "14", "{\n  \"a\": 14\n}"),
            (
                "单行末属性紧邻右括号时新增",
                "{\"files.exclude\":[\"/ignored_dir/\"]}",
                "editor.fontSize",
                "15",
                "{\"files.exclude\":[\"/ignored_dir/\"],\n  \"editor.fontSize\": 15\n}",
            ),
            (
                "新增尾注释",
                "{\n\t\"a\":1 //保留\n}\n",
                "b",
                "true",
                "{\n\t\"a\":1, //保留\n\t\"b\": true\n}\n",
            ),
            (
                "新增尾逗号",
                "{\r\n  \"a\":1,\r\n}\r\n",
                "b",
                "\"\"",
                "{\r\n  \"a\":1,\r\n  \"b\": \"\"\r\n}\r\n",
            ),
            ("原样数值", "{\"a\":1.0}", "a", "1.0", "{\"a\":1.0}"),
            (
                "浮点与整数等值不重写",
                "{\"editor.fontSize\": 14.0}",
                "editor.fontSize",
                "14",
                "{\"editor.fontSize\": 14.0}",
            ),
            ("删除不存在", "{/*a*/}", "a", "", "{/*a*/}"),
            (
                "点号键",
                "{\"editor.fontSize\":13,\"editor\":{\"fontSize\":9}}",
                "editor.fontSize",
                "14",
                "{\"editor.fontSize\":14,\"editor\":{\"fontSize\":9}}",
            ),
        ] {
            assert_eq!(
                edit_top_level(source, key, next).unwrap(),
                expected,
                "{name}"
            );
            to_json(expected).unwrap();
        }
        for (source, key, next, reason) in [
            ("{\"a\":1,\"a\":2}", "a", "3", "重复键"),
            ("{\"a\":{}}", "a", "1", "不是可编辑的标量"),
            ("{}", "a", "null", "只支持"),
            ("[]", "a", "1", "顶层必须是对象"),
            ("{\"a\":1 /*", "a", "2", "JSON 格式错误"),
            ("{\"a\":1 \"b\":2}", "a", "2", "JSON 格式错误"),
            ("{'a':1}", "a", "2", "JSON 格式错误"),
        ] {
            let error = format!("{:#}", edit_top_level(source, key, next).unwrap_err());
            assert!(error.contains(reason), "{source}: {error}");
        }
    }
}
