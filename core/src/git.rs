//! Git P0：单一工作线程串行执行读写，事件只通过 Hub 返回。
use crate::hub::{Event, Hub};
use crate::lsp::Command as LspCommand;
use anyhow::{Context, Result, bail};
use serde_json::{Value, json};
use std::collections::{HashMap, VecDeque};
use std::ffi::OsString;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::SystemTime;

mod branches;
mod buffer_diff;
pub use buffer_diff::Input;

enum Request {
    Open(u64, PathBuf),
    Refresh(u64, u64, bool),
    Branches(u64, u64),
    Fetch(u64, u64),
    Switch(u64, u64, String, Option<String>),
    BufferDiff(Input),
    Stage(u64, u64, String, bool),
    Commit(u64, u64, String),
    Stop,
}
/// 请求按入队次序执行；写操作不受刷新合并影响。
struct Worker {
    sender: mpsc::Sender<Request>,
    thread: Option<JoinHandle<()>>,
    active: Arc<Mutex<bool>>,
}
/// Core 创建时不启动线程；首次打开工作区才建立串行队列。
pub struct Git {
    worker: Mutex<Option<Worker>>,
    hub: Arc<Hub<Event>>,
    mirror: mpsc::Sender<LspCommand>,
}
impl Git {
    pub fn new(hub: Arc<Hub<Event>>, text: mpsc::Sender<LspCommand>) -> Self {
        Self {
            worker: Mutex::new(None),
            hub,
            mirror: text,
        }
    }
    pub fn open(&self, repo: u64, root: &str) {
        let mut slot = self.worker.lock().expect("Git 队列锁中毒");
        if let Some(worker) = slot.as_ref() {
            let running = worker.active.lock().expect("Git 生命周期锁中毒");
            if *running {
                // 与空队列退出共用锁，判断存活和入队是同一个操作。
                worker
                    .sender
                    .send(Request::Open(repo, root.into()))
                    .expect("Git 工作线程存活");
                return;
            }
        }
        slot.take();
        if root.is_empty() {
            self.hub.push(Event::GitStatus(
                repo,
                json!({"repoGen":repo,"root":"","gitDir":"","state":"notRepository","message":""}),
            ));
            return;
        }
        {
            let (sender, receiver) = mpsc::channel();
            sender
                .send(Request::Open(repo, root.into()))
                .expect("尚未启动的队列");
            let hub = self.hub.clone();
            let text = self.mirror.clone();
            let active = Arc::new(Mutex::new(true));
            let running = active.clone();
            let thread = std::thread::Builder::new()
                .name("git".into())
                .spawn(move || worker(receiver, hub, running, text))
                .expect("创建 Git 工作线程");
            *slot = Some(Worker {
                sender,
                thread: Some(thread),
                active,
            });
        }
    }
    pub fn refresh(&self, repo: u64, generation: u64, echo_check: bool) {
        self.send(Request::Refresh(repo, generation, echo_check));
    }
    /// 列出本地已有引用，联网抓取必须由用户另行触发。
    pub fn list_branches(&self, repo: u64, generation: u64) {
        self.send(Request::Branches(repo, generation));
    }
    /// 与其他写操作串行，避免在引用更新到一半时读取列表。
    pub fn fetch_branches(&self, repo: u64, operation: u64) {
        self.send(Request::Fetch(repo, operation));
    }
    /// 仅创建跟踪分支时提供完整的远程引用；不覆盖已有本地分支。
    pub fn switch_branch(&self, repo: u64, operation: u64, name: &str, track: Option<&str>) {
        self.send(Request::Switch(
            repo,
            operation,
            name.into(),
            track.map(str::to_owned),
        ));
    }
    pub fn buffer_diff(&self, input: Input) {
        self.send(Request::BufferDiff(input));
    }
    pub fn stage(&self, repo: u64, op: u64, paths: &str, stage: bool) {
        self.send(Request::Stage(repo, op, paths.into(), stage));
    }
    pub fn commit(&self, repo: u64, op: u64, message: &str) {
        self.send(Request::Commit(repo, op, message.into()));
    }
    fn send(&self, request: Request) {
        let slot = self.worker.lock().expect("Git 队列锁中毒");
        let worker = slot.as_ref().expect("工作区已打开");
        let running = worker.active.lock().expect("Git 生命周期锁中毒");
        assert!(*running, "仅向已就绪仓库发送请求");
        worker.sender.send(request).expect("Git 工作线程存活");
    }
}
impl Drop for Worker {
    fn drop(&mut self) {
        if *self.active.lock().expect("Git 生命周期锁中毒") {
            self.sender.send(Request::Stop).expect("Git 工作线程存活");
        }
        self.thread
            .take()
            .expect("只回收一次")
            .join()
            .expect("Git 工作线程退出");
    }
}
/// 仅在线程启动时定位原生 Git；所有后续命令复用路径，不修改宿主环境。
struct GitProgram {
    executable: String,
    path: OsString,
}
impl GitProgram {
    /// 标准 Git for Windows 的 bin/cmd 只是启动器。只识别首个命中的安装，不能越过用户的自定义 Git。
    fn native_dir() -> Option<PathBuf> {
        if std::env::var_os("GIT_EXEC_PATH").is_some() {
            return None;
        }
        let path = std::env::var_os("PATH")?;
        let application = std::env::current_exe().ok()?;
        let dir = std::iter::once(application.parent()?.to_owned())
            .chain(std::env::split_paths(&path).filter(|p| !p.as_os_str().is_empty()))
            .find(|p| p.join("git.exe").is_file())?;
        let name = dir.file_name()?;
        if !dir.is_absolute()
            || !(name.eq_ignore_ascii_case("bin") || name.eq_ignore_ascii_case("cmd"))
        {
            return None;
        }
        let native = dir.parent()?.join("mingw64/libexec/git-core");
        native.join("git.exe").is_file().then_some(native)
    }

    /// 非标准安装或显式覆盖路径时，由原入口自己报告命令目录。
    fn exec_dir() -> Result<PathBuf> {
        if let Some(dir) = Self::native_dir() {
            return Ok(dir);
        }
        let output = git_command("git", true)
            .arg("--exec-path")
            .output()
            .context("定位 Git 可执行文件")?;
        anyhow::ensure!(
            output.status.success(),
            "{}",
            failure_message(&output.stderr, &output.stdout)
        );
        Ok(PathBuf::from(text(output.stdout)?.trim()))
    }

    fn resolve() -> Result<Self> {
        let exec_dir = Self::exec_dir()?;
        let executable = exec_dir.join("git.exe");
        anyhow::ensure!(
            executable.is_file(),
            "Git exec-path 中没有 git.exe：{}",
            executable.display()
        );
        let platform = exec_dir
            .parent()
            .and_then(Path::parent)
            .context("Git 安装目录缺少平台层级")?;
        let installation = platform.parent().context("Git 安装目录缺少根层级")?;
        let mut paths = vec![platform.join("bin"), installation.join("usr/bin")];
        if let Some(home) = git_home() {
            paths.push(PathBuf::from(home).join("bin"));
        }
        paths.extend(std::env::split_paths(
            &std::env::var_os("PATH").unwrap_or_default(),
        ));
        Ok(Self {
            executable: executable.to_str().context("Git 路径不是 UTF-8")?.into(),
            path: std::env::join_paths(paths)?,
        })
    }
}
/// 与 Git for Windows 的 HOME 推导顺序一致，供 PATH 的用户 bin 项使用。
fn git_home() -> Option<OsString> {
    if let Some(home) = std::env::var_os("HOME").filter(|value| !value.is_empty()) {
        return Some(home);
    }
    if let (Some(mut drive), Some(path)) =
        (std::env::var_os("HOMEDRIVE"), std::env::var_os("HOMEPATH"))
    {
        drive.push(path);
        let home = PathBuf::from(&drive);
        let system =
            std::env::var_os("SystemRoot").map(|root| PathBuf::from(root).join("System32"));
        if home.is_dir()
            && !system.is_some_and(|path| {
                path.to_string_lossy()
                    .eq_ignore_ascii_case(&home.to_string_lossy())
            })
        {
            return Some(drive);
        }
    }
    std::env::var_os("USERPROFILE")
}
/// 只读查询通过管道收发，不需要 Windows 为每次调用分配隐藏控制台。
/// 写操作可能调用用户提交钩子，保留原有控制台行为。
fn git_command(executable: &str, read: bool) -> std::process::Command {
    if read {
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            use windows_sys::Win32::System::Threading::DETACHED_PROCESS;
            let mut command = std::process::Command::new(executable);
            command.creation_flags(DETACHED_PROCESS);
            return command;
        }
    }
    crate::proc::command(executable)
}

fn git(
    program: &GitProgram,
    root: &Path,
    args: &[&str],
    input: Option<&str>,
    read: bool,
) -> Result<Vec<u8>> {
    let mut command = git_command(&program.executable, read);
    // 参考 Git for Windows 包装程序行为；HOME/PLINK_PROTOCOL 由 Git 自身初始化。
    command.env("PATH", &program.path).env("MSYSTEM", "MINGW64");
    command
        // 面板传入的是文件名，不把方括号等合法文件名字符当作 pathspec 模式。
        .arg("--literal-pathspecs")
        .arg("-C")
        .arg(root)
        .args(["-c", "core.quotepath=false", "-c", "color.ui=false"])
        .args(args)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    if read {
        command.env("GIT_OPTIONAL_LOCKS", "0");
    }
    if args[0] == "for-each-ref" {
        command.env("GIT_NO_LAZY_FETCH", "1");
    } else if args[0] == "fetch" {
        command.env("GIT_TERMINAL_PROMPT", "0");
    }
    command.stdin(if input.is_some() {
        Stdio::piped()
    } else {
        Stdio::null()
    });
    let mut child = command.spawn().context("启动 git")?;
    if let Some(input) = input {
        child
            .stdin
            .take()
            .expect("已配置 stdin")
            .write_all(input.as_bytes())?;
    }
    let output = child.wait_with_output()?;
    if !output.status.success() {
        // 分支操作保留 Git 诊断中的缩进、文件列表及末尾换行。
        if matches!(args[0], "switch" | "fetch") && !output.stderr.is_empty() {
            bail!("{}", String::from_utf8_lossy(&output.stderr));
        }
        bail!("{}", failure_message(&output.stderr, &output.stdout));
    }
    Ok(output.stdout)
}
fn text(bytes: Vec<u8>) -> Result<String> {
    String::from_utf8(bytes).context("Git 输出不是 UTF-8")
}
/// 保留 Git 的原始失败说明。
fn failure_message(stderr: &[u8], stdout: &[u8]) -> String {
    let error = String::from_utf8_lossy(stderr);
    if error.trim().is_empty() {
        String::from_utf8_lossy(stdout).trim().into()
    } else {
        error.trim().into()
    }
}
/// porcelain v2 -z 的路径单独解析，不能按空白拆路径。
fn parse_status(bytes: &[u8]) -> Result<Value> {
    let data = std::str::from_utf8(bytes)?;
    let mut records = data.split('\0');
    let (mut branch, mut oid) = (String::new(), String::new());
    let (mut ahead, mut behind) = (0, 0);
    let mut files = Vec::new();
    while let Some(record) = records.next() {
        if let Some(value) = record.strip_prefix("# branch.head ") {
            branch = value.into();
        } else if let Some(value) = record.strip_prefix("# branch.oid ") {
            oid = value.into();
        } else if let Some(value) = record.strip_prefix("# branch.ab ") {
            let mut parts = value.split_whitespace();
            ahead = parts
                .next()
                .context("缺少 ahead")?
                .trim_start_matches('+')
                .parse::<u64>()?;
            behind = parts
                .next()
                .context("缺少 behind")?
                .trim_start_matches('-')
                .parse::<u64>()?;
        } else if let Some(path) = record.strip_prefix("? ") {
            files.push(json!({"path": path, "originalPath": "", "x": "?", "y": "?", "hH": null}));
        } else if matches!(record.as_bytes().first(), Some(b'1' | b'2' | b'u')) {
            let columns = if record.starts_with('1') {
                9
            } else if record.starts_with('2') {
                10
            } else {
                11
            };
            let parts: Vec<_> = record.splitn(columns, ' ').collect();
            anyhow::ensure!(
                parts.len() == columns && parts[1].len() == 2,
                "无效 Git 状态记录"
            );
            let old = if record.starts_with('2') {
                records.next().context("重命名缺少旧路径")?
            } else {
                ""
            };
            let ordinary = !record.starts_with('u');
            let blob = ordinary
                .then_some(parts[6])
                .filter(|h| !h.bytes().all(|b| b == b'0'));
            files.push(json!({"path": parts[columns-1], "originalPath": old, "x": &parts[1][..1], "y": &parts[1][1..],
                "hH": blob, "_mH": ordinary.then_some(parts[3]), "_mI": ordinary.then_some(parts[4]),
                "_mW": ordinary.then_some(parts[5])}));
        }
    }
    let detached = branch == "(detached)";
    if detached {
        branch = oid.chars().take(8).collect();
    }
    Ok(
        json!({"branch":branch, "detached":detached, "unborn":oid=="(initial)", "headOid": if oid=="(initial)" {None} else {Some(&oid)}, "ahead":ahead, "behind":behind, "files":files}),
    )
}
fn numstat(bytes: &[u8]) -> Result<(u64, u64)> {
    let mut records = bytes.split(|&b| b == 0);
    let (mut added, mut deleted) = (0, 0);
    while let Some(record) = records.next().filter(|r| !r.is_empty()) {
        let mut parts = record.splitn(3, |&b| b == b'\t');
        let a = parts.next().context("缺少新增行数")?;
        let d = parts.next().context("缺少删除行数")?;
        let path = parts.next().context("缺少 numstat 路径")?;
        if path.is_empty() {
            records.next().context("缺少旧路径")?;
            records.next().context("缺少新路径")?;
        }
        if a != b"-" {
            added += std::str::from_utf8(a)?.parse::<u64>()?;
            deleted += std::str::from_utf8(d)?.parse::<u64>()?;
        }
    }
    Ok((added, deleted))
}
fn status_files(program: &GitProgram, root: &Path) -> Result<Value> {
    parse_status(&git(
        program,
        root,
        &[
            "status",
            "--porcelain=v2",
            "-z",
            "--branch",
            "--untracked-files=all",
        ],
        None,
        true,
    )?)
}
/// 完整文件状态先展示；只有需要运行原 numstat 查询时才发布待统计阶段。
fn status_counts(
    program: &GitProgram,
    root: &Path,
    value: &mut Value,
    preview: impl FnOnce(&Value),
) {
    let (a, d) = if value["unborn"] == true {
        (Value::Null, Value::Null)
    } else if value["files"]
        .as_array()
        .expect("状态文件列表")
        .iter()
        .all(|file| file["x"] == "?")
    {
        // status 已确认没有已跟踪改动；未跟踪文件不参与 HEAD 净行数。
        // 有任何已跟踪改动仍交给原命令，保留子模块 ignore、重命名和净变化语义。
        (json!(0), json!(0))
    } else {
        value["countsPending"] = json!(true);
        preview(value);
        value
            .as_object_mut()
            .expect("状态对象")
            .remove("countsPending");
        match git(
            program,
            root,
            &["diff", "--numstat", "-z", "HEAD"],
            None,
            true,
        )
        .and_then(|bytes| numstat(&bytes))
        {
            Ok((a, d)) => (json!(a), json!(d)),
            Err(error) => {
                value["countsError"] = json!(format!("{error:#}"));
                (Value::Null, Value::Null)
            }
        }
    };
    value["added"] = a;
    value["deleted"] = d;
}
#[derive(Clone, Copy, PartialEq, Eq)]
enum Membership {
    Tracked,
    Untracked,
    Ignored,
    Unsupported,
}
struct Repo {
    program: Arc<GitProgram>,
    root: PathBuf,
    git_dir: String,
    // linked worktree 的公共 refs/packed-refs 不在独立 gitDir 中。
    common_dir: String,
    // 只缓存已跟踪路径；未跟踪/忽略状态随忽略规则变化，每次重新查询。
    index_stamp: Option<(SystemTime, u64)>,
    tracked: HashMap<String, Membership>,
    // 最近一次成功 status 前的指纹与结果，只供纯元数据回声复用。
    snapshot: Option<(Fingerprint, Value)>,
    status_epoch: u64,
    diff_cache: buffer_diff::Cache,
}
#[derive(PartialEq, Eq)]
struct Fingerprint {
    index: Option<(SystemTime, u64)>,
    head: Vec<u8>,
    branch_ref: Vec<u8>,
}
/// 未出生分支或已打包的松散 ref 可以不存在；其他读取错误仍报告给调用入口。
fn optional_contents(path: &Path) -> Result<Vec<u8>> {
    match std::fs::read(path) {
        Ok(bytes) => Ok(bytes),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(error) => Err(error.into()),
    }
}
impl Repo {
    fn fingerprint(&self) -> Result<Fingerprint> {
        let index = match std::fs::metadata(Path::new(&self.git_dir).join("index")) {
            Ok(meta) => Some((meta.modified()?, meta.len())),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
            Err(error) => return Err(error.into()),
        };
        let head = std::fs::read(Path::new(&self.git_dir).join("HEAD"))?;
        let branch_ref =
            if let Some(name) = std::str::from_utf8(&head)?.trim().strip_prefix("ref: ") {
                optional_contents(&Path::new(&self.common_dir).join(name))?
            } else {
                Vec::new()
            };
        Ok(Fingerprint {
            index,
            head,
            branch_ref,
        })
    }
    fn status(&mut self, echo_check: bool, preview: impl FnOnce(&Self, &Value)) -> Result<Value> {
        // 必须在 status 之前采样；期间发生的下一次改动不会被错误标为已读取。
        let fingerprint = self.fingerprint()?;
        if echo_check
            && let Some((previous, value)) = &self.snapshot
            && *previous == fingerprint
            && value.get("countsError").is_none()
        {
            return Ok(value.clone());
        }
        let mut value = status_files(&self.program, &self.root)?;
        status_counts(&self.program, &self.root, &mut value, |value| {
            preview(self, value)
        });
        self.status_epoch += 1;
        self.snapshot = Some((fingerprint, value.clone()));
        Ok(value)
    }
    fn membership(&mut self, path: &str, head_mode: &str) -> Result<Membership> {
        let stamp = match std::fs::metadata(Path::new(&self.git_dir).join("index")) {
            Ok(meta) => Some((meta.modified()?, meta.len())),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
            Err(error) => return Err(error.into()),
        };
        if stamp != self.index_stamp {
            self.tracked.clear();
            self.index_stamp = stamp;
        }
        // porcelain 已提供当前变更路径的资格和 index mode，无需再起 ls-files。
        if let Some(file) = self.snapshot.as_ref().and_then(|(_, state)| {
            state["files"]
                .as_array()
                .expect("状态文件列表")
                .iter()
                .find(|file| file["path"] == path)
        }) {
            if file["x"] == "?" {
                return self.untracked_kind(path);
            }
            if let Some(mode) = file["_mI"].as_str() {
                return Ok(
                    if mode == "120000"
                        || mode == "160000"
                        || file["_mW"] == "120000"
                        || file["_mW"] == "160000"
                    {
                        Membership::Unsupported
                    } else {
                        Membership::Tracked
                    },
                );
            }
        }
        if let Some(membership) = self.tracked.get(path) {
            return Ok(*membership);
        }
        // 干净文件的固定 HEAD 树已给出类型；无需再用 ls-files 查同一成员身份。
        if head_mode != "000000" {
            let membership = if matches!(head_mode, "100644" | "100755") {
                Membership::Tracked
            } else {
                Membership::Unsupported
            };
            self.tracked.insert(path.into(), membership);
            return Ok(membership);
        }
        // -t 分别标出 index 成员(H/S/...)和未跟踪(?)；被忽略路径不会出现在输出里。
        let files = git(
            &self.program,
            &self.root,
            &[
                "ls-files",
                "-z",
                "-t",
                "-s",
                "-c",
                "-o",
                "--exclude-standard",
                "--",
                path,
            ],
            None,
            true,
        )?;
        let membership = match files.first() {
            None => Membership::Ignored,
            Some(b'?') => self.untracked_kind(path)?,
            Some(_)
                if files
                    .get(2..8)
                    .is_some_and(|mode| mode == b"120000" || mode == b"160000") =>
            {
                Membership::Unsupported
            }
            Some(_) => Membership::Tracked,
        };
        if matches!(membership, Membership::Tracked | Membership::Unsupported) {
            self.tracked.insert(path.into(), membership);
        }
        Ok(membership)
    }
    /// 未跟踪链接没有 index mode，按真实对象类型跳过，不把链接指向的正文当作链接内容。
    fn untracked_kind(&self, path: &str) -> Result<Membership> {
        Ok(
            if std::fs::symlink_metadata(self.root.join(path))?
                .file_type()
                .is_symlink()
            {
                Membership::Unsupported
            } else {
                Membership::Untracked
            },
        )
    }
}
/// 借鉴 VS Code git/repository.ts 的 throttle：运行中的读取完成，待处理同类只留最新请求。
/// 写入、切仓和停止是顺序屏障，不等待防抖时间；不复制上游实现。
fn next_request(
    receiver: &mpsc::Receiver<Request>,
    pending: &mut VecDeque<Request>,
) -> Option<Request> {
    let is_read = |r: &Request| {
        matches!(
            r,
            Request::Refresh(..) | Request::Branches(..) | Request::BufferDiff(..)
        )
    };
    if pending.is_empty() {
        pending.push_back(receiver.recv().ok()?);
    }
    if pending.iter().all(is_read) {
        while let Ok(mut next) = receiver.try_recv() {
            let barrier = !is_read(&next);
            let same = |old: &Request| match (old, &next) {
                (Request::Refresh(a, _, _), Request::Refresh(b, _, _)) => a == b,
                (Request::Branches(a, _), Request::Branches(b, _)) => a == b,
                (Request::BufferDiff(a), Request::BufferDiff(b)) => {
                    a.repo == b.repo && a.doc == b.doc && a.path == b.path
                }
                _ => false,
            };
            if let Some(index) = pending.iter().position(same)
                && let (Some(Request::Refresh(_, _, old)), Request::Refresh(_, _, echo_check)) =
                    (pending.remove(index), &mut next)
            {
                // 强制读取优先；后到的回声不能覆盖尚未执行的工作区刷新。
                *echo_check &= old;
            }
            pending.push_back(next);
            if barrier {
                break;
            }
        }
    }
    pending.pop_front()
}
fn worker(
    receiver: mpsc::Receiver<Request>,
    hub: Arc<Hub<Event>>,
    active: Arc<Mutex<bool>>,
    mirror: mpsc::Sender<LspCommand>,
) {
    let program = GitProgram::resolve().map(Arc::new);
    let mut repos: HashMap<u64, Repo> = HashMap::new();
    let mut pending = VecDeque::new();
    while let Some(request) = next_request(&receiver, &mut pending) {
        match request {
            Request::Stop => break,
            Request::Open(repo, workspace) => {
                // 旧请求已按序执行完，不保留历史工作区状态。
                repos.clear();
                if workspace.as_os_str().is_empty() {
                    hub.push(Event::GitStatus(repo,json!({"repoGen":repo,"root":"","gitDir":"","state":"notRepository","message":""})));
                    // 空工作区与非仓库均在队列已排空后结束线程。
                }
                let opened = if workspace.as_os_str().is_empty() {
                    None
                } else {
                    Some((|| -> Result<Repo> {
                        let program = program.as_ref().map_err(|e| anyhow::anyhow!("{e:#}"))?;
                        let locations = text(git(
                            program,
                            &workspace,
                            &[
                                "rev-parse",
                                "--path-format=absolute",
                                "--show-toplevel",
                                "--git-dir",
                                "--git-common-dir",
                            ],
                            None,
                            true,
                        )?)?;
                        let mut locations = locations.lines();
                        let root = locations.next().context("缺少仓库根目录")?;
                        let git_dir = locations.next().context("缺少 Git 目录")?;
                        let common_dir = locations.next().context("缺少 Git 公共目录")?;
                        Ok(Repo {
                            program: program.clone(),
                            root: root.trim().into(),
                            git_dir: git_dir.trim().replace('\\', "/"),
                            common_dir: common_dir.trim().replace('\\', "/"),
                            index_stamp: None,
                            tracked: HashMap::new(),
                            snapshot: None,
                            status_epoch: 0,
                            diff_cache: buffer_diff::Cache::default(),
                        })
                    })())
                };
                match opened {
                    Some(Ok(info)) => {
                        repos.insert(repo, info);
                        emit_status(
                            repo,
                            repo,
                            repos.get_mut(&repo).expect("刚打开的仓库"),
                            false,
                            &hub,
                        );
                    }
                    Some(Err(e)) => {
                        let message = format!("{e:#}");
                        let state = if message.contains("not a git repository") {
                            "notRepository"
                        } else {
                            "error"
                        };
                        hub.push(Event::GitStatus(repo,json!({"repoGen":repo,"root":"","gitDir":"","state":state,"message":if state=="notRepository" {""}else{&message}})));
                    }
                    None => {}
                }
            }
            Request::Refresh(repo, generation, echo_check) => {
                if let Some(info) = repos.get_mut(&repo) {
                    emit_status(repo, generation, info, echo_check, &hub)
                }
            }
            Request::Branches(repo, generation) => {
                if let Some(info) = repos.get(&repo) {
                    hub.push(Event::GitBranches(generation, info.branches(repo)));
                }
            }
            Request::Fetch(repo, op) => {
                if let Some(info) = repos.get(&repo) {
                    emit_op(repo, op, info, "fetch", info.fetch_branches(), &hub);
                }
            }
            Request::Switch(repo, op, name, track) => {
                if let Some(info) = repos.get(&repo) {
                    emit_op(
                        repo,
                        op,
                        info,
                        "switch",
                        info.switch_branch(&name, track.as_deref()),
                        &hub,
                    );
                }
            }
            Request::BufferDiff(input) => {
                if let Some(info) = repos.get_mut(&input.repo) {
                    // 已过期的点时请求不复制或计算；不会以新正文冒充旧版本。
                    let (reply, snapshot) = mpsc::channel();
                    mirror
                        .send(LspCommand::TextSnapshot(input.doc, input.version, reply))
                        .expect("Git 先于正文线程关停");
                    if let Some(snapshot) = snapshot.recv().expect("正文线程应答快照") {
                        let mut value = buffer_diff::calculate(info, &input, &snapshot);
                        value["repoGen"] = json!(input.repo);
                        value["root"] = json!(info.root.to_string_lossy().replace('\\', "/"));
                        value["path"] = json!(input.path);
                        value["doc"] = json!(input.doc);
                        value["version"] = json!(input.version);
                        value["contextGen"] = json!(input.context);
                        hub.push(Event::GitDiff(input.generation, value));
                    }
                }
            }
            Request::Stage(repo, op, paths, stage) => {
                if let Some(info) = repos.get(&repo) {
                    let result = (|| -> Result<()> {
                        let mut paths: Vec<String> = serde_json::from_str(&paths)?;
                        anyhow::ensure!(!paths.is_empty(), "请选择文件");
                        // add 不依赖 HEAD 或重命名旧路径；仅取消暂存需要最新状态。
                        let mut args = if stage {
                            vec!["add", "--"]
                        } else {
                            let state = parse_status(&git(
                                &info.program,
                                &info.root,
                                &[
                                    "status",
                                    "--porcelain=v2",
                                    "-z",
                                    "--branch",
                                    "--untracked-files=all",
                                ],
                                None,
                                true,
                            )?)?;
                            // index 中的重命名取消暂存时必须包括旧路径。
                            for file in state["files"].as_array().expect("状态文件列表") {
                                if paths.iter().any(|p| file["path"] == *p)
                                    && let Some(old) =
                                        file["originalPath"].as_str().filter(|s| !s.is_empty())
                                    && !paths.iter().any(|p| p == old)
                                {
                                    paths.push(old.into());
                                }
                            }
                            if state["unborn"] == true {
                                vec!["rm", "--cached", "-f", "--"]
                            } else {
                                vec!["restore", "--staged", "--"]
                            }
                        };
                        args.extend(paths.iter().map(String::as_str));
                        git(&info.program, &info.root, &args, None, false)?;
                        Ok(())
                    })();
                    emit_op(
                        repo,
                        op,
                        info,
                        if stage { "stage" } else { "unstage" },
                        result,
                        &hub,
                    );
                }
            }
            Request::Commit(repo, op, message) => {
                if let Some(info) = repos.get(&repo) {
                    let result = git(
                        &info.program,
                        &info.root,
                        &["commit", "-F", "-"],
                        Some(&message),
                        false,
                    )
                    .map(|_| ());
                    emit_op(repo, op, info, "commit", result, &hub);
                }
            }
        }
        if repos.is_empty() && pending.is_empty() {
            // 与生产者共享该锁，保证检查空队列与停止接收之间不会丢新开仓请求。
            let mut running = active.lock().expect("Git 生命周期锁中毒");
            match receiver.try_recv() {
                Ok(next) => pending.push_back(next),
                Err(_) => {
                    *running = false;
                    break;
                }
            }
        }
    }
    *active.lock().expect("Git 生命周期锁中毒") = false;
}
fn emit_status(repo: u64, generation: u64, info: &mut Repo, echo_check: bool, hub: &Hub<Event>) {
    let value = match info.status(echo_check, |info, value| {
        publish_status(repo, generation, info, value.clone(), hub);
    }) {
        Ok(s) => s,
        Err(e) => {
            info.snapshot = None;
            json!({"state":"error","message":format!("{e:#}")})
        }
    };
    publish_status(repo, generation, info, value, hub);
}
fn publish_status(repo: u64, generation: u64, info: &Repo, mut value: Value, hub: &Hub<Event>) {
    if value["state"].is_null() {
        value["state"] = json!("ready");
        value["message"] = json!("");
    }
    // 对象模式仅供 worker 使用，不扩展 UI 状态字段。
    if let Some(files) = value["files"].as_array_mut() {
        for file in files {
            let file = file.as_object_mut().expect("状态记录对象");
            file.remove("_mH");
            file.remove("_mI");
            file.remove("_mW");
        }
    }
    value["repoGen"] = json!(repo);
    value["root"] = json!(info.root.to_string_lossy().replace('\\', "/"));
    value["gitDir"] = json!(info.git_dir);
    value["gitCommonDir"] = json!(info.common_dir);
    hub.push(Event::GitStatus(generation, value));
}
fn emit_op(repo: u64, op: u64, info: &Repo, kind: &str, result: Result<()>, hub: &Hub<Event>) {
    hub.push(Event::GitOpDone(op,json!({"repoGen":repo,"root":info.root.to_string_lossy().replace('\\',"/"),"op":kind,"ok":result.is_ok(),"message":result.err().map(|e|format!("{e:#}")).unwrap_or_default()})));
}
#[cfg(test)]
mod tests {
    use super::*;
    fn diff_request(generation: u64) -> Request {
        Request::BufferDiff(Input {
            repo: 1,
            generation,
            doc: 1,
            version: generation as i32,
            path: "a".into(),
            encoding: "UTF-8".into(),
            context: 1,
        })
    }
    #[test]
    fn read_merging_preserves_write_barriers() {
        for barrier in [
            Request::Fetch(1, 4),
            Request::Switch(1, 4, "dev".into(), None),
            Request::Stage(1, 4, "[]".into(), true),
            Request::Commit(1, 4, "提交".into()),
            Request::Open(4, PathBuf::new()),
            Request::Stop,
        ] {
            let kind = std::mem::discriminant(&barrier);
            let (sender, receiver) = mpsc::channel();
            sender.send(Request::Refresh(1, 2, false)).unwrap();
            sender.send(diff_request(2)).unwrap();
            sender.send(Request::Branches(1, 2)).unwrap();
            sender.send(Request::Refresh(1, 3, true)).unwrap();
            sender.send(diff_request(3)).unwrap();
            sender.send(Request::Branches(1, 3)).unwrap();
            sender.send(barrier).unwrap();
            sender.send(Request::Refresh(1, 5, true)).unwrap();
            let mut pending = VecDeque::new();
            assert!(matches!(
                next_request(&receiver, &mut pending),
                Some(Request::Refresh(1, 3, false))
            ));
            assert!(matches!(
                next_request(&receiver, &mut pending),
                Some(Request::BufferDiff(Input {
                    repo: 1,
                    generation: 3,
                    ..
                }))
            ));
            assert!(matches!(
                next_request(&receiver, &mut pending),
                Some(Request::Branches(1, 3))
            ));
            assert_eq!(
                std::mem::discriminant(&next_request(&receiver, &mut pending).unwrap()),
                kind
            );
            assert!(matches!(
                receiver.try_recv().unwrap(),
                Request::Refresh(1, 5, true)
            ));
        }
    }
    #[test]
    fn parses_status_and_numstat() {
        let cases = [
            (
                "# branch.oid abcdef012345\0# branch.head main\0# branch.ab +2 -1\x001 .M N... 100644 100644 100644 aaa bbb 文件 名.py\0",
                "main",
                "文件 名.py",
                false,
            ),
            (
                "# branch.oid (initial)\0# branch.head main\0? new.go\0",
                "main",
                "new.go",
                true,
            ),
            (
                "# branch.oid abcdef012345\0# branch.head (detached)\x002 R. N... 100644 100644 100644 aaa bbb R100 new name\0old name\0",
                "abcdef01",
                "new name",
                false,
            ),
        ];
        for (input, branch, path, unborn) in cases {
            let s = parse_status(input.as_bytes()).unwrap();
            assert_eq!(s["branch"], branch);
            assert_eq!(s["files"][0]["path"], path);
            assert_eq!(s["unborn"], unborn);
        }
        assert_eq!(
            numstat(b"3\t2\ta\0-\t-\tb\x002\t1\t\0old\0new\0").unwrap(),
            (5, 3)
        );
        assert_eq!(
            failure_message(b"", b"nothing to commit\n"),
            "nothing to commit"
        );
    }
}
