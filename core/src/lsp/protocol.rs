//! LSP 3.17 数据边界：URI、UTF-16、服务结果归一化与在途请求身份。
use anyhow::{Context, Result, bail, ensure};
use percent_encoding::{AsciiSet, NON_ALPHANUMERIC, percent_decode_str, utf8_percent_encode};
use serde_json::{Value, json};
use std::collections::HashMap;

/// 一帧已完整读出后，JSON-RPC语义错误只拒绝本条消息，不破坏后续帧。
pub fn validate_message(value: &Value) -> Result<()> {
    ensure!(
        value.is_object() && value["jsonrpc"] == "2.0",
        "无效JSON-RPC消息"
    );
    if let Some(id) = value.get("id") {
        ensure!(
            id.is_string() || id.is_number() || id.is_null(),
            "无效JSON-RPC id"
        );
    }
    if let Some(method) = value.get("method") {
        ensure!(method.is_string(), "method必须为字符串");
        if let Some(params) = value.get("params") {
            ensure!(
                params.is_object() || params.is_array() || params.is_null(),
                "params必须为对象或数组"
            );
        }
    } else {
        ensure!(
            value.get("id").is_some()
                && (value.get("result").is_some() ^ value.get("error").is_some()),
            "响应必须含id及result/error之一"
        );
    }
    Ok(())
}

/// 复用 lsp-types 的严格 URI 解析和 percent-encoding，不以字符串删前缀解码。
pub fn file_uri(path: &str) -> Result<String> {
    let path = path.replace('\\', "/");
    const FILE_PATH: &AsciiSet = &NON_ALPHANUMERIC
        .remove(b'/')
        .remove(b':')
        .remove(b'-')
        .remove(b'_')
        .remove(b'.')
        .remove(b'~');
    let escaped = utf8_percent_encode(&path, FILE_PATH).to_string();
    let value = if path.starts_with("//") {
        format!("file:{escaped}")
    } else if path.starts_with('/') {
        format!("file://{escaped}")
    } else {
        format!("file:///{escaped}")
    };
    let _: lsp_types::Uri = value.parse()?;
    Ok(value)
}

pub fn file_path(uri: &str) -> Result<String> {
    let uri: lsp_types::Uri = uri.parse()?;
    ensure!(
        uri.scheme()
            .is_some_and(|s| s.as_str().eq_ignore_ascii_case("file")),
        "不支持打开该 URI：{}",
        uri.as_str()
    );
    let path = percent_decode_str(uri.path().as_str()).decode_utf8()?;
    let host = uri.authority().map(|a| a.as_str()).unwrap_or("");
    if !host.is_empty() && host != "localhost" {
        return Ok(format!("//{host}{path}"));
    }
    Ok(
        if path.starts_with('/') && path.as_bytes().get(2) == Some(&b':') {
            path[1..].into()
        } else {
            path.into_owned()
        },
    )
}

fn markdown(value: &Value) -> String {
    match value {
        Value::String(text) => text.clone(),
        Value::Array(items) => items.iter().map(markdown).collect::<Vec<_>>().join("\n\n"),
        Value::Object(item) => {
            let text = item.get("value").and_then(Value::as_str).unwrap_or("");
            if let Some(language) = item.get("language").and_then(Value::as_str) {
                format!(
                    "{}{}\n{text}\n{}",
                    "\u{0060}".repeat(3),
                    language,
                    "\u{0060}".repeat(3)
                )
            } else {
                text.into()
            }
        }
        _ => String::new(),
    }
}

fn edits(value: &Value) -> Result<Value> {
    if value.is_null() {
        return Ok(json!([]));
    }
    Ok(Value::Array(
        value
            .as_array()
            .context("TextEdit 必须是数组")?
            .iter()
            .map(|edit| {
                ensure!(
                    edit["range"].is_object() && edit["newText"].is_string(),
                    "无效 TextEdit"
                );
                Ok(json!({"range":edit["range"],"text":edit["newText"]}))
            })
            .collect::<Result<Vec<_>>>()?,
    ))
}

/// 服务返回的源码位置在后台统一转换为本地路径。
pub fn normalize(kind: &str, value: &Value) -> Result<Value> {
    Ok(match kind {
        "completion" => {
            let empty = Vec::new();
            let list = if value.is_null() {
                &empty
            } else if let Some(items) = value.as_array() {
                items
            } else {
                value["items"].as_array().context("无效 CompletionList")?
            };
            let defaults = &value["itemDefaults"];
            let mut items = Vec::new();
            for item in list {
                ensure!(
                    item["insertTextFormat"].as_u64().unwrap_or(1) == 1,
                    "服务返回了未声明支持的 snippet"
                );
                let text = item["textEdit"]["newText"]
                    .as_str()
                    .or(item["textEditText"].as_str())
                    .or(item["insertText"].as_str())
                    .or(item["label"].as_str())
                    .context("补全缺少插入文本")?;
                let range = item["textEdit"].get("range").or(defaults.get("editRange"));
                ensure!(
                    item["textEdit"].is_null() || range.is_some(),
                    "不支持 InsertReplaceEdit"
                );
                let text_edit = range
                    .map(|r| json!({"range":r,"text":text}))
                    .unwrap_or(Value::Null);
                items.push(json!({"label":item["label"],"detail":item["detail"].as_str().unwrap_or(""),
                    "doc_md":markdown(&item["documentation"]),"filter":item["filterText"].as_str().or(item["label"].as_str()).unwrap_or(""),
                    "sort":item["sortText"].as_str().or(item["label"].as_str()).unwrap_or(""),"insert":text,
                    "textEdit":text_edit,"additionalTextEdits":edits(&item["additionalTextEdits"])?}));
            }
            json!({"incomplete":value["isIncomplete"].as_bool().unwrap_or(false),"items":items})
        }
        "hover" => json!({"md":markdown(&value["contents"]),"range":value["range"]}),
        "definition" | "implementation" | "references" => {
            let one;
            let items = if value.is_null() {
                &[][..]
            } else if let Some(array) = value.as_array() {
                array.as_slice()
            } else {
                one = [value.clone()];
                &one
            };
            let mut result = Vec::new();
            for item in items {
                let linked = item.get("targetUri").is_some();
                let uri = item[if linked { "targetUri" } else { "uri" }]
                    .as_str()
                    .context("跳转目标缺少 URI")?;
                let range = &item[if linked { "targetRange" } else { "range" }];
                result.push(json!({"path":file_path(uri)?,"range":range,"selectionRange":if linked {&item["targetSelectionRange"]} else {range}}));
            }
            json!(result)
        }
        "formatting" => edits(value)?,
        _ => bail!("未支持的 LSP kind：{kind}"),
    })
}

/// JSON-RPC id 和 UI req 分开管理；取消、新版本与新服务实例均使旧响应失效。
#[derive(Clone)]
pub struct Pending {
    pub calls: Option<Box<Calls>>,
    pub session: u64,
    pub server: u64,
    pub req: u64,
    pub doc: u64,
    pub version: i32,
    pub kind: String,
}

/// 一个位置可能对应多个重载。逐个查询，始终只有一个需要取消的 RPC。
#[derive(Clone)]
pub struct Calls {
    roots: std::collections::VecDeque<Value>,
    current: Value,
    incoming: bool,
    targets: Vec<Value>,
    external: usize,
}

pub enum CallStep {
    Request(&'static str, Value),
    Done(Value),
}

impl Pending {
    /// 原样回传服务的 item（含私有 data），上层定位到调用点，下层定位到方法名。
    pub fn advance_calls(&mut self, value: &Value) -> Result<CallStep> {
        let list = if value.is_null() {
            &[][..]
        } else {
            value.as_array().context("无效的调用层级列表")?.as_slice()
        };
        if let Some(calls) = self.calls.as_mut() {
            for row in list {
                let item = &row[if calls.incoming { "from" } else { "to" }];
                let uri = item["uri"].as_str().context("调用目标缺少 URI")?;
                let parsed: lsp_types::Uri = uri.parse()?;
                if !parsed
                    .scheme()
                    .is_some_and(|s| s.as_str().eq_ignore_ascii_case("file"))
                {
                    calls.external += 1;
                    continue;
                }
                let path = file_path(uri)?;
                let name = item["name"].as_str().context("调用目标缺少名称")?;
                let ranges = if calls.incoming {
                    row["fromRanges"]
                        .as_array()
                        .context("调用位置缺失")?
                        .as_slice()
                } else {
                    &[]
                };
                let ranges = if ranges.is_empty() {
                    std::slice::from_ref(&item["selectionRange"])
                } else {
                    ranges
                };
                for range in ranges {
                    let start: lsp_types::Position =
                        serde_json::from_value(range["start"].clone())?;
                    calls
                        .targets
                        .push(json!({"path":path,"range":{"start":start},
                        "name":name,"incoming":calls.incoming}));
                }
            }
            if calls.incoming {
                calls.incoming = false;
                return Ok(CallStep::Request(
                    "callHierarchy/outgoingCalls",
                    calls.current.take(),
                ));
            }
        } else {
            self.calls = Some(Box::new(Calls {
                roots: list.iter().cloned().collect(),
                current: Value::Null,
                incoming: false,
                targets: Vec::new(),
                external: 0,
            }));
        }
        let calls = self.calls.as_mut().expect("已收到调用层级根节点");
        if let Some(item) = calls.roots.pop_front() {
            ensure!(
                item["name"].is_string() && item["uri"].is_string(),
                "无效的调用层级根节点"
            );
            calls.current = item.clone();
            calls.incoming = true;
            return Ok(CallStep::Request("callHierarchy/incomingCalls", item));
        }
        Ok(CallStep::Done(
            json!({"items":std::mem::take(&mut calls.targets),"external":calls.external}),
        ))
    }
}
#[derive(Default)]
pub struct Requests {
    pending: HashMap<u64, Pending>,
    latest: HashMap<(u64, String), u64>,
}
impl Requests {
    pub fn document(&self, id: u64) -> Option<u64> {
        self.pending.get(&id).map(|p| p.doc)
    }
    pub fn insert(&mut self, id: u64, pending: Pending) -> Option<u64> {
        let old = self.latest.insert((pending.doc, pending.kind.clone()), id);
        if let Some(old) = old {
            self.pending.remove(&old);
        }
        self.pending.insert(id, pending);
        old
    }
    pub fn cancel(&mut self, req: u64) -> Option<u64> {
        let id = self
            .pending
            .iter()
            .find(|(_, pending)| pending.req == req)
            .map(|(id, _)| *id)?;
        let pending = self.pending.remove(&id).expect("已找到请求");
        self.latest.remove(&(pending.doc, pending.kind));
        Some(id)
    }
    pub fn take(
        &mut self,
        id: u64,
        session: u64,
        server: u64,
        version: Option<i32>,
    ) -> Option<Pending> {
        let pending = self.pending.remove(&id)?;
        let latest = self.latest.remove(&(pending.doc, pending.kind.clone()));
        (pending.session == session
            && pending.server == server
            && Some(pending.version) == version
            && latest == Some(id))
        .then_some(pending)
    }
    pub fn close_document(&mut self, doc: u64) -> Vec<u64> {
        let ids: Vec<_> = self
            .pending
            .iter()
            .filter(|(_, pending)| pending.doc == doc)
            .map(|(id, _)| *id)
            .collect();
        for id in &ids {
            let pending = self.pending.remove(id).expect("已找到文档请求");
            self.latest.remove(&(doc, pending.kind));
        }
        ids
    }
    pub fn drain(&mut self) -> Vec<Pending> {
        self.latest.clear();
        self.pending.drain().map(|(_, p)| p).collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn utf16_uri_and_result_shapes() {
        for (path, uri) in [
            (
                "D:/中文 x/😀.go",
                "file:///D:/%E4%B8%AD%E6%96%87%20x/%F0%9F%98%80.go",
            ),
            ("/tmp/a#b.go", "file:///tmp/a%23b.go"),
            (
                "//server/share/中文.go",
                "file://server/share/%E4%B8%AD%E6%96%87.go",
            ),
        ] {
            assert_eq!(file_uri(path).unwrap(), uri);
            assert_eq!(file_path(uri).unwrap(), path);
        }
        assert!(file_path("jdt://contents/foo").is_err());
        assert_eq!(file_path("file:%C3%A9:x").unwrap(), "é:x");
        let item = json!({"label":"中文","documentation":{"kind":"markdown","value":"说明"}});
        assert_eq!(
            normalize("completion", &json!([item.clone()])).unwrap()["items"],
            normalize("completion", &json!({"items":[item],"isIncomplete":true})).unwrap()["items"]
        );
    }
    #[test]
    fn hierarchy_preserves_opaque_roots_and_distinct_call_sites() {
        let mut request = Pending {
            calls: None,
            session: 1,
            server: 2,
            req: 3,
            doc: 4,
            version: 1,
            kind: "prepareCallHierarchy".into(),
        };
        let roots = json!([{"name":"a","uri":"file:///D:/A.java","data":{"id":1}},{"name":"b","uri":"file:///D:/B.java","data":{"id":2}}]);
        let mut step = request.advance_calls(&roots).unwrap();
        for root in roots.as_array().unwrap() {
            assert!(
                matches!(step, CallStep::Request("callHierarchy/incomingCalls",ref item) if item == root)
            );
            let incoming = json!([{"from":{"uri":"file:///D:/Caller.java","name":"load"},
                "fromRanges":[{"start":{"line":2,"character":7}},{"start":{"line":4,"character":12}}]}]);
            assert!(
                matches!(request.advance_calls(&incoming).unwrap(),CallStep::Request("callHierarchy/outgoingCalls",item) if item == *root)
            );
            step = request.advance_calls(&Value::Null).unwrap();
        }
        let CallStep::Done(result) = step else {
            panic!("应已处理所有重载")
        };
        assert_eq!(result["items"].as_array().unwrap().len(), 4);
        assert_eq!(
            result["items"][1]["range"]["start"],
            json!({"line":4,"character":12})
        );
    }
    #[test]
    fn stale_response_filtering() {
        for (session, server, version, cancel, supersede, accepted) in [
            (1, 2, Some(3), false, false, true),
            (9, 2, Some(3), false, false, false),
            (1, 9, Some(3), false, false, false),
            (1, 2, Some(4), false, false, false),
            (1, 2, None, false, false, false),
            (1, 2, Some(3), true, false, false),
            (1, 2, Some(3), false, true, false),
        ] {
            let mut requests = Requests::default();
            let pending = Pending {
                calls: None,
                session: 1,
                server: 2,
                req: 10,
                doc: 4,
                version: 3,
                kind: "hover".into(),
            };
            requests.insert(1, pending.clone());
            if cancel {
                assert_eq!(requests.cancel(10), Some(1));
            }
            if supersede {
                assert_eq!(requests.insert(2, Pending { req: 11, ..pending }), Some(1));
            }
            assert_eq!(
                requests.take(1, session, server, version).is_some(),
                accepted
            );
        }
    }
    #[test]
    fn malformed_message_envelopes() {
        for (value, valid) in [
            (
                json!({"jsonrpc":"2.0","id":7,"method":"workspace/configuration","params":{"items":[]}}),
                true,
            ),
            (
                json!({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics","params":{}}),
                true,
            ),
            (json!({"jsonrpc":"2.0","id":7,"result":null}), true),
            (json!({"id":7,"method":"x"}), false),
            (json!({"jsonrpc":"2.0","id":{},"method":"x"}), false),
            (
                json!({"jsonrpc":"2.0","id":7,"method":"x","params":3}),
                false,
            ),
            (json!({"jsonrpc":"2.0","id":7}), false),
            (
                json!({"jsonrpc":"2.0","id":7,"result":null,"error":{}}),
                false,
            ),
        ] {
            assert_eq!(validate_message(&value).is_ok(), valid, "{value}");
        }
    }
}
