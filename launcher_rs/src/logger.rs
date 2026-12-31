// SPDX-License-Identifier: GPL-2.0-or-later

use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::{Mutex, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

static LOG_FILE_PATH: OnceLock<PathBuf> = OnceLock::new();
static LOG_LOCK: Mutex<()> = Mutex::new(());

pub fn logs_dir(base_dir: &Path) -> PathBuf {
    base_dir.join("logs")
}

/// Converts UNIX epoch seconds to an ASCII UTC timestamp ("YYYY-MM-DD HH:MM:SSZ").
fn utc_timestamp() -> String {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);

    let sec_of_day = secs % 86_400;
    let hour = sec_of_day / 3_600;
    let minute = (sec_of_day % 3_600) / 60;
    let second = sec_of_day % 60;

    // Howard Hinnant civil-from-days algorithm (pure integer, zero deps).
    let z = (secs / 86_400) as i64 + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1_460 + doe / 36_524 - doe / 146_096) / 365;
    let y = (yoe as i64) + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = if m <= 2 { y + 1 } else { y };

    format!("{year:04}-{m:02}-{d:02} {hour:02}:{minute:02}:{second:02}Z")
}

/// Redacts local user profile directories so shared logs don't expose usernames.
fn redact_user_paths(input: &str) -> String {
    let mut out = input.to_string();
    for var in ["USERPROFILE", "HOME"] {
        if let Ok(val) = std::env::var(var) {
            let trimmed = val.trim_end_matches(['\\', '/']);
            if trimmed.len() >= 3 {
                out = out.replace(trimmed, "<USER_HOME>");
                let alt = trimmed.replace('\\', "/");
                if alt != trimmed {
                    out = out.replace(&alt, "<USER_HOME>");
                }
            }
        }
    }
    out
}

fn write_line(level: &str, msg: &str) {
    let Some(path) = LOG_FILE_PATH.get() else {
        return;
    };
    let clean = redact_user_paths(msg).replace(['\r', '\n'], " ");
    let line = format!("[{}] [{}] {}\n", utc_timestamp(), level, clean);
    let _guard = LOG_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(path) {
        let _ = f.write_all(line.as_bytes());
    }
}

/// Initializes portable launcher logging at `<base_dir>/logs/launcher.log` and registers a panic hook.
pub fn init(base_dir: &Path) {
    let dir = logs_dir(base_dir);
    let _ = fs::create_dir_all(&dir);
    let path = dir.join("launcher.log");

    // Simple size guard: reset if log grows past 2 MB.
    if let Ok(meta) = fs::metadata(&path) {
        if meta.len() > 2 * 1024 * 1024 {
            let _ = fs::write(&path, b"");
        }
    }

    let _ = LOG_FILE_PATH.set(path);

    let prev_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        write_line("PANIC", &format!("{info}"));
        prev_hook(info);
    }));
}

pub fn info(msg: &str) {
    write_line("INFO", msg);
}

#[allow(dead_code)]
pub fn warn(msg: &str) {
    write_line("WARN", msg);
}

pub fn error(msg: &str) {
    write_line("ERROR", msg);
}
