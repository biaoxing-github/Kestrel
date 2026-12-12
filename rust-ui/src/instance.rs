//! 项目独占、外部打开和并行窗口的状态写入。窗口消息只确认入队，工作台自行消费。
use crate::document::{path_text, real_path};
use anyhow::{Context, Result, bail, ensure};
use kestrel_core::tasks::config::within;
use serde::{Deserialize, Serialize};
use std::{
    cell::{Cell, RefCell},
    collections::VecDeque,
    fs::{self, File, OpenOptions, TryLockError},
    io::ErrorKind,
    path::{Path, PathBuf},
    ptr::null_mut,
    rc::Rc,
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};
use windows_sys::Win32::{
    Foundation::{HWND, LPARAM, LRESULT, WPARAM},
    System::DataExchange::COPYDATASTRUCT,
    UI::{
        Shell::{DefSubclassProc, RemoveWindowSubclass, SetWindowSubclass},
        WindowsAndMessaging::{
            AllowSetForegroundWindow, GetWindowThreadProcessId, IsIconic, SMTO_ABORTIFHUNG,
            SMTO_ERRORONEXIT, SW_HIDE, SW_RESTORE, SendMessageTimeoutW, SetForegroundWindow,
            ShowWindow, WM_ACTIVATE, WM_COPYDATA, WM_NCDESTROY,
        },
    },
};

const TIMEOUT: Duration = Duration::from_secs(3);
const RETRY: Duration = Duration::from_millis(25);
const COPY_ID: usize = 0x4b45_5354;
// 最长 Windows 命令行经 JSON 转义后也能完整传递。
const MAX_REQUEST: usize = 256 * 1024;

/// 跟随文件句柄释放，进程崩溃不会遗留一个仍持锁的项目。
fn try_lock(path: &Path) -> Result<Option<File>> {
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(path)
        .with_context(|| format!("无法打开锁文件 {}", path.display()))?;
    match file.try_lock() {
        Ok(()) => Ok(Some(file)),
        Err(TryLockError::WouldBlock) => Ok(None),
        Err(TryLockError::Error(error)) => {
            Err(error).with_context(|| format!("无法锁定 {}", path.display()))
        }
    }
}

/// 工作区不同的窗口可以同开，但共享状态的读、改、写须整体串行。
pub(crate) fn lock_profile(profile: &Path) -> Result<File> {
    let path = profile.join("state.lock");
    let deadline = Instant::now() + TIMEOUT;
    loop {
        if let Some(file) = try_lock(&path)? {
            return Ok(file);
        }
        ensure!(Instant::now() < deadline, "共享状态正在写入，请稍后重试");
        thread::sleep(RETRY);
    }
}

#[derive(Deserialize, Serialize)]
struct Registration {
    key: String,
    root: Option<PathBuf>,
    pid: u32,
    window: usize,
    last_active: u64,
}

#[derive(Deserialize, Serialize)]
struct Request {
    key: String,
    file: Option<PathBuf>,
}

/// 保留目标项目的占用，直到切换成功或用户取消。
pub(crate) struct Lease {
    root: Option<PathBuf>,
    key: String,
    registration: PathBuf,
    _lock: File,
}

impl Drop for Lease {
    fn drop(&mut self) {
        // 仍持有项目锁，继任者还不能发布自己的登记。
        let _ = fs::remove_file(&self.registration);
    }
}

impl Lease {
    pub(crate) fn root(&self) -> Option<&Path> {
        self.root.as_deref()
    }

    fn try_claim(directory: &Path, root: Option<PathBuf>, key: String) -> Result<Option<Self>> {
        let Some(lock) = try_lock(&directory.join(format!("{key}.lock")))? else {
            return Ok(None);
        };
        let registration = directory.join(format!("{key}.json"));
        if let Err(error) = fs::remove_file(&registration)
            && error.kind() != ErrorKind::NotFound
        {
            return Err(error).context("不能清理已退出窗口的登记");
        }
        Ok(Some(Self {
            root,
            key,
            registration,
            _lock: lock,
        }))
    }

    fn publish(&self, window: HWND) -> Result<()> {
        let data = Registration {
            key: self.key.clone(),
            root: self.root.clone(),
            pid: std::process::id(),
            window: window as usize,
            last_active: SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis() as u64,
        };
        // 首次登记也只暴露完整 JSON；占有该项目锁的窗口独占临时路径。
        let temp = self.registration.with_extension("tmp");
        fs::write(&temp, serde_json::to_vec(&data)?)?;
        fs::rename(temp, &self.registration).context("无法发布项目窗口登记")
    }
}

#[derive(Default)]
struct Inbox {
    window: Cell<HWND>,
    key: RefCell<String>,
    queue: RefCell<VecDeque<Option<PathBuf>>>,
    activate: Cell<bool>,
    activated: Cell<bool>,
    accepting: Cell<bool>,
    waker: RefCell<Option<cpui::Waker>>,
}

/// 返回主实例和本次启动应打开的文件；转发成功后次进程直接退出。
pub(crate) enum Launch {
    Primary(Instance, Option<PathBuf>),
    Forwarded,
}

pub(crate) struct Instance {
    directory: PathBuf,
    lease: Lease,
    inbox: Rc<Inbox>,
}

impl Instance {
    /// 文件优先发给最深的包含项目；无匹配时发给最近活动窗口，与 Qt 的路由一致。
    pub(crate) fn start(
        profile: &Path,
        workspace: Option<PathBuf>,
        target: Option<PathBuf>,
        new_window: bool,
        recent: Option<&Path>,
    ) -> Result<Launch> {
        let directory = profile.join("instances");
        fs::create_dir_all(&directory)?;
        let (root, file, route) = match (workspace, target) {
            (Some(root), file) => (Some(project(&root)?), file, false),
            (None, Some(root)) if root.is_dir() => (Some(project(&root)?), None, false),
            (None, file) => (None, file, !new_window),
        };
        let deadline = Instant::now() + TIMEOUT;
        // 转发路径用调用方 cwd 解析；匹配根时还需处理目录别名。
        let file = file.map(std::path::absolute).transpose()?;
        let routed_file = file
            .as_deref()
            .map(|file| real_path(file).unwrap_or_else(|_| file.to_owned()));
        loop {
            if route && let Some(target) = route_to(&directory, routed_file.as_deref())? {
                if let Some(lease) =
                    Lease::try_claim(&directory, target.root.clone(), target.key.clone())?
                {
                    // 所选窗口已退出；重新选择，不能意外复活已经关闭的项目。
                    drop(lease);
                    ensure!(Instant::now() < deadline, "窗口已退出，未交付打开请求");
                    continue;
                }
                forward(&target, file.clone(), deadline)?;
                return Ok(Launch::Forwarded);
            }
            let root = if route && file.is_none() {
                recent
                    .filter(|path| path.is_dir())
                    .map(project)
                    .transpose()?
            } else {
                root.clone()
            };
            if let Some(lease) = claim_or_forward(&directory, root, file.clone(), deadline, true)? {
                let inbox = Rc::new(Inbox::default());
                inbox.key.replace(lease.key.clone());
                inbox.accepting.set(true);
                return Ok(Launch::Primary(
                    Self {
                        directory,
                        lease,
                        inbox,
                    },
                    file,
                ));
            }
            return Ok(Launch::Forwarded);
        }
    }

    pub(crate) fn root(&self) -> Option<&Path> {
        self.lease.root()
    }

    /// 与窗口的排他租约使用相同的配置目录和工作区身份，重启后可复用 Java 索引。
    pub(crate) fn lsp_keys(&self) -> (String, &str) {
        (key(&self.directory, None), &self.lease.key)
    }

    /// 直接使用已创建的 CPUI 顶层窗口，不另建窗口或常驻轮询线程。
    pub(crate) fn attach(&self, window: HWND, waker: cpui::Waker) -> Result<()> {
        if !self.inbox.window.get().is_null() {
            return Ok(());
        }
        let data = Rc::as_ptr(&self.inbox) as usize;
        ensure!(
            unsafe { SetWindowSubclass(window, Some(window_message), COPY_ID, data) } != 0,
            "无法连接外部打开入口"
        );
        self.inbox.window.set(window);
        self.inbox.waker.replace(Some(waker));
        self.lease.publish(window)
    }

    pub(crate) fn reserve(&self, root: PathBuf) -> Result<Option<Lease>> {
        claim_or_forward(
            &self.directory,
            Some(root),
            None,
            Instant::now() + TIMEOUT,
            false,
        )
    }

    /// 先准备好新路由再释放旧锁；失败仍保留旧工作区的窗口和队列。
    pub(crate) fn commit(&mut self, lease: Lease) -> Result<()> {
        lease.publish(self.inbox.window.get())?;
        self.inbox.key.replace(lease.key.clone());
        self.lease = lease;
        Ok(())
    }

    pub(crate) fn take_activation(&self) -> (bool, Result<()>) {
        let requested = self.inbox.activate.replace(false);
        let activated = self.inbox.activated.replace(false);
        let result = if requested || activated {
            self.lease.publish(self.inbox.window.get())
        } else {
            Ok(())
        };
        (requested, result)
    }

    /// 只在最小化时恢复窗口；前置由系统决定，不通过模拟 Alt 抢焦点。
    pub(crate) fn raise(&self) {
        let window = self.inbox.window.get();
        // 只有注册窗口收到过的外部请求才进入这里，句柄属于当前 UI 线程。
        unsafe {
            if IsIconic(window) != 0 {
                ShowWindow(window, SW_RESTORE);
            }
            SetForegroundWindow(window);
        }
    }

    /// winit 只投递销毁消息，退出事件循环后不一定再派发。先在 UI 线程撤下已确认关闭的窗口。
    pub(crate) fn hide_for_exit(&self) {
        unsafe { ShowWindow(self.inbox.window.get(), SW_HIDE) };
    }

    pub(crate) fn pop(&self) -> Option<Option<PathBuf>> {
        self.inbox.queue.borrow_mut().pop_front()
    }

    pub(crate) fn pending_paths(&self) -> Vec<Option<PathBuf>> {
        self.inbox.queue.borrow().iter().cloned().collect()
    }

    pub(crate) fn has_pending(&self) -> bool {
        !self.inbox.queue.borrow().is_empty()
    }

    pub(crate) fn set_accepting(&self, accepting: bool) {
        self.inbox.accepting.set(accepting);
    }

    pub(crate) fn discard_pending(&self) {
        self.inbox.queue.borrow_mut().clear();
    }
}

impl Drop for Instance {
    fn drop(&mut self) {
        let window = self.inbox.window.get();
        if !window.is_null() {
            unsafe { RemoveWindowSubclass(window, Some(window_message), COPY_ID) };
        }
    }
}

pub(crate) fn project(path: &Path) -> Result<PathBuf> {
    let root = real_path(path).with_context(|| format!("无法打开工作区 {}", path.display()))?;
    ensure!(root.is_dir(), "不是工作区目录：{}", root.display());
    Ok(root)
}

fn key(directory: &Path, root: Option<&Path>) -> String {
    // 固定算法只用来缩短文件名，不依赖 Rust 标准库哈希实现的版本。
    let identity = format!(
        "{}\n{}",
        path_text(directory).to_lowercase(),
        root.map(path_text).unwrap_or_default().to_lowercase()
    );
    format!("{:032x}", xxhash_rust::xxh3::xxh3_128(identity.as_bytes()))
}

fn read_registration(path: &Path) -> Result<Option<Registration>> {
    match fs::read(path) {
        Ok(data) => Ok(Some(
            serde_json::from_slice(&data).context("窗口登记格式无效")?,
        )),
        Err(error) if error.kind() == ErrorKind::NotFound => Ok(None),
        Err(error) => Err(error).with_context(|| format!("无法读取 {}", path.display())),
    }
}

fn route_to(directory: &Path, file: Option<&Path>) -> Result<Option<Registration>> {
    let mut best = None;
    for entry in fs::read_dir(directory)? {
        let path = entry?.path();
        if path.extension().is_none_or(|ext| ext != "json") {
            continue;
        }
        let Some(other) = read_registration(&path)? else {
            continue;
        };
        if other.key != key(directory, other.root.as_deref()) || !live(&other) {
            continue;
        }
        let matching = file
            .zip(other.root.as_deref())
            .filter(|(file, root)| within(file, root))
            .map_or(0, |(_, root)| root.as_os_str().len());
        let score = (matching, other.last_active, other.key.clone());
        if best.as_ref().is_none_or(|(rank, _)| score > *rank) {
            best = Some((score, other));
        }
    }
    Ok(best.map(|(_, other)| other))
}

fn live(other: &Registration) -> bool {
    let mut pid = 0;
    let thread = unsafe { GetWindowThreadProcessId(other.window as HWND, &mut pid) };
    thread != 0 && pid == other.pid
}

fn claim_or_forward(
    directory: &Path,
    root: Option<PathBuf>,
    file: Option<PathBuf>,
    deadline: Instant,
    wait_for_registration: bool,
) -> Result<Option<Lease>> {
    let key = key(directory, root.as_deref());
    let registry = directory.join(format!("{key}.json"));
    loop {
        if let Some(lease) = Lease::try_claim(directory, root.clone(), key.clone())? {
            return Ok(Some(lease));
        }
        if let Some(target) = read_registration(&registry)?
            && target.key == key
            && live(&target)
        {
            forward(&target, file, deadline)?;
            return Ok(None);
        }
        ensure!(wait_for_registration, "项目正在切换，暂不能打开");
        ensure!(Instant::now() < deadline, "未找到已占用项目的窗口");
        thread::sleep(RETRY);
    }
}

fn forward(target: &Registration, file: Option<PathBuf>, deadline: Instant) -> Result<()> {
    let bytes = serde_json::to_vec(&Request {
        key: target.key.clone(),
        file,
    })?;
    ensure!(bytes.len() <= MAX_REQUEST, "外部打开请求太长");
    let packet = COPYDATASTRUCT {
        dwData: COPY_ID,
        cbData: bytes.len() as u32,
        lpData: bytes.as_ptr().cast_mut().cast(),
    };
    let mut ack = 0;
    let timeout = deadline
        .saturating_duration_since(Instant::now())
        .as_millis()
        .max(1) as u32;
    let delivered = unsafe {
        // Windows 可拒绝前置授权；是否接受打开请求由 ACK 单独决定。
        AllowSetForegroundWindow(target.pid);
        SendMessageTimeoutW(
            target.window as HWND,
            WM_COPYDATA,
            0,
            (&raw const packet) as LPARAM,
            SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
            timeout,
            &mut ack,
        )
    };
    if delivered == 0 {
        bail!("未确认已有窗口收到打开请求");
    }
    ensure!(ack == 1, "目标窗口正在切换或关闭，请稍后重新打开");
    Ok(())
}

unsafe extern "system" fn window_message(
    window: HWND,
    msg: u32,
    w: WPARAM,
    l: LPARAM,
    _: usize,
    data: usize,
) -> LRESULT {
    // 主窗口与注册/移除回调在同一个线程；Instance 持有 Inbox，直到移除窗口回调。
    let inbox = unsafe { &*(data as *const Inbox) };
    match msg {
        WM_COPYDATA if l != 0 => {
            let packet = unsafe { &*(l as *const COPYDATASTRUCT) };
            if packet.dwData == COPY_ID {
                let n = packet.cbData as usize;
                if !inbox.accepting.get() || n == 0 || n > MAX_REQUEST || packet.lpData.is_null() {
                    return 0;
                }
                // Win32 只保证消息返回前有效；解码后入队的是自有数据。
                let bytes = unsafe { std::slice::from_raw_parts(packet.lpData.cast::<u8>(), n) };
                if let Ok(request) = serde_json::from_slice::<Request>(bytes)
                    && request.key == *inbox.key.borrow()
                    && request.file.as_deref().is_none_or(Path::is_absolute)
                {
                    inbox.queue.borrow_mut().push_back(request.file);
                    inbox.activate.set(true);
                    inbox.waker.borrow().as_ref().expect("窗口已登记").wake();
                    return 1;
                }
                return 0;
            }
        }
        WM_ACTIVATE if w & 0xffff != 0 => {
            inbox.activated.set(true);
            if let Some(waker) = inbox.waker.borrow().as_ref() {
                waker.wake();
            }
        }
        WM_NCDESTROY => {
            inbox.window.set(null_mut());
            unsafe { RemoveWindowSubclass(window, Some(window_message), COPY_ID) };
        }
        _ => {}
    }
    unsafe { DefSubclassProc(window, msg, w, l) }
}
