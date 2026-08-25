use std::io::{BufReader, Read};
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use portable_pty::{CommandBuilder, PtySize, native_pty_system};

#[cfg(unix)]
use std::os::unix::process::CommandExt as UnixCommandExt;
#[cfg(windows)]
use std::os::windows::process::CommandExt as WindowsCommandExt;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum RunResult {
    Success,
    Failed,
    Cancelled,
}

pub fn prepare_cancellable_command(cmd: &mut Command) {
    #[cfg(unix)]
    {
        cmd.process_group(0);
    }
    #[cfg(windows)]
    {
        const CREATE_NEW_PROCESS_GROUP: u32 = 0x0000_0200;
        cmd.creation_flags(CREATE_NEW_PROCESS_GROUP);
    }
}

pub fn terminate_child_tree(child: &mut Child) {
    let pid = child.id();

    #[cfg(windows)]
    {
        let _ = Command::new("taskkill")
            .args(["/PID", &pid.to_string(), "/T", "/F"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }

    #[cfg(unix)]
    {
        let _ = Command::new("kill")
            .args(["-TERM", &format!("-{pid}")])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }

    let deadline = Instant::now() + Duration::from_secs(2);
    loop {
        match child.try_wait() {
            Ok(Some(_)) => return,
            Ok(None) => {
                if Instant::now() >= deadline {
                    break;
                }
                std::thread::sleep(Duration::from_millis(50));
            }
            Err(_) => break,
        }
    }

    let _ = child.kill();
}

fn decode_command_output(bytes: &[u8]) -> String {
    if let Ok(text) = std::str::from_utf8(bytes) {
        return text.to_string();
    }

    #[cfg(windows)]
    {
        // MSVC writes diagnostics in the Windows ANSI code page. Chinese
        // Windows installations normally use GBK rather than UTF-8.
        return encoding_rs::GBK.decode(bytes).0.into_owned();
    }

    #[cfg(not(windows))]
    {
        String::from_utf8_lossy(bytes).into_owned()
    }
}

fn read_stream_lines<R: std::io::Read>(reader: R, on_line: Arc<dyn Fn(String) + Send + Sync>) {
    let mut reader = BufReader::new(reader);
    let mut bytes = [0; 4096];
    let mut line = Vec::new();
    let mut skip_line_feed = false;
    loop {
        match reader.read(&mut bytes) {
            Ok(0) => break,
            Ok(size) => {
                for &byte in &bytes[..size] {
                    match byte {
                        b'\r' => {
                            on_line(decode_command_output(&line));
                            line.clear();
                            skip_line_feed = true;
                        }
                        b'\n' if skip_line_feed => skip_line_feed = false,
                        b'\n' => {
                            on_line(decode_command_output(&line));
                            line.clear();
                        }
                        _ => {
                            skip_line_feed = false;
                            line.push(byte);
                        }
                    }
                }
            }
            Err(_) => break,
        }
    }
    if !line.is_empty() {
        on_line(decode_command_output(&line));
    }
}

pub fn run_command_with_cancel(
    mut cmd: Command,
    stop: Arc<AtomicBool>,
    on_line: Arc<dyn Fn(String) + Send + Sync>,
) -> std::io::Result<RunResult> {
    prepare_cancellable_command(&mut cmd);
    cmd.stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .stdin(Stdio::null());

    let mut child = cmd.spawn()?;

    let mut readers = Vec::new();
    if let Some(stdout) = child.stdout.take() {
        let on_line = Arc::clone(&on_line);
        readers.push(std::thread::spawn(move || {
            read_stream_lines(stdout, on_line)
        }));
    }
    if let Some(stderr) = child.stderr.take() {
        let on_line = Arc::clone(&on_line);
        readers.push(std::thread::spawn(move || {
            read_stream_lines(stderr, on_line)
        }));
    }

    let mut cancelled = false;
    let status = loop {
        if stop.load(Ordering::SeqCst) {
            cancelled = true;
            terminate_child_tree(&mut child);
            break child.wait();
        }
        match child.try_wait() {
            Ok(Some(status)) => break Ok(status),
            Ok(None) => std::thread::sleep(Duration::from_millis(50)),
            Err(e) => break Err(e),
        }
    };

    for reader in readers {
        let _ = reader.join();
    }

    if cancelled {
        Ok(RunResult::Cancelled)
    } else if status.map(|s| s.success()).unwrap_or(false) {
        Ok(RunResult::Success)
    } else {
        Ok(RunResult::Failed)
    }
}

#[cfg(windows)]
pub fn is_windows_gui_program(path: &Path) -> bool {
    let Ok(bytes) = std::fs::read(path) else {
        return false;
    };
    if bytes.get(0..2) != Some(b"MZ") {
        return false;
    }
    let Some(pe_offset) = bytes
        .get(0x3c..0x40)
        .and_then(|offset| offset.try_into().ok())
        .map(u32::from_le_bytes)
        .map(|offset| offset as usize)
    else {
        return false;
    };
    if bytes.get(pe_offset..pe_offset + 4) != Some(b"PE\0\0") {
        return false;
    }
    let optional_header = pe_offset + 24;
    let Some(magic) = bytes
        .get(optional_header..optional_header + 2)
        .and_then(|value| value.try_into().ok())
        .map(u16::from_le_bytes)
    else {
        return false;
    };
    let subsystem_offset = match magic {
        0x10b => optional_header + 68,
        0x20b => optional_header + 68,
        _ => return false,
    };
    bytes
        .get(subsystem_offset..subsystem_offset + 2)
        .and_then(|value| value.try_into().ok())
        .map(u16::from_le_bytes)
        == Some(2)
}

#[cfg(not(windows))]
pub fn is_windows_gui_program(_path: &Path) -> bool {
    false
}

fn pty_error(error: impl std::fmt::Display) -> std::io::Error {
    std::io::Error::other(error.to_string())
}

fn terminate_pty_child(child: &mut dyn portable_pty::Child) {
    #[cfg(windows)]
    if let Some(pid) = child.process_id() {
        let _ = Command::new("taskkill")
            .args(["/PID", &pid.to_string(), "/T", "/F"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }

    #[cfg(unix)]
    if let Some(pid) = child.process_id() {
        let _ = Command::new("kill")
            .args(["-TERM", &format!("-{pid}")])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }

    let _ = child.kill();
}

enum TerminalControl {
    Text,
    Escape,
    Csi,
    Osc,
    OscEscape,
}

fn strip_terminal_controls(input: &[u8], state: &mut TerminalControl, output: &mut Vec<u8>) {
    for &byte in input {
        match state {
            TerminalControl::Text => match byte {
                0x1b => *state = TerminalControl::Escape,
                b'\r' => {}
                _ => output.push(byte),
            },
            TerminalControl::Escape => match byte {
                b'[' => *state = TerminalControl::Csi,
                b']' => *state = TerminalControl::Osc,
                0x1b => {}
                _ => *state = TerminalControl::Text,
            },
            TerminalControl::Csi => {
                // CSI commands end with a byte in the 0x40..=0x7e range.
                if (0x40..=0x7e).contains(&byte) {
                    *state = TerminalControl::Text;
                }
            }
            TerminalControl::Osc => match byte {
                0x07 => *state = TerminalControl::Text,
                0x1b => *state = TerminalControl::OscEscape,
                _ => {}
            },
            TerminalControl::OscEscape => {
                *state = if byte == b'\\' {
                    TerminalControl::Text
                } else if byte == 0x1b {
                    TerminalControl::OscEscape
                } else {
                    TerminalControl::Osc
                };
            }
        }
    }
}

pub fn run_pty_command_with_cancel(
    program: &Path,
    cwd: &Path,
    stop: Arc<AtomicBool>,
    on_output: Arc<dyn Fn(String) + Send + Sync>,
) -> std::io::Result<RunResult> {
    let pty_system = native_pty_system();
    let pair = pty_system
        .openpty(PtySize {
            rows: 30,
            cols: 120,
            pixel_width: 0,
            pixel_height: 0,
        })
        .map_err(pty_error)?;
    let mut command = CommandBuilder::new(program);
    command.cwd(cwd);
    let mut child = pair.slave.spawn_command(command).map_err(pty_error)?;
    drop(pair.slave);

    let mut reader = pair.master.try_clone_reader().map_err(pty_error)?;
    let output = Arc::clone(&on_output);
    let reader_thread = std::thread::spawn(move || {
        let mut buffer = [0; 4096];
        let mut control_state = TerminalControl::Text;
        loop {
            match reader.read(&mut buffer) {
                Ok(0) => break,
                Ok(size) => {
                    let mut text = Vec::with_capacity(size);
                    strip_terminal_controls(&buffer[..size], &mut control_state, &mut text);
                    if !text.is_empty() {
                        output(decode_command_output(&text));
                    }
                }
                Err(_) => break,
            }
        }
    });

    let mut cancelled = false;
    let status = loop {
        if stop.load(Ordering::SeqCst) {
            cancelled = true;
            terminate_pty_child(child.as_mut());
            break child.wait();
        }
        match child.try_wait() {
            Ok(Some(status)) => break Ok(status),
            Ok(None) => std::thread::sleep(Duration::from_millis(50)),
            Err(error) => break Err(error),
        }
    };
    drop(pair.master);
    let _ = reader_thread.join();

    if cancelled {
        Ok(RunResult::Cancelled)
    } else if status.map(|status| status.success()).unwrap_or(false) {
        Ok(RunResult::Success)
    } else {
        Ok(RunResult::Failed)
    }
}
