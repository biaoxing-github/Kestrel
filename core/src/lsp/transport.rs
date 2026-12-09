//! stdio 传输：一条串行写队列，stdout 分帧，stderr 只写核心日志。
//! 参考 Helix transport / Lapce 子进程结构；不复制其实现或异步运行时。
use anyhow::{Context, Result, ensure};
use serde_json::Value;
use std::io::{BufRead, BufReader, BufWriter, Write};
use std::process::{Child, Stdio};
use std::sync::{Arc, mpsc};
use std::thread::{self, JoinHandle};

pub enum Incoming {
    Message(Value),
    Closed(Option<String>),
}
pub struct Transport {
    child: Child,
    tree: crate::process_tree::ProcessTree,
    writer: Option<mpsc::Sender<Value>>,
    threads: Vec<JoinHandle<()>>,
}

/// Content-Length 是 UTF-8 字节长度，read_exact 自然覆盖半帧和多帧粘包。
pub fn read_frame(reader: &mut impl BufRead) -> Result<Option<Vec<u8>>> {
    let mut length = None;
    let mut saw_header = false;
    let mut header = String::new();
    loop {
        header.clear();
        if reader.read_line(&mut header)? == 0 {
            ensure!(!saw_header, "LSP 帧头被截断");
            return Ok(None);
        }
        saw_header = true;
        if header == "\r\n" {
            break;
        }
        let (name, value) = header
            .trim_end_matches(['\r', '\n'])
            .split_once(':')
            .context("无效 LSP 帧头")?;
        if name.eq_ignore_ascii_case("Content-Length") {
            ensure!(length.is_none(), "重复 Content-Length");
            let bytes = value.trim().parse::<usize>()?;
            ensure!(bytes <= 64 * 1024 * 1024, "LSP Content-Length 超过64 MiB");
            length = Some(bytes);
        }
    }
    let mut body = vec![0; length.context("缺少 Content-Length")?];
    reader.read_exact(&mut body)?;
    Ok(Some(body))
}

impl Transport {
    pub fn spawn(
        command: &[String],
        root: &str,
        language: &str,
        receive: impl Fn(Incoming) + Send + Sync + 'static,
    ) -> Result<Self> {
        let mut child = crate::proc::command(&command[0])
            .args(&command[1..])
            .current_dir(root)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .with_context(|| format!("启动 {}", command[0]))?;
        let tree = crate::process_tree::ProcessTree::attach(&mut child)?;
        let stdin = child.stdin.take().expect("已请求stdin管道");
        let stdout = child.stdout.take().expect("已请求stdout管道");
        let stderr = child.stderr.take().expect("已请求stderr管道");
        let receive = Arc::new(receive);
        let mut threads = Vec::new();
        let (writer, queue) = mpsc::channel::<Value>();
        let sink = receive.clone();
        threads.push(
            thread::Builder::new()
                .name(format!("lsp-{language}-write"))
                .spawn(move || {
                    let mut stream = BufWriter::new(stdin);
                    let run = || -> Result<()> {
                        for value in queue {
                            let bytes = serde_json::to_vec(&value)?;
                            write!(stream, "Content-Length: {}\r\n\r\n", bytes.len())?;
                            stream.write_all(&bytes)?;
                            stream.flush()?;
                        }
                        Ok(())
                    };
                    if let Err(error) = run() {
                        sink(Incoming::Closed(Some(format!("LSP stdin：{error:#}"))));
                    }
                })?,
        );
        threads.push(
            thread::Builder::new()
                .name(format!("lsp-{language}-read"))
                .spawn(move || {
                    let mut reader = BufReader::new(stdout);
                    loop {
                        match read_frame(&mut reader) {
                            Ok(Some(body)) => match serde_json::from_slice(&body) {
                                Ok(value) => receive(Incoming::Message(value)),
                                Err(error) => log::warn!("LSP 消息JSON无效：{error}"),
                            },
                            Ok(None) => {
                                receive(Incoming::Closed(None));
                                break;
                            }
                            Err(error) => {
                                receive(Incoming::Closed(Some(format!("LSP stdout：{error:#}"))));
                                break;
                            }
                        }
                    }
                })?,
        );
        let name = language.to_owned();
        threads.push(
            thread::Builder::new()
                .name(format!("lsp-{language}-stderr"))
                .spawn(move || {
                    let mut reader = BufReader::new(stderr);
                    let mut line = Vec::new();
                    loop {
                        line.clear();
                        match reader.read_until(b'\n', &mut line) {
                            Ok(0) => break,
                            Ok(_) => log::info!(
                                "LSP {name} stderr: {}",
                                String::from_utf8_lossy(&line).trim_end()
                            ),
                            Err(error) => {
                                log::warn!("LSP {name} stderr: {error}");
                                break;
                            }
                        }
                    }
                })?,
        );
        Ok(Self {
            child,
            tree,
            writer: Some(writer),
            threads,
        })
    }
    pub fn send(&self, value: Value) -> Result<()> {
        self.writer
            .as_ref()
            .expect("活动写队列")
            .send(value)
            .context("LSP 写队列已关闭")
    }
    pub fn exited(&mut self) -> Result<Option<std::process::ExitStatus>> {
        Ok(self.child.try_wait()?)
    }
}
impl Drop for Transport {
    fn drop(&mut self) {
        self.tree.terminate();
        // 正常路径先等shutdown/exit；异常或2秒超时只终止本对象拥有的服务。
        if !matches!(self.child.try_wait(), Ok(Some(_))) {
            let _ = self.child.kill();
        }
        let _ = self.child.wait();
        self.writer.take();
        for thread in self.threads.drain(..) {
            let _ = thread.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Cursor, Read};
    #[test]
    fn frames_split_combined_and_multibyte() {
        struct Chunks {
            bytes: Cursor<Vec<u8>>,
            chunk: usize,
        }
        impl Read for Chunks {
            fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
                let n = buf.len().min(self.chunk);
                self.bytes.read(&mut buf[..n])
            }
        }
        for (texts, chunk) in [
            (vec!["半帧"], 1),
            (vec!["one", "two"], 4096),
            (vec!["中文😀", "next"], 3),
        ] {
            let mut bytes = Vec::new();
            for text in &texts {
                let value = serde_json::to_vec(&serde_json::json!({"text":text})).unwrap();
                bytes.extend(format!("Content-Length: {}\r\n\r\n", value.len()).as_bytes());
                bytes.extend(value);
            }
            let mut input = BufReader::new(Chunks {
                bytes: Cursor::new(bytes),
                chunk,
            });
            for text in texts {
                let value: Value =
                    serde_json::from_slice(&read_frame(&mut input).unwrap().unwrap()).unwrap();
                assert_eq!(value["text"], text);
            }
            assert!(read_frame(&mut input).unwrap().is_none());
        }
        assert!(read_frame(&mut Cursor::new(b"Content-Length: 20\r\n\r\n{}")).is_err());
        let mut oversize = Cursor::new(b"Content-Length: 67108865\r\n\r\n");
        assert!(
            read_frame(&mut oversize)
                .unwrap_err()
                .to_string()
                .contains("64 MiB")
        );
        // 坏JSON的正文完整读出后，下一帧仍可独立解析。
        let mut input = Cursor::new(b"Content-Length: 1\r\n\r\n!Content-Length: 2\r\n\r\n{}");
        assert!(
            serde_json::from_slice::<Value>(&read_frame(&mut input).unwrap().unwrap()).is_err()
        );
        assert_eq!(read_frame(&mut input).unwrap().unwrap(), b"{}");
    }
}
