// SPDX-License-Identifier: GPL-2.0-or-later

use std::path::Path;

#[cfg(target_os = "windows")]
mod platform {
    use std::ffi::OsStr;
    use std::os::windows::ffi::OsStrExt;
    use std::path::Path;
    use std::ptr;

    use windows_sys::Win32::Foundation::{CloseHandle, FreeLibrary, INVALID_HANDLE_VALUE};
    use windows_sys::Win32::System::Diagnostics::ToolHelp::{
        CreateToolhelp32Snapshot, Process32FirstW, Process32NextW, PROCESSENTRY32W,
        TH32CS_SNAPPROCESS,
    };
    use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryW};
    use windows_sys::Win32::UI::WindowsAndMessaging::{MessageBoxW, MB_ICONERROR, MB_OK};

    fn to_wide_null(s: &str) -> Vec<u16> {
        OsStr::new(s).encode_wide().chain(Some(0)).collect()
    }

    pub fn show_error_box(title: &str, msg: &str) {
        let w_title = to_wide_null(title);
        let w_msg = to_wide_null(msg);
        unsafe {
            MessageBoxW(
                ptr::null_mut(),
                w_msg.as_ptr(),
                w_title.as_ptr(),
                MB_ICONERROR | MB_OK,
            );
        }
    }

    fn is_steam_process_running() -> bool {
        unsafe {
            let snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if snap == INVALID_HANDLE_VALUE {
                return false;
            }
            let mut entry: PROCESSENTRY32W = std::mem::zeroed();
            entry.dwSize = std::mem::size_of::<PROCESSENTRY32W>() as u32;
            let mut found = false;
            if Process32FirstW(snap, &mut entry) != 0 {
                loop {
                    let len = entry
                        .szExeFile
                        .iter()
                        .position(|&c| c == 0)
                        .unwrap_or(entry.szExeFile.len());
                    let exe = String::from_utf16_lossy(&entry.szExeFile[..len]);
                    if exe.eq_ignore_ascii_case("steam.exe") {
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

    pub fn verify_steam_running_for_online(base_dir: &Path) -> bool {
        if !is_steam_process_running() {
            return false;
        }
        let dll_path = base_dir.join("steam_api64.dll");
        let wide_path = to_wide_null(&dll_path.to_string_lossy());
        unsafe {
            let hmod = LoadLibraryW(wide_path.as_ptr());
            if hmod.is_null() {
                // Fall back to process check if steam_api64.dll is unavailable in this folder
                return true;
            }
            let sym = GetProcAddress(hmod, b"SteamAPI_IsSteamRunning\0".as_ptr());
            let running = match sym {
                Some(f) => {
                    let func: extern "C" fn() -> bool = std::mem::transmute(f);
                    func()
                }
                None => true,
            };
            FreeLibrary(hmod);
            running
        }
    }
}

#[cfg(not(target_os = "windows"))]
mod platform {
    use std::fs;
    use std::path::Path;
    use std::process::Command;

    pub fn show_error_box(title: &str, msg: &str) {
        eprintln!("[{title}] {msg}");
        if Command::new("zenity")
            .args(["--error", "--title", title, "--text", msg])
            .spawn()
            .is_err()
        {
            let _ = Command::new("kdialog")
                .args(["--title", title, "--error", msg])
                .spawn();
        }
    }

    fn is_steam_process_running() -> bool {
        let Ok(entries) = fs::read_dir("/proc") else {
            return false;
        };
        for entry in entries.flatten() {
            let name = entry.file_name();
            let Some(pid_str) = name.to_str() else {
                continue;
            };
            if !pid_str.bytes().all(|b| b.is_ascii_digit()) {
                continue;
            }
            if let Ok(comm) = fs::read_to_string(entry.path().join("comm")) {
                let proc_name = comm.trim();
                if proc_name.eq_ignore_ascii_case("steam")
                    || proc_name.eq_ignore_ascii_case("steamwebhelper")
                {
                    return true;
                }
            }
        }
        false
    }

    pub fn verify_steam_running_for_online(_base_dir: &Path) -> bool {
        is_steam_process_running()
    }
}

pub fn show_error_box(title: &str, msg: &str) {
    platform::show_error_box(title, msg);
}

/// Called ONLY when the user clicks "Play" in Online Mode — never called at launcher startup!
pub fn verify_steam_running_for_online(base_dir: &Path) -> bool {
    platform::verify_steam_running_for_online(base_dir)
}
