use std::cell::Cell;
use std::fs::{self, OpenOptions};
use std::io;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::constants::APP_NAME;

static NEXT_NONCE: AtomicU64 = AtomicU64::new(1);

thread_local! {
    static IN_CAUGHT_WORKER: Cell<bool> = const { Cell::new(false) };
}

fn next_nonce() -> u64 {
    NEXT_NONCE.fetch_add(1, Ordering::Relaxed)
}

/// Returns `true` when the current thread is executing inside `catch_worker_panic`,
/// allowing the global panic hook to skip modal GUI dialogs on background threads.
pub fn is_in_caught_worker() -> bool {
    IN_CAUGHT_WORKER.with(|c| c.get())
}

/// Execute a background worker closure while catching unwinds cleanly without triggering
/// modal GUI dialogs from the global panic hook on a non-main thread.
pub fn catch_worker_panic<T, F>(f: F) -> Result<T, String>
where
    F: FnOnce() -> Result<T, String>,
{
    struct Guard(bool);
    impl Drop for Guard {
        fn drop(&mut self) {
            IN_CAUGHT_WORKER.with(|c| c.set(self.0));
        }
    }
    let prev = IN_CAUGHT_WORKER.with(|c| {
        let p = c.get();
        c.set(true);
        p
    });
    let _guard = Guard(prev);

    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)) {
        Ok(res) => res,
        Err(payload) => {
            if let Some(s) = payload.downcast_ref::<&str>() {
                Err(format!("Unexpected internal error: {}", s))
            } else if let Some(s) = payload.downcast_ref::<String>() {
                Err(format!("Unexpected internal error: {}", s))
            } else {
                Err("Unexpected internal error in background task.".to_string())
            }
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DirWriteAccess {
    Writable,
    NeedsElevation(String),
    DeniedEvenElevated(String),
    Unavailable(String),
}

impl DirWriteAccess {
    pub fn is_writable(&self) -> bool {
        matches!(self, Self::Writable)
    }

    pub fn message(&self) -> Option<&str> {
        match self {
            Self::Writable => None,
            Self::NeedsElevation(m) | Self::DeniedEvenElevated(m) | Self::Unavailable(m) => {
                Some(m.as_str())
            }
        }
    }
}

/// Returns `true` if the current process is running with Administrator (Windows) or root (Unix) privileges.
pub fn is_elevated() -> bool {
    #[cfg(windows)]
    {
        windows_impl::is_process_elevated()
    }
    #[cfg(unix)]
    {
        extern "C" {
            fn geteuid() -> u32;
        }
        unsafe { geteuid() == 0 }
    }
    #[cfg(not(any(windows, unix)))]
    {
        false
    }
}

/// Returns `true` if `path` looks like a Windows system/protected directory (e.g. `Program Files`).
#[allow(dead_code)]
pub fn is_protected_windows_path(path: &Path) -> bool {
    let lower = path.to_string_lossy().to_ascii_lowercase().replace('/', "\\");
    lower.contains("\\program files\\")
        || lower.ends_with("\\program files")
        || lower.contains("\\program files (x86)\\")
        || lower.ends_with("\\program files (x86)")
        || lower.contains("\\windows\\")
        || lower.ends_with("\\windows")
}

/// Probe whether `dir` is actually writable right now by creating and removing a unique temp file.
pub fn probe_dir_writable(dir: &Path) -> DirWriteAccess {
    if !dir.is_dir() {
        return DirWriteAccess::Unavailable(format!(
            "Directory does not exist: {}",
            dir.display()
        ));
    }

    let pid = std::process::id();
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let seq = next_nonce();
    let probe_path = dir.join(format!(".pr_opti_write_probe_{}_{}_{}.tmp", pid, nanos, seq));

    match OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&probe_path)
    {
        Ok(file) => {
            drop(file);
            let _ = fs::remove_file(&probe_path);
            DirWriteAccess::Writable
        }
        Err(e) => {
            let is_perm = e.kind() == io::ErrorKind::PermissionDenied
                || e.raw_os_error() == Some(5);
            if is_perm {
                if !is_elevated() {
                    #[cfg(windows)]
                    {
                        DirWriteAccess::NeedsElevation(format!(
                            "Folder {} requires Administrator permissions to modify.",
                            dir.display()
                        ))
                    }
                    #[cfg(not(windows))]
                    {
                        DirWriteAccess::NeedsElevation(format!(
                            "No write permission for {} ({}). Fix folder ownership/permissions (chmod/chown) before installing.",
                            dir.display(),
                            e
                        ))
                    }
                } else {
                    #[cfg(windows)]
                    {
                        DirWriteAccess::DeniedEvenElevated(format!(
                            "Cannot write to {} even while running as Administrator ({}). Check if the folder is read-only, mounted read-only, or blocked by antivirus / Controlled Folder Access.",
                            dir.display(),
                            e
                        ))
                    }
                    #[cfg(not(windows))]
                    {
                        DirWriteAccess::DeniedEvenElevated(format!(
                            "Cannot write to {} even as root ({}). Check if the filesystem is mounted read-only or immutable.",
                            dir.display(),
                            e
                        ))
                    }
                }
            } else {
                DirWriteAccess::Unavailable(format!(
                    "Cannot write to {}: {}",
                    dir.display(),
                    e
                ))
            }
        }
    }
}

/// Format an I/O error with actionable, OS-aware guidance (UAC/Admin, locked file, read-only, disk full).
pub fn format_io_error(action: &str, path: &Path, err: &io::Error) -> String {
    let raw = err.raw_os_error();
    let is_perm = err.kind() == io::ErrorKind::PermissionDenied || raw == Some(5);

    #[cfg(windows)]
    {
        if raw == Some(32) || raw == Some(33) || raw == Some(1224) {
            return format!(
                "{} {}: {} — File is in use or loaded by another process. Close PRBF2.exe, PRLauncher.exe, or any program holding this file and try again.",
                action,
                path.display(),
                err
            );
        }
        if raw == Some(225) || raw == Some(226) {
            return format!(
                "{} {}: {} — Blocked or quarantined by antivirus / Windows Defender. Add an exclusion for your PR:BF2 folder or allow the file in Windows Security and retry.",
                action,
                path.display(),
                err
            );
        }
        if raw == Some(19) {
            return format!(
                "{} {}: {} — Target drive or media is write-protected.",
                action,
                path.display(),
                err
            );
        }
        if raw == Some(206) {
            return format!(
                "{} {}: {} — Path exceeds the Windows path length limit.",
                action,
                path.display(),
                err
            );
        }
        if raw == Some(112) {
            return format!(
                "{} {}: {} — Not enough free disk space on the target drive.",
                action,
                path.display(),
                err
            );
        }
        if is_perm {
            if !is_elevated() {
                return format!(
                    "{} {}: {} — Access denied. If PR:BF2 is installed in a protected folder (such as Program Files), close the game and click 'Restart as Administrator' (or run {} as Administrator).",
                    action,
                    path.display(),
                    err,
                    APP_NAME
                );
            } else {
                return format!(
                    "{} {}: {} — Access denied even while running as Administrator. Check if the file is marked Read-Only, blocked by antivirus / Windows Controlled Folder Access, or locked by a running process.",
                    action,
                    path.display(),
                    err
                );
            }
        }
    }

    #[cfg(not(windows))]
    {
        if raw == Some(30) {
            return format!(
                "{} {}: {} — Target filesystem is mounted read-only.",
                action,
                path.display(),
                err
            );
        }
        if raw == Some(28) {
            return format!(
                "{} {}: {} — Not enough free disk space on the target filesystem.",
                action,
                path.display(),
                err
            );
        }
        if is_perm {
            return format!(
                "{} {}: {} — Permission denied. Check directory ownership and write permissions (chmod/chown) for this folder.",
                action,
                path.display(),
                err
            );
        }
    }

    format!("{} {}: {}", action, path.display(), err)
}

/// Clear the read-only permission bit on an existing file so replacement/removal does not fail with `PermissionDenied`.
pub fn clear_readonly_if_needed(path: &Path) {
    if let Ok(meta) = fs::metadata(path) {
        let mut perms = meta.permissions();
        if perms.readonly() {
            #[allow(clippy::permissions_set_readonly_false)]
            perms.set_readonly(false);
            let _ = fs::set_permissions(path, perms);
        }
    }
}

/// Atomically replace `target` with an already-written temporary file `tmp` in the same directory,
/// preserving `target` via a temporary backup swap if direct rename fails (e.g. on Windows).
pub fn replace_file_atomic(tmp: &Path, target: &Path) -> Result<(), String> {
    if target.is_dir() {
        let _ = fs::remove_file(tmp);
        return Err(format!(
            "Failed saving {}: target path is a directory, not a file.",
            target.display()
        ));
    }

    let file_name = target
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file");
    let pid = std::process::id();
    let seq = next_nonce();

    clear_readonly_if_needed(target);

    if let Err(initial_err) = fs::rename(tmp, target) {
        if target.is_file() {
            // Preserve the existing file via a backup rename instead of deleting it blindly.
            // If replacing target still fails, restore the original file cleanly.
            let bak = target.with_file_name(format!(".{}.propti.{}.{}.bak", file_name, pid, seq));
            clear_readonly_if_needed(&bak);
            let _ = fs::remove_file(&bak);
            if let Err(bak_err) = fs::rename(target, &bak) {
                let _ = fs::remove_file(tmp);
                return Err(format_io_error(
                    &format!("Failed replacing (rename: {})", initial_err),
                    target,
                    &bak_err,
                ));
            }
            if let Err(replace_err) = fs::rename(tmp, target) {
                // Restore original file before reporting error.
                let _ = fs::rename(&bak, target);
                let _ = fs::remove_file(tmp);
                return Err(format_io_error(
                    &format!("Failed replacing (initial: {})", initial_err),
                    target,
                    &replace_err,
                ));
            }
            let _ = fs::remove_file(&bak);
        } else {
            let _ = fs::remove_file(tmp);
            return Err(format_io_error("Failed saving", target, &initial_err));
        }
    }

    Ok(())
}

/// Safely and atomically write `bytes` to `target` without ever destroying `target` if replacement fails.
pub fn write_atomic(target: &Path, bytes: &[u8]) -> Result<(), String> {
    let file_name = target
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file");
    let pid = std::process::id();
    let seq = next_nonce();
    let tmp = target.with_file_name(format!(".{}.propti.{}.{}.tmp", file_name, pid, seq));

    if let Err(e) = fs::write(&tmp, bytes) {
        let _ = fs::remove_file(&tmp);
        return Err(format_io_error("Failed writing", &tmp, &e));
    }

    replace_file_atomic(&tmp, target)
}

/// Remove a file, clearing read-only attributes first and formatting errors with OS-aware hints.
pub fn remove_file_safe(path: &Path) -> Result<(), String> {
    clear_readonly_if_needed(path);
    fs::remove_file(path).map_err(|e| format_io_error("Failed removing", path, &e))
}

/// Rename a file with OS-aware permission/lock error formatting.
pub fn rename_safe(from: &Path, to: &Path) -> Result<(), String> {
    clear_readonly_if_needed(from);
    clear_readonly_if_needed(to);
    fs::rename(from, to).map_err(|e| {
        format_io_error(
            &format!("Failed renaming {} ->", from.display()),
            to,
            &e,
        )
    })
}

/// Copy a file atomically with OS-aware error formatting.
pub fn copy_file_atomic(from: &Path, to: &Path) -> Result<(), String> {
    let bytes = fs::read(from).map_err(|e| format_io_error("Failed reading", from, &e))?;
    write_atomic(to, &bytes)
}

/// Read a text file resiliently (handling UTF-8, UTF-8 BOM, UTF-16 LE/BE BOM from Notepad,
/// and falling back to lossy UTF-8 so non-UTF-8 comments never break config loading).
pub fn read_text_lossy(path: &Path) -> Result<String, String> {
    let bytes = fs::read(path).map_err(|e| format_io_error("Failed reading", path, &e))?;
    Ok(decode_text_bytes(&bytes))
}

pub fn decode_text_bytes(bytes: &[u8]) -> String {
    if bytes.starts_with(&[0xFF, 0xFE]) && bytes.len() >= 2 {
        let u16s: Vec<u16> = bytes[2..]
            .chunks_exact(2)
            .map(|c| u16::from_le_bytes([c[0], c[1]]))
            .collect();
        return String::from_utf16_lossy(&u16s);
    }
    if bytes.starts_with(&[0xFE, 0xFF]) && bytes.len() >= 2 {
        let u16s: Vec<u16> = bytes[2..]
            .chunks_exact(2)
            .map(|c| u16::from_be_bytes([c[0], c[1]]))
            .collect();
        return String::from_utf16_lossy(&u16s);
    }
    String::from_utf8_lossy(bytes).into_owned()
}

/// Relaunch the current manager executable with Administrator privileges via Windows UAC (`runas`).
pub fn relaunch_as_admin(args: &[String]) -> Result<(), String> {
    #[cfg(windows)]
    {
        windows_impl::shell_execute_runas(args)
    }
    #[cfg(not(windows))]
    {
        let _ = args;
        Err(format!(
            "Automatic elevation is only supported on Windows. Fix folder permissions or run {} with write access.",
            APP_NAME
        ))
    }
}

/// On Windows release builds (`windows_subsystem = "windows"`), attach to the parent console
/// so CLI commands (`--help`, `status`, `install`, etc.) print output normally in cmd/PowerShell.
pub fn attach_parent_console_if_windows() {
    #[cfg(windows)]
    {
        windows_impl::attach_parent_console();
    }
}

/// Check if `PRBF2.exe` is currently running on Windows using `CreateToolhelp32Snapshot`
/// (works even without write permissions in `Program Files` and never opens `.exe` for write).
#[cfg(windows)]
pub fn is_prbf2_running_windows() -> bool {
    windows_impl::is_process_name_running("PRBF2.exe")
}

/// Format an argument list into a Windows command-line string following `CommandLineToArgvW` rules.
#[cfg_attr(not(windows), allow(dead_code))]
pub fn format_windows_cmdline(args: &[String]) -> String {
    args.iter()
        .map(|a| quote_windows_arg(a))
        .collect::<Vec<_>>()
        .join(" ")
}

#[cfg_attr(not(windows), allow(dead_code))]
fn quote_windows_arg(arg: &str) -> String {
    if !arg.is_empty() && !arg.chars().any(|c| matches!(c, ' ' | '\t' | '\n' | '\r' | '"')) {
        return arg.to_string();
    }
    let mut out = String::with_capacity(arg.len() + 2);
    out.push('"');
    let mut backslashes = 0usize;
    for ch in arg.chars() {
        if ch == '\\' {
            backslashes += 1;
        } else if ch == '"' {
            for _ in 0..(backslashes * 2 + 1) {
                out.push('\\');
            }
            out.push('"');
            backslashes = 0;
        } else {
            for _ in 0..backslashes {
                out.push('\\');
            }
            backslashes = 0;
            out.push(ch);
        }
    }
    for _ in 0..(backslashes * 2) {
        out.push('\\');
    }
    out.push('"');
    out
}

#[cfg(windows)]
mod windows_impl {
    use std::ffi::c_void;
    use std::os::windows::ffi::OsStrExt;
    use std::path::PathBuf;

    use super::format_windows_cmdline;

    type Handle = *mut c_void;
    const TOKEN_QUERY: u32 = 0x0008;
    const TOKEN_ELEVATION_CLASS: u32 = 20;
    const SW_SHOWNORMAL: i32 = 1;
    const ATTACH_PARENT_PROCESS: u32 = 0xFFFF_FFFF;
    const TH32CS_SNAPPROCESS: u32 = 0x0000_0002;
    const INVALID_HANDLE_VALUE: Handle = (-1isize) as Handle;
    const ERROR_CANCELLED: u32 = 1223;
    const ERROR_ACCESS_DENIED: u32 = 5;
    const SEE_MASK_NOASYNC: u32 = 0x0000_0100;
    const SEE_MASK_FLAG_NO_UI: u32 = 0x0000_0400;

    #[repr(C)]
    struct TokenElevation {
        token_is_elevated: u32,
    }

    #[repr(C)]
    struct ShellExecuteInfoW {
        cb_size: u32,
        f_mask: u32,
        hwnd: Handle,
        lp_verb: *const u16,
        lp_file: *const u16,
        lp_parameters: *const u16,
        lp_directory: *const u16,
        n_show: i32,
        h_inst_app: Handle,
        lp_id_list: *mut c_void,
        lp_class: *const u16,
        hkey_class: Handle,
        dw_hot_key: u32,
        h_icon_or_monitor: Handle,
        h_process: Handle,
    }

    #[repr(C)]
    struct ProcessEntry32W {
        dw_size: u32,
        cnt_usage: u32,
        th32_process_id: u32,
        th32_default_heap_id: usize,
        th32_module_id: u32,
        cnt_threads: u32,
        th32_parent_process_id: u32,
        pc_pri_class_base: i32,
        dw_flags: u32,
        sz_exe_file: [u16; 260],
    }

    #[link(name = "kernel32")]
    extern "system" {
        fn GetCurrentProcess() -> Handle;
        fn CloseHandle(handle: Handle) -> i32;
        fn GetLastError() -> u32;
        fn AttachConsole(dw_process_id: u32) -> i32;
        fn CreateToolhelp32Snapshot(dw_flags: u32, th32_process_id: u32) -> Handle;
        fn Process32FirstW(h_snapshot: Handle, lppe: *mut ProcessEntry32W) -> i32;
        fn Process32NextW(h_snapshot: Handle, lppe: *mut ProcessEntry32W) -> i32;
    }

    #[link(name = "advapi32")]
    extern "system" {
        fn OpenProcessToken(
            process_handle: Handle,
            desired_access: u32,
            token_handle: *mut Handle,
        ) -> i32;
        fn GetTokenInformation(
            token_handle: Handle,
            token_information_class: u32,
            token_information: *mut c_void,
            token_information_length: u32,
            return_length: *mut u32,
        ) -> i32;
    }

    #[link(name = "shell32")]
    extern "system" {
        fn ShellExecuteExW(p_exec_info: *mut ShellExecuteInfoW) -> i32;
    }

    fn to_wide_null(s: &std::ffi::OsStr) -> Vec<u16> {
        s.encode_wide().chain(std::iter::once(0)).collect()
    }

    pub fn is_process_elevated() -> bool {
        unsafe {
            let mut token: Handle = std::ptr::null_mut();
            if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
                return false;
            }
            let mut elev = TokenElevation {
                token_is_elevated: 0,
            };
            let mut ret_len: u32 = 0;
            let ok = GetTokenInformation(
                token,
                TOKEN_ELEVATION_CLASS,
                (&mut elev as *mut TokenElevation).cast::<c_void>(),
                std::mem::size_of::<TokenElevation>() as u32,
                &mut ret_len,
            );
            CloseHandle(token);
            ok != 0 && elev.token_is_elevated != 0
        }
    }

    pub fn attach_parent_console() {
        unsafe {
            let _ = AttachConsole(ATTACH_PARENT_PROCESS);
        }
    }

    pub fn is_process_name_running(target_exe: &str) -> bool {
        unsafe {
            let snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if snap.is_null() || snap == INVALID_HANDLE_VALUE {
                return false;
            }
            let mut entry: ProcessEntry32W = std::mem::zeroed();
            entry.dw_size = std::mem::size_of::<ProcessEntry32W>() as u32;
            let mut found = false;
            if Process32FirstW(snap, &mut entry) != 0 {
                loop {
                    let len = entry
                        .sz_exe_file
                        .iter()
                        .position(|&c| c == 0)
                        .unwrap_or(entry.sz_exe_file.len());
                    let name = String::from_utf16_lossy(&entry.sz_exe_file[..len]);
                    if name.eq_ignore_ascii_case(target_exe) {
                        found = true;
                        break;
                    }
                    if Process32NextW(snap, &mut entry) == 0 {
                        break;
                    }
                }
            }
            CloseHandle(snap);
            found
        }
    }

    pub fn shell_execute_runas(args: &[String]) -> Result<(), String> {
        let exe: PathBuf = std::env::current_exe()
            .map_err(|e| format!("Cannot locate current executable: {}", e))?;
        let verb = to_wide_null(std::ffi::OsStr::new("runas"));
        let file = to_wide_null(exe.as_os_str());
        let params_str = format_windows_cmdline(args);
        let params = to_wide_null(std::ffi::OsStr::new(&params_str));
        let cwd = exe.parent().map(|p| to_wide_null(p.as_os_str()));

        let mut sei: ShellExecuteInfoW = unsafe { std::mem::zeroed() };
        sei.cb_size = std::mem::size_of::<ShellExecuteInfoW>() as u32;
        sei.f_mask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        sei.lp_verb = verb.as_ptr();
        sei.lp_file = file.as_ptr();
        sei.lp_parameters = if params_str.is_empty() {
            std::ptr::null()
        } else {
            params.as_ptr()
        };
        sei.lp_directory = cwd.as_ref().map_or(std::ptr::null(), |v| v.as_ptr());
        sei.n_show = SW_SHOWNORMAL;

        let ok = unsafe { ShellExecuteExW(&mut sei) };
        if ok != 0 {
            if !sei.h_process.is_null() {
                unsafe {
                    CloseHandle(sei.h_process);
                }
            }
            Ok(())
        } else {
            let last_err = unsafe { GetLastError() };
            if last_err == ERROR_CANCELLED || last_err == ERROR_ACCESS_DENIED {
                Err("Administrator elevation (UAC) was cancelled or denied.".to_string())
            } else {
                Err(format!(
                    "Failed to relaunch as Administrator (Win32 error {}).",
                    last_err
                ))
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn windows_cmdline_quoting_handles_spaces_and_backslashes() {
        let args = vec![
            "gui".to_string(),
            "--path".to_string(),
            r"C:\Program Files (x86)\Project Reality\Project Reality BF2\".to_string(),
        ];
        assert_eq!(
            format_windows_cmdline(&args),
            r#"gui --path "C:\Program Files (x86)\Project Reality\Project Reality BF2\\""#
        );
    }

    #[test]
    fn probe_dir_writable_and_write_atomic_round_trip() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_platform_test_{}", nanos));
        fs::create_dir_all(&dir).unwrap();

        assert_eq!(probe_dir_writable(&dir), DirWriteAccess::Writable);

        let f = dir.join("test.ini");
        write_atomic(&f, b"v1").unwrap();
        assert_eq!(fs::read(&f).unwrap(), b"v1");

        // Mark read-only and verify write_atomic still succeeds cleanly
        let mut perms = fs::metadata(&f).unwrap().permissions();
        perms.set_readonly(true);
        fs::set_permissions(&f, perms).unwrap();

        write_atomic(&f, b"v2").unwrap();
        assert_eq!(fs::read(&f).unwrap(), b"v2");

        // Mark read-only and verify remove_file_safe removes cleanly
        let mut perms = fs::metadata(&f).unwrap().permissions();
        perms.set_readonly(true);
        fs::set_permissions(&f, perms).unwrap();
        remove_file_safe(&f).unwrap();
        assert!(!f.exists());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn probe_missing_dir_returns_unavailable() {
        let missing = std::env::temp_dir().join("pr_opti_definitely_does_not_exist_12345");
        assert!(matches!(
            probe_dir_writable(&missing),
            DirWriteAccess::Unavailable(_)
        ));
    }

    #[test]
    fn protected_windows_path_detection() {
        assert!(is_protected_windows_path(Path::new(
            r"C:\Program Files (x86)\Project Reality\Project Reality BF2"
        )));
        assert!(is_protected_windows_path(Path::new(
            r"C:\Program Files\Project Reality"
        )));
        assert!(!is_protected_windows_path(Path::new(r"D:\Games\PRBF2")));
    }

    #[test]
    fn decode_text_bytes_handles_utf16_le_and_lossy_utf8() {
        let mut utf16le = vec![0xFF, 0xFE];
        for cu in "enabled=1\n".encode_utf16() {
            utf16le.extend_from_slice(&cu.to_le_bytes());
        }
        assert_eq!(decode_text_bytes(&utf16le), "enabled=1\n");

        let latin1 = b"enabled=1 # caf\xe9\n";
        let decoded = decode_text_bytes(latin1);
        assert!(decoded.starts_with("enabled=1 # caf"));
    }

    #[cfg(unix)]
    #[test]
    fn probe_readonly_dir_reports_needs_elevation_when_non_root() {
        use std::os::unix::fs::PermissionsExt;
        if is_elevated() {
            return;
        }
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_ro_probe_{}", nanos));
        fs::create_dir_all(&dir).unwrap();
        fs::set_permissions(&dir, fs::Permissions::from_mode(0o555)).unwrap();

        let access = probe_dir_writable(&dir);
        fs::set_permissions(&dir, fs::Permissions::from_mode(0o755)).unwrap();
        let _ = fs::remove_dir_all(&dir);

        assert!(matches!(access, DirWriteAccess::NeedsElevation(_)));
    }

    #[test]
    fn rapid_consecutive_probes_never_collide() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_rapid_probe_{}", nanos));
        fs::create_dir_all(&dir).unwrap();
        for _ in 0..16 {
            assert_eq!(probe_dir_writable(&dir), DirWriteAccess::Writable);
        }
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn catch_worker_panic_sets_and_resets_thread_flag() {
        assert!(!is_in_caught_worker());
        let mut flag_inside = false;
        let res: Result<(), String> = catch_worker_panic(|| {
            flag_inside = is_in_caught_worker();
            panic!("boom from worker");
        });
        assert!(flag_inside);
        assert!(!is_in_caught_worker());
        let err = res.expect_err("panic must return Err");
        assert!(err.contains("boom from worker"));
    }
}
