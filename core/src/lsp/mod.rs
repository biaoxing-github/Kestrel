//! LSP 服务唯一所有者：按根/语言懒启动，串行处理命令和服务消息。
mod catalog;
mod cmake;
mod install;
pub mod protocol;
mod text;
mod transport;

use crate::hub::{Event, Hub};
use anyhow::{Context, Result, bail, ensure};
use protocol::{Pending, Requests};
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::{Arc, mpsc};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};
use transport::{Incoming, Transport};

pub enum Command {
    // 镜像随消费者而非 LSP 会话生存；与 LSP 命令共用有序队列。
    TextSeed(u64, i32, Vec<u8>),
    TextEdit(u64, i32, usize, usize, Vec<u8>),
    TextForget(u64),
    TextSnapshot(u64, i32, mpsc::Sender<Option<Arc<String>>>),
    Configure(u64, String, Value, bool),
    CloseSession(u64),
    CmakeContexts(u64, Value),
    Open {
        session: u64,
        doc: u64,
        version: i32,
        path: String,
        language: String,
    },
    Flush(u64, u64, i32),
    Save(u64, u64),
    Close(u64, u64),
    Request {
        session: u64,
        req: u64,
        doc: u64,
        version: i32,
        kind: String,
        params: Value,
    },
    Cancel(u64, u64),
    Restart(u64, u64),
    Install(u64, String),
    Servers(u64),
    InstallProgress(String, Value),
    Wire(u64, Incoming),
    Stop,
}
pub struct Lsp {
    sender: mpsc::Sender<Command>,
    thread: Option<JoinHandle<()>>,
}
impl Lsp {
    pub fn new(hub: Arc<Hub<Event>>, directory: PathBuf, manifest: String) -> Self {
        let (sender, receiver) = mpsc::channel();
        let worker = sender.clone();
        let thread = thread::Builder::new()
            .name("lsp".into())
            .spawn(move || Manager::new(hub, worker, directory, &manifest).run(receiver))
            .expect("创建LSP管理线程");
        Self {
            sender,
            thread: Some(thread),
        }
    }
    /// Git 工作线程在合并后经同一命令序列读取点时正文。
    pub fn text_sender(&self) -> mpsc::Sender<Command> {
        self.sender.clone()
    }

    /// 桥接入口已完成owned拷贝，发送不等待服务响应。
    pub fn send(&self, command: Command) {
        self.sender.send(command).expect("LSP管理线程仍在运行");
    }
}
impl Drop for Lsp {
    fn drop(&mut self) {
        let _ = self.sender.send(Command::Stop);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

type Key = (String, String);
struct Document {
    path: String,
    language: String,
    version: i32,
    key: Key,
    sent: Option<i32>,
    // 仅已打开的 Incremental 实例积累编辑；新服务以最近镜像为准。
    incremental: bool,
    changes: Vec<Value>,
    // 初始化期间保存仍需在didOpen之后补发didSave。
    saved: bool,
}
enum Phase {
    Starting,
    Ready,
    Stopping {
        deadline: Instant,
        shutdown: Option<u64>,
    },
}
struct Service {
    generation: u64,
    session: u64,
    key: Key,
    transport: Transport,
    phase: Phase,
    initialize: u64,
    capabilities: Value,
    sync: u64,
    requests: Requests,
    queued: Vec<Command>,
    idle: Option<Instant>,
    diagnostics: HashMap<String, Value>,
    // 项目参数未就绪时，ready消息仍保留可操作的原因。
    context_message: String,
}
struct Manager {
    closing_session: Option<u64>,
    hub: Arc<Hub<Event>>,
    sender: mpsc::Sender<Command>,
    session: u64,
    workspace: String,
    settings: Value,
    next: u64,
    services: HashMap<Key, Service>,
    documents: HashMap<u64, Document>,
    texts: HashMap<u64, text::Text>,
    blocked: HashSet<Key>,
    missing: HashSet<Key>,
    stopping: bool,
    catalog: Result<Arc<catalog::Catalog>>,
    installs: HashMap<String, install::Task>,
    install_progress: HashMap<String, Value>,
    cmake_contexts: Value,
    databases: HashMap<Key, cmake::Database>,
}

/// 按服务请求的section取配置；文件系统资格由调用方确定，回复逻辑保持纯函数。
fn configuration(settings: &Value, section: &str, python_path: Option<&Path>) -> Value {
    if section == "python"
        && let Some(path) = python_path
    {
        return json!({"pythonPath": path.to_string_lossy()});
    }
    // gopls使用section=gopls；现有配置直接存于lsp.go.settings。
    if section == "gopls" {
        return settings.clone();
    }
    if section == "java" && settings["java"].is_null() {
        return json!({});
    }
    let mut value = settings;
    for part in section.split('.').filter(|part| !part.is_empty()) {
        value = &value[part];
    }
    value.clone()
}

impl Manager {
    fn new(
        hub: Arc<Hub<Event>>,
        sender: mpsc::Sender<Command>,
        directory: PathBuf,
        manifest: &str,
    ) -> Self {
        let catalog = catalog::Catalog::new(directory, manifest).map(Arc::new);
        if let Ok(catalog) = &catalog
            && let Err(error) = install::cleanup(catalog)
        {
            log::error!("LSP安装残留清理：{error:#}");
            hub.push(Event::Error {
                source: "lsp.install".into(),
                message: format!("{error:#}"),
            });
        }
        Self {
            closing_session: None,
            hub,
            sender,
            session: 0,
            workspace: String::new(),
            settings: json!({}),
            next: 1,
            services: HashMap::new(),
            documents: HashMap::new(),
            texts: HashMap::new(),
            blocked: HashSet::new(),
            missing: HashSet::new(),
            stopping: false,
            catalog,
            installs: HashMap::new(),
            install_progress: HashMap::new(),
            cmake_contexts: json!([]),
            databases: HashMap::new(),
        }
    }
    fn id(&mut self) -> u64 {
        let id = self.next;
        self.next += 1;
        id
    }
    fn status(&self, service: &Service, state: &str, message: &str) {
        let message = if message.is_empty() && state == "ready" {
            service.context_message.as_str()
        } else {
            message
        };
        self.hub.push(Event::LspStatus(service.session,json!({"serverGen":service.generation,"root":service.key.0,"language":service.key.1,"state":state,"message":message,
            "triggerCharacters":service.capabilities["completionProvider"]["triggerCharacters"].as_array().cloned().unwrap_or_default()})));
    }
    fn reply_error(&self, pending: Pending, message: &str) {
        self.hub.push(Event::LspResponse(pending.req,json!({"session":pending.session,"serverGen":pending.server,"doc":pending.doc,"version":pending.version,"kind":pending.kind,"result":null,"error":{"code":-32800,"message":message}})));
    }
    fn root(&self, path: &str, language: &str) -> Result<String> {
        let markers = self.settings[language]["roots"]
            .as_array()
            .context("缺少LSP根标记配置")?;
        let parent = Path::new(path).parent().context("文档无父目录")?;
        if matches!(language, "c" | "cpp") {
            return cmake::root(Path::new(path), &self.workspace, markers)
                .context("C/C++文档无根目录");
        }
        let ancestors: Vec<_> = parent.ancestors().collect();
        let found = ancestors
            .iter()
            .find(|dir| {
                markers
                    .iter()
                    .any(|marker| dir.join(marker.as_str().expect("已校验根标记")).exists())
            })
            .or_else(|| ancestors.iter().find(|dir| dir.join(".git").exists()));
        Ok(found
            .map(|p| p.to_string_lossy().replace('\\', "/"))
            .unwrap_or_else(|| {
                if self.workspace.is_empty() {
                    parent.to_string_lossy().replace('\\', "/")
                } else {
                    self.workspace.clone()
                }
            }))
    }
    fn initialize(&mut self, key: &Key) -> Result<()> {
        if self.services.contains_key(key) || self.blocked.contains(key) || self.stopping {
            return Ok(());
        }
        let catalog = self
            .catalog
            .as_ref()
            .map_err(|e| anyhow::anyhow!("{e:#}"))?;
        let entry = catalog.entry(&key.1)?;
        let languages = entry
            .languages()
            .into_iter()
            .map(str::to_owned)
            .collect::<Vec<_>>();
        let resolved = catalog.resolve(entry, &self.settings[&key.1])?;
        let Some(mut command) = resolved.command else {
            self.blocked.insert(key.clone());
            if resolved.installable {
                self.missing.insert(key.clone());
            } else {
                self.missing.remove(key);
            }
            let generation = self.id();
            self.hub.push(Event::LspStatus(self.session,json!({"serverGen":generation,"root":key.0,"language":key.1,"languages":languages,"state":"missing","message":resolved.message,"installable":resolved.installable,"missingPrerequisite":resolved.prerequisite})));
            return Ok(());
        };
        let mut context_message = String::new();
        if matches!(key.1.as_str(), "c" | "cpp") {
            let database = cmake::database(
                &key.0,
                &self.settings[&key.1],
                &self.cmake_contexts,
                &command,
            )?;
            cmake::apply(&mut command, &database);
            context_message = database.message.clone();
            self.databases.insert(key.clone(), database);
        }
        if key.1 == "java" && command.iter().any(|part| part.contains("${dataDir}")) {
            // jdtls的数据目录必须按根隔离；路径摘要仅用于这一实际契约。
            let hash =
                xxhash_rust::xxh3::xxh3_128(key.0.replace('\\', "/").to_lowercase().as_bytes());
            let directory = Path::new(&std::env::var("LOCALAPPDATA").context("缺少LOCALAPPDATA")?)
                .join("Kestrel/jdtls")
                .join(
                    self.settings["instanceKey"]
                        .as_str()
                        .context("缺少jdtls实例身份")?,
                )
                .join(
                    self.settings["workspaceKey"]
                        .as_str()
                        .context("缺少jdtls工作区身份")?,
                )
                .join(format!("{hash:032x}"));
            std::fs::create_dir_all(&directory)?;
            for part in &mut command {
                *part = part.replace("${dataDir}", &directory.to_string_lossy());
            }
        }
        let generation = self.id();
        let initialize = self.id();
        let sender = self.sender.clone();
        let transport = Transport::spawn(&command, &key.0, &key.1, move |message| {
            let _ = sender.send(Command::Wire(generation, message));
        });
        let transport = match transport {
            Ok(value) => value,
            Err(error) => {
                let missing = self.settings[&key.1]["commandExplicit"] != true
                    && error.chain().any(|e| {
                        e.downcast_ref::<std::io::Error>()
                            .is_some_and(|e| e.kind() == std::io::ErrorKind::NotFound)
                    });
                self.blocked.insert(key.clone());
                if missing {
                    self.missing.insert(key.clone());
                } else {
                    self.missing.remove(key);
                }
                let mut status = json!({"serverGen":generation,"root":key.0,"language":key.1,"state":if missing{"missing"}else{"error"},"message":format!("{error:#}"),"installable":false,"missingPrerequisite":null});
                if missing {
                    status["languages"] = json!(languages);
                }
                self.hub.push(Event::LspStatus(self.session, status));
                return Ok(());
            }
        };
        let service = Service {
            generation,
            session: self.session,
            key: key.clone(),
            transport,
            phase: Phase::Starting,
            initialize,
            capabilities: Value::Null,
            sync: 0,
            requests: Requests::default(),
            queued: Vec::new(),
            idle: None,
            diagnostics: HashMap::new(),
            context_message,
        };
        let root_uri = protocol::file_uri(&key.0)?;
        service.transport.send(json!({"jsonrpc":"2.0","id":initialize,"method":"initialize","params":{
            "processId":std::process::id(),"rootUri":root_uri,"workspaceFolders":[{"uri":root_uri,"name":Path::new(&key.0).file_name().unwrap_or_default().to_string_lossy()}],
            "capabilities":{"general":{"positionEncodings":["utf-16"]},"workspace":{"configuration":true},
                "textDocument":{"synchronization":{"dynamicRegistration":false,"didSave":true},
                    "completion":{"dynamicRegistration":false,"completionItem":{"snippetSupport":false,"insertReplaceSupport":false,"documentationFormat":["markdown","plaintext"]}},
                    "hover":{"dynamicRegistration":false,"contentFormat":["markdown","plaintext"]},
                    "definition":{"dynamicRegistration":false,"linkSupport":true},
                    "references":{"dynamicRegistration":false},"callHierarchy":{"dynamicRegistration":false},
                    "implementation":{"dynamicRegistration":false,"linkSupport":true},"formatting":{"dynamicRegistration":false},
                    "publishDiagnostics":{"versionSupport":true}}}}}))?;
        self.status(&service, "starting", "");
        self.services.insert(key.clone(), service);
        Ok(())
    }
    fn notify(service: &Service, method: &str, params: Value) -> Result<()> {
        service
            .transport
            .send(json!({"jsonrpc":"2.0","method":method,"params":params}))
    }
    /// 移出服务只是借用边界；任何stdio错误都在丢弃实例前结束其请求并报告。
    fn with_service(&mut self, key: &Key, run: impl FnOnce(&mut Self, &mut Service) -> Result<()>) {
        if let Some(mut service) = self.services.remove(key) {
            match run(self, &mut service) {
                Ok(()) => {
                    self.services.insert(key.clone(), service);
                }
                Err(error) => {
                    self.status(&service, "error", &format!("{error:#}"));
                    self.end_requests(&mut service, "服务通信失败");
                    self.blocked.insert(key.clone());
                    self.missing.remove(key);
                }
            }
        }
    }
    fn open_doc(&mut self, service: &Service, doc: u64) -> Result<()> {
        let document = self.documents.get_mut(&doc).expect("已打开文档");
        if document.sent.is_none() {
            let text = &self.texts[&doc];
            Self::notify(
                service,
                "textDocument/didOpen",
                json!({"textDocument":{"uri":protocol::file_uri(&document.path)?,"languageId":document.language,"version":text.version,"text":text.value.as_str()}}),
            )?;
            document.version = text.version;
            document.sent = Some(text.version);
            document.incremental = service.sync == 2;
            document.changes.clear();
        }
        Ok(())
    }
    fn change_doc(&mut self, service: &Service, doc: u64) -> Result<()> {
        self.open_doc(service, doc)?;
        let document = self.documents.get_mut(&doc).expect("已打开文档");
        if document.sent != Some(document.version) {
            let text = &self.texts[&doc];
            assert_eq!(text.version, document.version, "flush 必须使用当前镜像版本");
            let changes = if document.incremental {
                std::mem::take(&mut document.changes)
            } else {
                vec![json!({"text":text.value.as_str()})]
            };
            Self::notify(
                service,
                "textDocument/didChange",
                json!({"textDocument":{"uri":protocol::file_uri(&document.path)?,"version":document.version},"contentChanges":changes}),
            )?;
            document.sent = Some(document.version);
        }
        Ok(())
    }
    fn shutdown(&mut self, service: &mut Service) -> Result<()> {
        if matches!(service.phase, Phase::Stopping { .. }) {
            return Ok(());
        }
        let ready = matches!(service.phase, Phase::Ready);
        let id = ready.then(|| self.id());
        self.end_requests(service, "服务已停止");
        service.phase = Phase::Stopping {
            deadline: Instant::now() + Duration::from_secs(2),
            shutdown: id,
        };
        if let Some(id) = id {
            service
                .transport
                .send(json!({"jsonrpc":"2.0","id":id,"method":"shutdown"}))?;
        }
        Ok(())
    }
    fn end_requests(&self, service: &mut Service, message: &str) {
        for pending in service.requests.drain() {
            self.reply_error(pending, message);
        }
        for command in service.queued.drain(..) {
            if let Command::Request {
                session,
                req,
                doc,
                version,
                kind,
                ..
            } = command
            {
                self.reply_error(
                    Pending {
                        calls: None,
                        session,
                        server: service.generation,
                        req,
                        doc,
                        version,
                        kind,
                    },
                    message,
                );
            }
        }
    }
    fn save_doc(&mut self, service: &Service, doc: u64) -> Result<()> {
        self.change_doc(service, doc)?;
        let document = self.documents.get_mut(&doc).expect("已打开文档");
        let save = &service.capabilities["textDocumentSync"]["save"];
        if save == true || save.is_object() {
            let mut params = json!({"textDocument":{"uri":protocol::file_uri(&document.path)?}});
            if save["includeText"] == true {
                params["text"] = json!(self.texts[&doc].value.as_str());
            }
            Self::notify(service, "textDocument/didSave", params)?;
        }
        document.saved = false;
        Ok(())
    }
    fn process_request(&mut self, service: &mut Service, command: Command) -> Result<()> {
        let Command::Request {
            session,
            req,
            doc,
            version,
            kind,
            params,
        } = command
        else {
            unreachable!("仅请求入队")
        };
        if session != self.session
            || self
                .documents
                .get(&doc)
                .is_none_or(|d| d.version != version)
        {
            return Ok(());
        }
        let capability = match kind.as_str() {
            "completion" => "completionProvider",
            "hover" => "hoverProvider",
            "definition" => "definitionProvider",
            "implementation" => "implementationProvider",
            "references" => "referencesProvider",
            "prepareCallHierarchy" => "callHierarchyProvider",
            "formatting" => "documentFormattingProvider",
            _ => bail!("未支持的LSP kind"),
        };
        if service.capabilities[capability].is_null() || service.capabilities[capability] == false {
            self.reply_error(
                Pending {
                    calls: None,
                    session,
                    server: service.generation,
                    req,
                    doc,
                    version,
                    kind,
                },
                "服务未声明该能力",
            );
            return Ok(());
        }
        self.change_doc(service, doc)?;
        let document = &self.documents[&doc];
        let mut parameters = json!({"textDocument":{"uri":protocol::file_uri(&document.path)?}});
        if kind == "formatting" {
            parameters["options"] = params;
        } else {
            parameters["position"] = json!({"line":params["line"],"character":params["character"]});
            if kind == "references" {
                parameters["context"] = json!({"includeDeclaration":false});
            } else if kind == "completion" {
                parameters["context"] =
                    json!({"triggerKind":params["triggerKind"].as_u64().unwrap_or(1)});
                if let Some(character) = params.get("triggerCharacter") {
                    parameters["context"]["triggerCharacter"] = character.clone();
                }
            }
        }
        let id = self.id();
        if let Some(old) = service.requests.insert(
            id,
            Pending {
                calls: None,
                session,
                server: service.generation,
                req,
                doc,
                version,
                kind: kind.clone(),
            },
        ) {
            Self::notify(service, "$/cancelRequest", json!({"id":old}))?;
        }
        service.transport.send(json!({"jsonrpc":"2.0","id":id,"method":format!("textDocument/{kind}"),"params":parameters}))?;
        Ok(())
    }
    fn server_request(&self, service: &Service, message: &Value) -> Result<()> {
        let method = message["method"].as_str().context("缺少method")?;
        let params = &message["params"];
        let valid = match method {
            "workspace/configuration" => {
                serde_json::from_value::<lsp_types::ConfigurationParams>(params.clone()).map(|_| ())
            }
            "window/workDoneProgress/create" => {
                serde_json::from_value::<lsp_types::WorkDoneProgressCreateParams>(params.clone())
                    .map(|_| ())
            }
            "window/showMessageRequest" => {
                serde_json::from_value::<lsp_types::ShowMessageRequestParams>(params.clone())
                    .map(|_| ())
            }
            _ => Ok(()),
        };
        if let Err(error) = valid {
            log::warn!("LSP服务请求参数无效：{error}；{message}");
            return service.transport.send(json!({"jsonrpc":"2.0","id":message["id"],"error":{"code":-32602,"message":error.to_string()}}));
        }
        let mut reply = json!({"jsonrpc":"2.0","id":message["id"],"result":null});
        match method {
            "workspace/configuration" => {
                let root = Path::new(&service.key.0);
                let python_path = if service.key.1 == "python" && root.join(".venv").is_dir() {
                    Some(root.join(".venv/Scripts/python.exe"))
                } else {
                    None
                };
                reply["result"] = Value::Array(
                    params["items"]
                        .as_array()
                        .expect("已按ConfigurationParams校验")
                        .iter()
                        .map(|item| {
                            let section = item["section"].as_str().unwrap_or("");
                            configuration(
                                &self.settings[&service.key.1]["settings"],
                                section,
                                python_path.as_deref(),
                            )
                        })
                        .collect(),
                );
            }
            "window/workDoneProgress/create" => {}
            "window/showMessageRequest" => {
                self.status(service, "ready", params["message"].as_str().unwrap_or(""))
            }
            _ => {
                reply.as_object_mut().expect("对象").remove("result");
                reply["error"] =
                    json!({"code":-32601,"message":format!("不支持的服务端请求：{method}")});
                if method == "client/registerCapability" {
                    self.status(
                        service,
                        "ready",
                        "不支持服务端动态注册能力，请检查 core.log",
                    );
                    log::warn!("LSP dynamic registration rejected: {params}");
                }
            }
        }
        service.transport.send(reply)
    }
    fn message(&mut self, service: &mut Service, message: Value) -> Result<()> {
        if let Err(error) = protocol::validate_message(&message) {
            log::warn!("LSP消息无效：{error:#}；{message}");
            if message.get("id").is_some() && message.get("method").is_some() {
                let id = &message["id"];
                service.transport.send(json!({"jsonrpc":"2.0","id":if id.is_string() || id.is_number() { id } else { &Value::Null },"error":{"code":-32600,"message":format!("{error:#}")}}))?;
            }
            return Ok(());
        }
        if message["method"].is_string() {
            if message.get("id").is_some() {
                return self.server_request(service, &message);
            }
            if message["method"] == "textDocument/publishDiagnostics"
                && service.session == self.session
            {
                let params = &message["params"];
                let parsed =
                    serde_json::from_value::<lsp_types::PublishDiagnosticsParams>(params.clone());
                let path = match parsed
                    .map_err(anyhow::Error::from)
                    .and_then(|p| protocol::file_path(p.uri.as_str()))
                {
                    Ok(path) => path,
                    result => {
                        log::warn!("LSP诊断消息无效：{result:?}；{message}");
                        return Ok(());
                    }
                };
                // 服务端可能使用不同盘符大小写；已打开文档统一用自身路径索引诊断。
                let (doc, path) = self
                    .documents
                    .iter()
                    .find(|(_, d)| d.key == service.key && d.path.eq_ignore_ascii_case(&path))
                    .map(|(id, document)| (Some(*id), document.path.clone()))
                    .unwrap_or((None, path));
                let value = json!({"session":service.session,"serverGen":service.generation,"path":path,"doc":doc,"version":params["version"],"items":params["diagnostics"]});
                service.diagnostics.insert(path, value.clone());
                self.hub.push(Event::Diagnostics(service.session, value));
            } else if message["method"] == "window/showMessage" {
                self.status(
                    service,
                    "ready",
                    message["params"]["message"].as_str().unwrap_or(""),
                );
            }
            return Ok(());
        }
        let Some(id) = message["id"].as_u64() else {
            return Ok(());
        };
        if id == service.initialize {
            ensure!(
                message["error"].is_null(),
                "initialize失败：{}",
                message["error"]
            );
            service.capabilities = message["result"]["capabilities"].clone();
            ensure!(
                service.capabilities["positionEncoding"]
                    .as_str()
                    .unwrap_or("utf-16")
                    == "utf-16",
                "服务未采用UTF-16"
            );
            let sync = &service.capabilities["textDocumentSync"];
            service.sync = sync.as_u64().or(sync["change"].as_u64()).unwrap_or(0);
            ensure!(matches!(service.sync, 1 | 2), "服务未提供正文同步能力");
            Self::notify(service, "initialized", json!({}))?;
            if let Phase::Stopping { shutdown, .. } = &mut service.phase {
                let id = self.id();
                *shutdown = Some(id);
                service
                    .transport
                    .send(json!({"jsonrpc":"2.0","id":id,"method":"shutdown"}))?;
                return Ok(());
            }
            service.phase = Phase::Ready;
            self.status(service, "ready", "");
            let docs: Vec<_> = self
                .documents
                .iter()
                .filter(|(_, d)| d.key == service.key)
                .map(|(id, _)| *id)
                .collect();
            for doc in docs {
                self.open_doc(service, doc)?;
                if self.documents[&doc].saved {
                    self.save_doc(service, doc)?;
                }
            }
            for request in std::mem::take(&mut service.queued) {
                self.process_request(service, request)?;
            }
        } else if matches!(&service.phase,Phase::Stopping{shutdown:Some(shutdown),..} if *shutdown==id)
        {
            Self::notify(service, "exit", Value::Null)?;
        } else {
            let version = service.requests_version(id, &self.documents);
            if let Some(mut pending) =
                service
                    .requests
                    .take(id, self.session, service.generation, version)
            {
                let result = if message["error"].is_null() {
                    if pending.kind == "prepareCallHierarchy" {
                        match pending.advance_calls(&message["result"]) {
                            Ok(protocol::CallStep::Request(method, item)) => {
                                // 每一段都换用新 RPC id，仍由同一个前端请求负责取消和版本校验。
                                let id = self.id();
                                service.requests.insert(id, pending);
                                return service.transport.send(json!({"jsonrpc":"2.0","id":id,
                                    "method":method,"params":{"item":item}}));
                            }
                            Ok(protocol::CallStep::Done(targets)) => Ok(targets),
                            Err(e) => Err(e),
                        }
                    } else {
                        protocol::normalize(&pending.kind, &message["result"])
                    }
                } else {
                    Ok(Value::Null)
                };
                let (result, error) = match result {
                    Ok(result) => (result, message["error"].clone()),
                    Err(error) => (
                        Value::Null,
                        json!({"code":-32603,"message":format!("{error:#}")}),
                    ),
                };
                self.hub.push(Event::LspResponse(pending.req,json!({"session":pending.session,"serverGen":pending.server,"doc":pending.doc,"version":pending.version,"kind":pending.kind,"result":result,"error":error})));
            }
        }
        Ok(())
    }
    fn servers(&self, defer_java: bool) -> Result<()> {
        let catalog = self
            .catalog
            .as_ref()
            .map_err(|e| anyhow::anyhow!("{e:#}"))?;
        let mut items = Vec::new();
        for entry in &catalog.entries {
            for language in entry.languages().into_iter().filter(|language| {
                !(defer_java && *language == "java")
                    && self.settings[language]["command"].is_array()
            }) {
                let mut value = catalog.status(
                    entry,
                    &self.settings[language],
                    self.installs.contains_key(&entry.install_key()),
                )?;
                value["language"] = json!(language);
                items.push(value);
            }
        }
        self.hub
            .push(Event::LspServers(self.session, json!({"items":items})));
        Ok(())
    }
    fn install(&mut self, language: String) -> Result<()> {
        let catalog = self
            .catalog
            .as_ref()
            .map_err(|e| anyhow::anyhow!("{e:#}"))?
            .clone();
        let entry = catalog.entry(&language)?.clone();
        let key = entry.install_key();
        if let Some(progress) = self.install_progress.get(&key)
            && self.installs.contains_key(&key)
        {
            self.hub
                .push(Event::LspInstallProgress(self.session, progress.clone()));
            return Ok(());
        }
        let resolved = catalog.resolve(&entry, &self.settings[&language])?;
        if resolved.command.is_some() || !resolved.installable {
            let kind = if resolved.prerequisite.is_some() {
                "prerequisite"
            } else {
                "configuration"
            };
            let message = if resolved.command.is_some() {
                "已有可用语言服务，不覆盖".to_owned()
            } else {
                resolved.message
            };
            let value = json!({"language":language,"languages":entry.languages(),"name":entry.name,"version":entry.version,"phase":if resolved.command.is_some(){"completed"}else{"failed"},"downloadedBytes":0,"totalBytes":null,"message":message,"error":if resolved.command.is_some(){Value::Null}else{json!({"kind":kind,"message":message})}});
            install::log_failure(&value);
            self.hub
                .push(Event::LspInstallProgress(self.session, value));
            return Ok(());
        }
        let sender = self.sender.clone();
        let name = key.clone();
        // 在排出下一条install前登记快照，首个后台进度尚未到达时也不能重入。
        self.install_progress.insert(key.clone(), json!({"language":language,"languages":entry.languages(),"name":entry.name,"version":entry.version,
            "phase":"preparing","downloadedBytes":0,"totalBytes":null,"message":"准备安装","error":null}));
        let task = install::spawn(catalog, entry, move |mut value| {
            value["language"] = json!(language);
            let _ = sender.send(Command::InstallProgress(name.clone(), value));
        })?;
        self.installs.insert(key, task);
        self.servers(false)
    }
    fn command(&mut self, command: Command) -> Result<()> {
        match command {
            Command::CloseSession(session) if session == self.session => {
                self.documents.clear();
                let keys: Vec<_> = self.services.keys().cloned().collect();
                for key in keys {
                    self.with_service(&key, |manager, service| manager.shutdown(service));
                }
                self.closing_session = Some(session);
            }
            Command::Configure(session, workspace, settings, defer_java) => {
                let reset = session != self.session || workspace != self.workspace;
                let changed: HashSet<_> = ["go", "python", "java", "c", "cpp"]
                    .into_iter()
                    .filter(|language| reset || settings[language] != self.settings[language])
                    .map(str::to_owned)
                    .collect();
                let keys: Vec<_> = self
                    .services
                    .keys()
                    .filter(|key| changed.contains(&key.1))
                    .cloned()
                    .collect();
                for key in keys {
                    self.with_service(&key, |manager, service| manager.shutdown(service));
                }
                if reset {
                    self.documents.clear();
                    self.blocked.clear();
                    self.missing.clear();
                    self.cmake_contexts = json!([]);
                    self.databases.clear();
                } else {
                    self.blocked.retain(|key| !changed.contains(&key.1));
                    self.missing.retain(|key| !changed.contains(&key.1));
                    for document in self
                        .documents
                        .values_mut()
                        .filter(|d| changed.contains(&d.language))
                    {
                        document.sent = None;
                    }
                }
                self.session = session;
                self.workspace = workspace;
                self.settings = settings;
                self.servers(defer_java)?;
                if reset {
                    for value in self.install_progress.values() {
                        if value["phase"] != "completed" && value["phase"] != "failed" {
                            self.hub
                                .push(Event::LspInstallProgress(self.session, value.clone()));
                        }
                    }
                }
            }
            Command::CmakeContexts(session, contexts) if session == self.session => {
                self.cmake_contexts = contexts;
                let keys: HashSet<_> = self
                    .documents
                    .values()
                    .filter(|d| matches!(d.language.as_str(), "c" | "cpp"))
                    .map(|d| d.key.clone())
                    .collect();
                for key in keys {
                    let database = (|| -> Result<cmake::Database> {
                        let command: Vec<String> =
                            serde_json::from_value(self.settings[&key.1]["command"].clone())
                                .context("clangd command")?;
                        cmake::database(
                            &key.0,
                            &self.settings[&key.1],
                            &self.cmake_contexts,
                            &command,
                        )
                    })();
                    let database = match database {
                        Ok(database) => database,
                        Err(error) => {
                            self.blocked.insert(key.clone());
                            self.missing.remove(&key);
                            let generation = self.id();
                            self.hub.push(Event::LspStatus(
                                self.session,
                                json!({"serverGen":generation,"root":key.0,"language":key.1,"state":"error","message":format!("CMake上下文：{error:#}")}),
                            ));
                            self.with_service(&key, |manager, service| manager.shutdown(service));
                            continue;
                        }
                    };
                    if self.databases.get(&key) == Some(&database) {
                        continue;
                    }
                    self.databases.insert(key.clone(), database);
                    self.blocked.remove(&key);
                    self.missing.remove(&key);
                    for doc in self.documents.values_mut().filter(|d| d.key == key) {
                        doc.sent = None;
                    }
                    self.with_service(&key, |manager, service| manager.shutdown(service));
                }
            }
            Command::TextSeed(doc, version, bytes) => {
                let next = text::Text::new(version, bytes);
                if let Some(document) = self.documents.get_mut(&doc)
                    && document.sent.is_some()
                    && document.incremental
                {
                    let previous = &self.texts[&doc];
                    assert_eq!(version, previous.version + 1, "重载必须换正文版本");
                    document.changes.push(previous.replacement(&next));
                }
                self.texts.insert(doc, next);
            }
            Command::TextEdit(doc, version, start, len, insert) => {
                let document = self.documents.get_mut(&doc);
                let incremental = document
                    .as_ref()
                    .is_some_and(|d| d.sent.is_some() && d.incremental);
                let change = self.texts.get_mut(&doc).expect("消费者已初始化镜像").edit(
                    version,
                    start,
                    len,
                    &insert,
                    incremental,
                );
                if let Some(change) = change {
                    document.expect("增量服务已打开正文").changes.push(change);
                }
            }
            Command::TextForget(doc) => {
                self.texts.remove(&doc);
            }
            Command::TextSnapshot(doc, version, reply) => {
                let snapshot = self
                    .texts
                    .get(&doc)
                    .filter(|text| text.version == version)
                    .map(|text| text.value.clone());
                // Git 可以在进程关停时取消等待。
                let _ = reply.send(snapshot);
            }
            Command::Open {
                session,
                doc,
                version,
                path,
                language,
            } if session == self.session => {
                assert_eq!(
                    version, self.texts[&doc].version,
                    "先同步镜像再打开 LSP 文档"
                );
                let key = (self.root(&path, &language)?, language.clone());
                self.documents.insert(
                    doc,
                    Document {
                        path,
                        language,
                        version,
                        key: key.clone(),
                        sent: None,
                        incremental: false,
                        changes: Vec::new(),
                        saved: false,
                    },
                );
                self.initialize(&key)?;
                self.with_service(&key, |manager, service| {
                    if matches!(service.phase, Phase::Ready) && service.session == session {
                        manager.open_doc(service, doc)?;
                        let path = &manager.documents[&doc].path;
                        let cached_path = service
                            .diagnostics
                            .keys()
                            .find(|cached| cached.eq_ignore_ascii_case(path))
                            .cloned();
                        if let Some(cached_path) = cached_path {
                            let mut value = service
                                .diagnostics
                                .remove(&cached_path)
                                .expect("刚找到的诊断缓存");
                            if cached_path != *path {
                                // 未打开文件的旧拼写已进入Problems，先撤回再补发文档路径。
                                manager.hub.push(Event::Diagnostics(
                                    session,
                                    json!({"session":session,"serverGen":service.generation,
                                        "path":cached_path,"doc":null,"version":null,"items":[]}),
                                ));
                            }
                            // 补发时也迁移缓存键，避免编辑清除时找不到同一份诊断。
                            value["doc"] = json!(doc);
                            value["path"] = json!(path);
                            service.diagnostics.insert(path.clone(), value.clone());
                            manager.hub.push(Event::Diagnostics(session, value));
                        }
                    }
                    service.idle = None;
                    Ok(())
                });
            }
            Command::Flush(session, doc, version) if session == self.session => {
                if let Some(document) = self.documents.get_mut(&doc) {
                    document.version = version;
                    let key = document.key.clone();
                    self.with_service(&key, |manager, service| {
                        if matches!(service.phase, Phase::Ready) {
                            manager.change_doc(service, doc)?;
                        }
                        Ok(())
                    });
                }
            }
            Command::Save(session, doc) if session == self.session => {
                if let Some(document) = self.documents.get_mut(&doc) {
                    document.saved = true;
                    let key = document.key.clone();
                    self.with_service(&key, |manager, service| {
                        if matches!(service.phase, Phase::Ready) {
                            manager.save_doc(service, doc)?;
                        }
                        Ok(())
                    });
                }
            }
            Command::Close(session, doc) if session == self.session => {
                if let Some(document) = self.documents.remove(&doc)
                    && let Some(service) = self.services.get_mut(&document.key)
                {
                    service.queued.retain(|command| !matches!(command,Command::Request{doc:pending,..} if *pending==doc));
                    for id in service.requests.close_document(doc) {
                        if matches!(service.phase, Phase::Ready) {
                            Self::notify(service, "$/cancelRequest", json!({"id":id}))?;
                        }
                    }
                    if document.sent.is_some() && matches!(service.phase, Phase::Ready) {
                        Self::notify(
                            service,
                            "textDocument/didClose",
                            json!({"textDocument":{"uri":protocol::file_uri(&document.path)?}}),
                        )?;
                    }
                    if !self.documents.values().any(|d| d.key == document.key) {
                        service.idle = Some(Instant::now());
                    }
                }
            }
            request @ Command::Request { .. } => {
                let (session, doc) = if let Command::Request { session, doc, .. } = &request {
                    (*session, *doc)
                } else {
                    unreachable!()
                };
                if session != self.session {
                    return Ok(());
                }
                if let Some(document) = self.documents.get(&doc) {
                    let key = document.key.clone();
                    if self.services.contains_key(&key) {
                        self.with_service(&key, |manager, service| {
                            if matches!(service.phase, Phase::Ready) {
                                manager.process_request(service, request)?;
                            } else if matches!(service.phase, Phase::Starting) {
                                service.queued.push(request);
                            } else if let Command::Request {
                                session,
                                req,
                                doc,
                                version,
                                kind,
                                ..
                            } = request
                            {
                                manager.reply_error(
                                    Pending {
                                        calls: None,
                                        session,
                                        req,
                                        doc,
                                        version,
                                        kind,
                                        server: service.generation,
                                    },
                                    "服务正在停止",
                                );
                            }
                            Ok(())
                        });
                    } else if let Command::Request {
                        session,
                        req,
                        doc,
                        version,
                        kind,
                        ..
                    } = request
                    {
                        self.reply_error(
                            Pending {
                                calls: None,
                                session,
                                req,
                                doc,
                                version,
                                kind,
                                server: 0,
                            },
                            "语言服务不可用，请显式重启",
                        );
                    }
                }
            }
            Command::Cancel(session, req) if session == self.session => {
                for service in self.services.values_mut() {
                    service
                        .queued
                        .retain(|q| !matches!(q,Command::Request{req:r,..} if *r==req));
                    if let Some(id) = service.requests.cancel(req) {
                        Self::notify(service, "$/cancelRequest", json!({"id":id}))?;
                    }
                }
            }
            Command::Restart(session, doc) if session == self.session => {
                if let Some(document) = self.documents.get(&doc) {
                    let key = document.key.clone();
                    self.blocked.remove(&key);
                    self.missing.remove(&key);
                    for doc in self.documents.values_mut().filter(|d| d.key == key) {
                        doc.sent = None;
                    }
                    if self.services.contains_key(&key) {
                        self.with_service(&key, |manager, service| manager.shutdown(service));
                    } else {
                        self.initialize(&key)?;
                    }
                }
            }
            Command::Install(session, language) if session == self.session => {
                if let Err(error) = self.install(language.clone()) {
                    let value = json!({"language":language,"name":null,"version":null,"phase":"failed","downloadedBytes":0,"totalBytes":null,"message":format!("{error:#}"),"error":{"kind":"configuration","message":format!("{error:#}")}});
                    install::log_failure(&value);
                    self.hub
                        .push(Event::LspInstallProgress(self.session, value));
                }
            }
            Command::Servers(session) if session == self.session => self.servers(false)?,
            Command::InstallProgress(key, value) => {
                let terminal = value["phase"] == "completed" || value["phase"] == "failed";
                if terminal {
                    self.installs.remove(&key);
                }
                if value["phase"] == "completed" {
                    // 不动仍可用的外部实例；missing文档保留了最新全文，解除该语言阻塞即可懒启动。
                    let languages: Vec<_> = value["languages"]
                        .as_array()
                        .into_iter()
                        .flatten()
                        .filter_map(Value::as_str)
                        .collect();
                    let missing: Vec<_> = self
                        .missing
                        .iter()
                        .filter(|key| languages.contains(&key.1.as_str()))
                        .cloned()
                        .collect();
                    for key in &missing {
                        self.blocked.remove(key);
                        self.missing.remove(key);
                    }
                    for document in self
                        .documents
                        .values_mut()
                        .filter(|d| missing.contains(&d.key) && !self.services.contains_key(&d.key))
                    {
                        document.sent = None;
                    }
                }
                self.install_progress.insert(key, value.clone());
                self.hub
                    .push(Event::LspInstallProgress(self.session, value));
                if !self.stopping && terminal {
                    self.servers(false)?;
                }
            }
            Command::Wire(generation, incoming) => {
                let key = self
                    .services
                    .iter()
                    .find(|(_, s)| s.generation == generation)
                    .map(|(k, _)| k.clone());
                if let Some(key) = key {
                    let mut service = self.services.remove(&key).expect("消息服务");
                    let result = match incoming {
                        Incoming::Message(value) => self.message(&mut service, value),
                        Incoming::Closed(error) => Err(anyhow::anyhow!(
                            error.unwrap_or_else(|| "语言服务进程退出".into())
                        )),
                    };
                    if let Err(error) = result {
                        if matches!(service.phase, Phase::Stopping { .. }) {
                            self.status(&service, "stopped", "");
                        } else {
                            self.status(&service, "error", &format!("{error:#}"));
                            self.blocked.insert(key.clone());
                            self.missing.remove(&key);
                        }
                        self.end_requests(&mut service, "服务已退出");
                    } else {
                        self.services.insert(key, service);
                    }
                }
            }
            Command::Stop => {
                self.stopping = true;
                for task in self.installs.values() {
                    task.cancel();
                }
                // 不等待可能阻塞的下载；释放任务登记后管理线程可按服务生命周期退出。
                self.installs.clear();
                self.documents.clear();
                let keys: Vec<_> = self.services.keys().cloned().collect();
                for key in keys {
                    self.with_service(&key, |manager, service| manager.shutdown(service));
                }
            }
            _ => {}
        }
        Ok(())
    }
    fn tick(&mut self) {
        let idle = Duration::from_secs_f64(
            self.settings["idleShutdownMinutes"]
                .as_f64()
                .unwrap_or(10.0)
                * 60.0,
        );
        let keys: Vec<_> = self.services.keys().cloned().collect();
        for key in keys {
            let mut service = self.services.remove(&key).expect("现有服务");
            let check = (|| -> Result<Option<std::process::ExitStatus>> {
                if service.idle.is_some_and(|start| start.elapsed() >= idle) {
                    self.shutdown(&mut service)?;
                }
                service.transport.exited()
            })();
            let exited = match check {
                Ok(exited) => exited,
                Err(error) => {
                    log::error!("LSP {} {} 回收检查：{error:#}", key.0, key.1);
                    self.status(&service, "error", &format!("{error:#}"));
                    self.end_requests(&mut service, "服务回收失败");
                    self.blocked.insert(key);
                    continue;
                }
            };
            let expired =
                matches!(&service.phase,Phase::Stopping{deadline,..} if Instant::now()>=*deadline);
            if expired || exited.is_some() {
                if matches!(service.phase, Phase::Stopping { .. }) {
                    self.status(
                        &service,
                        "stopped",
                        if expired {
                            "语言服务关闭超时，已终止"
                        } else {
                            ""
                        },
                    );
                } else {
                    self.status(&service, "error", "语言服务异常退出");
                    self.blocked.insert(key.clone());
                    self.missing.remove(&key);
                }
                self.end_requests(&mut service, "服务已退出");
            } else {
                self.services.insert(key, service);
            }
        }
        if self.services.is_empty()
            && let Some(session) = self.closing_session.take()
        {
            self.hub.push(Event::LspSessionClosed(session));
        }
        if !self.stopping {
            let keys: HashSet<_> = self.documents.values().map(|d| d.key.clone()).collect();
            for key in keys {
                if !self.services.contains_key(&key)
                    && let Err(error) = self.initialize(&key)
                {
                    self.blocked.insert(key.clone());
                    log::error!("LSP {} {} 初始化：{error:#}", key.0, key.1);
                    self.hub.push(Event::LspStatus(self.session,json!({"serverGen":0,"root":key.0,"language":key.1,"state":"error","message":format!("{error:#}")})));
                }
            }
        }
    }
    fn run(mut self, receiver: mpsc::Receiver<Command>) {
        loop {
            // 没有回收截止时间时直接阻塞，不为未启用或活动中的LSP引入空闲轮询。
            let idle = Duration::from_secs_f64(
                self.settings["idleShutdownMinutes"]
                    .as_f64()
                    .unwrap_or(10.0)
                    * 60.0,
            );
            let deadline = self
                .services
                .values()
                .filter_map(|service| match service.phase {
                    Phase::Stopping { deadline, .. } => Some(deadline),
                    _ => service.idle.map(|start| start + idle),
                })
                .min();
            let command = if let Some(deadline) = deadline {
                receiver.recv_timeout(deadline.saturating_duration_since(Instant::now()))
            } else {
                receiver
                    .recv()
                    .map_err(|_| mpsc::RecvTimeoutError::Disconnected)
            };
            match command {
                Ok(command) => {
                    if let Err(error) = self.command(command) {
                        // 发送管道错误可能在移出服务后发生，同一输入不能触发自动拉起循环。
                        for document in self.documents.values() {
                            if !self.services.contains_key(&document.key) {
                                self.blocked.insert(document.key.clone());
                            }
                        }
                        log::error!("LSP：{error:#}");
                        self.hub.push(Event::LspStatus(self.session,json!({"serverGen":0,"root":self.workspace,"language":"","state":"error","message":format!("{error:#}")})));
                    }
                }
                Err(mpsc::RecvTimeoutError::Disconnected) => break,
                Err(mpsc::RecvTimeoutError::Timeout) => {}
            }
            self.tick();
            if self.stopping && self.services.is_empty() && self.installs.is_empty() {
                break;
            }
        }
    }
}

impl Service {
    fn requests_version(&self, id: u64, documents: &HashMap<u64, Document>) -> Option<i32> {
        self.requests
            .document(id)
            .and_then(|doc| documents.get(&doc).map(|d| d.version))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn first_frame_defers_only_automatic_java_catalog() {
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, _) = mpsc::channel();
        let entry = |language| {
            json!({"name":language,"language":language,"version":"1",
            "method":"wheels","command":["${installDir}/fixture.exe"],"downloads":[{"localFile":std::env::temp_dir().join("kestrel-catalog-missing.zip"),"archive":"zip","sha256":"0".repeat(64)}]})
        };
        let manifest = json!([entry("java"), entry("python")]).to_string();
        let dir = std::env::temp_dir().join(format!("kestrel-catalog-{}", std::process::id()));
        let mut manager = Manager::new(hub.clone(), sender, dir, &manifest);
        let settings = json!({
            "java":{"command":["fixture-java-missing"],"commandExplicit":true},
            "python":{"command":["fixture-python-missing"],"commandExplicit":true}
        });
        let languages = |events: Vec<Event>, session| {
            events
                .into_iter()
                .find_map(|event| match event {
                    Event::LspServers(id, value) if id == session => Some(
                        value["items"]
                            .as_array()
                            .unwrap()
                            .iter()
                            .map(|item| item["language"].as_str().unwrap().to_owned())
                            .collect::<Vec<_>>(),
                    ),
                    _ => None,
                })
                .unwrap()
        };
        manager
            .command(Command::Configure(1, "".into(), settings.clone(), true))
            .unwrap();
        let first = languages(hub.drain(), 1);
        manager
            .command(Command::Configure(2, "project".into(), settings, true))
            .unwrap();
        let project = languages(hub.drain(), 2);
        manager.command(Command::Servers(2)).unwrap();
        let current = languages(hub.drain(), 2);
        assert_eq!(
            (first, project, current),
            (
                vec!["python".to_owned()],
                vec!["python".to_owned()],
                vec!["java".to_owned(), "python".to_owned()]
            )
        );
    }
    #[test]
    fn installation_status_refreshes_only_at_start_and_terminal() {
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, receiver) = mpsc::channel();
        let directory =
            std::env::temp_dir().join(format!("kestrel-install-status-{}", std::process::id()));
        let manifest = json!([{"name":"fixture-status","language":"java","version":"1","method":"wheels",
            "command":["${installDir}/fixture.exe"],"downloads":[{
                "localFile":directory.join("missing.zip"),"archive":"zip","sha256":"0".repeat(64)}]}]).to_string();
        let mut manager = Manager::new(hub.clone(), sender, directory.clone(), &manifest);
        manager.settings = json!({"java":{"command":["kestrel-audit-nonexistent-java-command"]}});
        manager.install("java".into()).unwrap();
        let snapshots = |events: Vec<Event>| {
            events
                .into_iter()
                .filter_map(|event| match event {
                    Event::LspServers(_, value) => Some(value["items"][0]["installing"].clone()),
                    _ => None,
                })
                .collect::<Vec<_>>()
        };
        let started = snapshots(hub.drain());
        manager
            .command(Command::InstallProgress(
                "fixture-status@1".into(),
                json!({"phase":"extracting"}),
            ))
            .unwrap();
        let intermediate = snapshots(hub.drain());
        // 真实安装工作者已释放事务资源后再结束夹具，避免清目录与后台读文件竞争。
        loop {
            if let Command::InstallProgress(_, value) =
                receiver.recv_timeout(Duration::from_secs(1)).unwrap()
                && (value["phase"] == "completed" || value["phase"] == "failed")
            {
                break;
            }
        }
        manager
            .command(Command::InstallProgress(
                "fixture-status@1".into(),
                json!({"phase":"failed"}),
            ))
            .unwrap();
        let terminal = snapshots(hub.drain());
        std::fs::remove_dir_all(directory).unwrap();
        assert_eq!(
            (started, intermediate, terminal),
            (vec![json!(true)], vec![], vec![json!(false)])
        );
    }

    #[test]
    fn workspace_change_does_not_replay_finished_installations() {
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, _) = mpsc::channel();
        // 空清单使本项只测试消息状态，不探测本机工具或启动安装。
        let mut manager = Manager::new(hub.clone(), sender, PathBuf::new(), "[]");
        for (language, phase) in [
            ("go", "completed"),
            ("java", "failed"),
            ("python", "downloading"),
        ] {
            manager
                .command(Command::InstallProgress(
                    language.into(),
                    json!({"language":language,"phase":phase}),
                ))
                .unwrap();
        }
        hub.drain();
        manager
            .command(Command::Configure(2, "workspace".into(), json!({}), false))
            .unwrap();
        let replayed: Vec<_> = hub
            .drain()
            .into_iter()
            .filter_map(|event| match event {
                Event::LspInstallProgress(session, value) => {
                    Some((session, value["language"].as_str().unwrap().to_owned()))
                }
                _ => None,
            })
            .collect();
        assert_eq!(replayed, [(2, "python".to_owned())]);
    }

    #[test]
    fn configuration_sections_and_python_interpreter() {
        let settings = json!({"python": {"pythonPath": "D:/chosen/python.exe", "venvPath": "D:/envs"},
            "basedpyright": {"analysis": {"diagnosticMode": "openFilesOnly"}}});
        let automatic = Path::new("D:/中文 project/.venv/Scripts/python.exe");
        let gopls = json!({"gofumpt": true});
        let cases = [
            (
                "python",
                &settings,
                None,
                json!({"pythonPath": "D:/chosen/python.exe", "venvPath": "D:/envs"}),
            ),
            (
                "python",
                &settings,
                Some(automatic),
                json!({"pythonPath": "D:/中文 project/.venv/Scripts/python.exe"}),
            ),
            (
                "basedpyright.analysis",
                &settings,
                Some(automatic),
                json!({"diagnosticMode": "openFilesOnly"}),
            ),
            ("missing", &settings, None, Value::Null),
            ("python", &Value::Null, None, Value::Null),
            ("gopls", &gopls, None, json!({"gofumpt": true})),
            ("", &settings, None, settings.clone()),
            ("java", &json!({}), None, json!({})),
        ];
        for (section, settings, python_path, expected) in cases {
            assert_eq!(
                configuration(settings, section, python_path),
                expected,
                "section={section}, python_path={python_path:?}"
            );
        }
    }

    #[test]
    fn startup_not_found_status_contains_all_service_languages() {
        let mut random = [0; 8];
        getrandom::fill(&mut random).unwrap();
        let directory =
            std::env::temp_dir().join(format!("kestrel-status-{:x}", u64::from_le_bytes(random)));
        std::fs::create_dir_all(directory.join("fixture-clangd/1")).unwrap();
        let manifest = json!([{
            "name":"fixture-clangd", "language":"cpp", "languageAliases":["c"],
            "version":"1", "method":"zip", "command":["kestrel-g6-missing-launcher.exe"],
            "downloads":[{"localFile":directory.join("unused.zip"),"archive":"zip",
                "sha256":"0".repeat(64)}]
        }])
        .to_string();
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, _) = mpsc::channel();
        let mut manager = Manager::new(hub.clone(), sender, directory.clone(), &manifest);
        manager.session = 7;
        manager.settings = json!({"cpp":{
            "command":["kestrel-g6-missing-default.exe"], "commandExplicit":false
        }});
        let key = (
            directory.to_string_lossy().replace('\\', "/"),
            "cpp".to_owned(),
        );
        manager.initialize(&key).unwrap();
        let status = hub
            .drain()
            .into_iter()
            .find_map(|event| match event {
                Event::LspStatus(7, value) => Some(value),
                _ => None,
            })
            .unwrap();
        std::fs::remove_dir_all(&directory).unwrap();
        assert!(
            manager.missing.contains(&key)
                && status["state"] == "missing"
                && status["languages"] == json!(["c", "cpp"]),
            "实际启动返回NotFound时必须带上共享服务的languages：{status}"
        );
    }

    #[test]
    fn cmake_context_failure_is_isolated_to_its_root() {
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, _) = mpsc::channel();
        let mut manager = Manager::new(hub.clone(), sender, PathBuf::new(), "[]");
        manager.session = 7;
        manager.settings = json!({
            "c":{"command":["clangd","--compile-commands-dir=argument"],"compileCommandsDir":"setting"},
            "cpp":{"command":["clangd"]}
        });
        let failed = ("C:/failed-root".to_owned(), "c".to_owned());
        let healthy = ("C:/healthy-root".to_owned(), "cpp".to_owned());
        manager.documents.insert(
            1,
            Document {
                path: "C:/failed-root/a.c".into(),
                language: "c".into(),
                version: 0,
                incremental: false,
                changes: Vec::new(),
                key: failed.clone(),
                sent: None,
                saved: false,
            },
        );
        manager.documents.insert(
            2,
            Document {
                path: "C:/healthy-root/a.cpp".into(),
                language: "cpp".into(),
                version: 0,
                incremental: false,
                changes: Vec::new(),
                key: healthy.clone(),
                sent: None,
                saved: false,
            },
        );
        let result = manager.command(Command::CmakeContexts(7, json!([])));
        let isolated = result.is_ok()
            && manager.blocked.contains(&failed)
            && !manager.blocked.contains(&healthy)
            && manager.databases.contains_key(&healthy)
            && hub.drain().iter().any(|event| {
                matches!(event, Event::LspStatus(7, value)
                    if value["root"] == failed.0 && value["state"] == "error")
            });
        assert!(isolated, "单个CMake根出错后其余clangd根仍应继续处理");
    }

    #[test]
    fn completed_install_only_unblocks_missing_services() {
        let hub = Arc::new(Hub::new(|| {}));
        let (sender, _) = mpsc::channel();
        let mut manager = Manager::new(hub, sender, PathBuf::new(), "[]");
        let missing = ("C:/missing-root".into(), "java".into());
        let failed = ("C:/failed-root".into(), "java".into());
        let explicit = ("C:/explicit-root".into(), "java".into());
        manager
            .blocked
            .extend([missing.clone(), failed.clone(), explicit.clone()]);
        manager.missing.insert(missing.clone());
        manager
            .command(Command::InstallProgress(
                "jdtls@1".into(),
                json!({"phase":"completed","languages":["java"]}),
            ))
            .unwrap();
        assert!(
            !manager.blocked.contains(&missing)
                && manager.blocked.contains(&failed)
                && manager.blocked.contains(&explicit)
                && !manager.missing.contains(&missing),
            "安装只应解除因服务缺失造成的阻塞，保留服务崩溃及显式命令失败"
        );
    }
}
