//! LSP、安装和任务共用 Windows Job；每次运行独占句柄，不按进程名结束其他实例。
use anyhow::{Context, Result};
use std::process::Child;

pub struct ProcessTree {
    #[cfg(windows)]
    job: std::os::windows::io::OwnedHandle,
}

impl ProcessTree {
    /// PTY 创建前分配 Job，供 PROC_THREAD_ATTRIBUTE_JOB_LIST 使用。
    pub fn new() -> Result<Self> {
        #[cfg(windows)]
        {
            use std::os::windows::io::{FromRawHandle, OwnedHandle};
            use windows_sys::Win32::System::JobObjects::*;
            // SAFETY: 句柄立即归 OwnedHandle 所有，配置体和长度与 Win32 绑定一致。
            unsafe {
                let raw = CreateJobObjectW(std::ptr::null(), std::ptr::null());
                anyhow::ensure!(
                    !raw.is_null(),
                    "创建进程树：{}",
                    std::io::Error::last_os_error()
                );
                let job = OwnedHandle::from_raw_handle(raw);
                let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
                info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                anyhow::ensure!(
                    SetInformationJobObject(
                        raw,
                        JobObjectExtendedLimitInformation,
                        (&info as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
                        std::mem::size_of_val(&info) as u32
                    ) != 0,
                    "配置进程树：{}",
                    std::io::Error::last_os_error()
                );
                Ok(Self { job })
            }
        }
        #[cfg(not(windows))]
        {
            Ok(Self {})
        }
    }

    #[cfg(windows)]
    pub fn raw_handle(&self) -> isize {
        use std::os::windows::io::AsRawHandle;
        self.job.as_raw_handle() as isize
    }

    pub fn attach(child: &mut Child) -> Result<Self> {
        #[cfg(windows)]
        {
            use std::os::windows::io::AsRawHandle;
            use windows_sys::Win32::System::JobObjects::*;
            // SAFETY: 独占句柄立即转为OwnedHandle；配置体长度与Windows绑定一致。
            let result = Self::new().and_then(|tree| {
                // SAFETY: 两个句柄在调用期间保持存活。
                if unsafe {
                    AssignProcessToJobObject(tree.job.as_raw_handle(), child.as_raw_handle())
                } == 0
                {
                    Err(std::io::Error::last_os_error().into())
                } else {
                    Ok(tree)
                }
            });
            if result.is_err() {
                let _ = child.kill();
                let _ = child.wait();
            }
            result.context("绑定语言服务进程树")
        }
        #[cfg(not(windows))]
        {
            let _ = child;
            Ok(Self {})
        }
    }

    pub fn terminate(&self) {
        #[cfg(windows)]
        {
            use std::os::windows::io::AsRawHandle;
            // SAFETY: job为当前对象拥有的活动句柄，仅终止本服务及其后代。
            if unsafe {
                windows_sys::Win32::System::JobObjects::TerminateJobObject(
                    self.job.as_raw_handle(),
                    1,
                )
            } == 0
            {
                log::warn!("结束进程树：{}", std::io::Error::last_os_error());
            }
        }
    }

    /// 重跑必须等旧树归零，不能仅等根进程退出后立即启动第二份。
    pub fn terminate_and_wait(&self) -> Result<()> {
        self.terminate();
        #[cfg(windows)]
        {
            use std::os::windows::io::AsRawHandle;
            use windows_sys::Win32::System::JobObjects::*;
            let until = std::time::Instant::now() + std::time::Duration::from_secs(2);
            loop {
                // SAFETY: info 是有效的 Win32 输出结构，Job 由当前对象持有。
                let mut info: JOBOBJECT_BASIC_ACCOUNTING_INFORMATION =
                    unsafe { std::mem::zeroed() };
                let ok = unsafe {
                    QueryInformationJobObject(
                        self.job.as_raw_handle(),
                        JobObjectBasicAccountingInformation,
                        (&mut info as *mut JOBOBJECT_BASIC_ACCOUNTING_INFORMATION).cast(),
                        std::mem::size_of_val(&info) as u32,
                        std::ptr::null_mut(),
                    )
                };
                anyhow::ensure!(ok != 0, "查询进程树：{}", std::io::Error::last_os_error());
                if info.ActiveProcesses == 0 {
                    break;
                }
                anyhow::ensure!(std::time::Instant::now() < until, "等待进程树结束超时");
                std::thread::sleep(std::time::Duration::from_millis(5));
            }
        }
        Ok(())
    }
}
