// SPDX-License-Identifier: GPL-2.0-or-later

pub const APP_VERSION: &str = "1.3.1";
pub const GITHUB_REPO_URL: &str = "https://github.com/Huboui/JoJo-EoH-pc-port";
pub const GITHUB_RELEASES_URL: &str = "https://github.com/Huboui/JoJo-EoH-pc-port/releases";
const GITHUB_API_HOST: &str = "api.github.com";
const GITHUB_API_PATH: &str = "/repos/Huboui/JoJo-EoH-pc-port/releases/latest";

pub struct ChangelogEntry {
    pub version: &'static str,
    pub title: &'static str,
    pub items: &'static [&'static str],
}

pub const LOCAL_CHANGELOG: &[ChangelogEntry] = &[
    ChangelogEntry {
        version: "v1.3.1",
        title: "Multiplayer Sync, Host Migration, Kick, ARM64 & Audio/Keyboard Fixes",
        items: &[
            "Fixed Intel vs AMD 3p/4p battle desyncs by running RCPPS/RSQRTPS (+ VEX) translation on Intel Windows CPUs even without red-zone patching and across uncovered functions.",
            "Added host migration ownership events (ROOM_OWNER_CHANGED), GrantRoomOwner, 2v2-to-1v1 first-invite transition cleanup, and owner-verified KickoutRoomMember with optional rejoin block.",
            "Fixed keyboard-only frame drops on Windows by eliminating periodic empty XInput/SDL controller polling.",
            "Lowered audio latency (256-sample grain / 512 on ARM64) and elevated AudioOutputThread to Critical priority for steadier sound effects.",
            "Disabled static Windows guest red-zone patching on ARM64 Prism hosts and added portable ./logs/ (launcher.log, shadps4.log, shad_log.txt, crash_log.txt) with detailed crash diagnostics.",
        ],
    },
    ChangelogEntry {
        version: "v1.3.0",
        title: "60 FPS Mode, Custom Texture Packs, Linux & RecompLauncher Support",
        items: &[
            "Cross-platform Launcher & Game build support for Windows x64, Windows on ARM64 (Prism SSE4.2), and native Linux / Steam Deck.",
            "Added optional 60 FPS Mode (offline only; online matches auto-sync to 30 FPS) and ultrawide AOB patches.",
            "Added Custom Texture Packs toggle (loads PNG/DDS texture overrides from custom_textures/).",
            "Added Game Language selector (System Default, English, French, Spanish, Italian, Japanese) and Missing Game Files setup banner with one-click game_data folder creation.",
            "Added ATRAC9/audio stability fixes, RecompLauncher integration, and GitHub Pages setup guide.",
        ],
    },
    ChangelogEntry {
        version: "v1.2.0",
        title: "Multi-Region, 2v2 Multiplayer, Full Mouse/NumPad & Audio/Controller Fixes",
        items: &[
            "Multi-region support: auto-detects CUSA04909 (EU), CUSA03027 (US), CUSA02631 (JP), CUSA04897 (Asia/HK), any game_data/CUSA* dump, and regional NPWR* trophy caches.",
            "Fixed Xbox One USB controller unresponsive under Steam Input by disabling Spacewar AppID 480 Steam Input hijack and adding multi-slot XInput/SDL3 scanning.",
            "Added full Keyboard & Mouse + NumPad support: mouse buttons, scroll wheel, Mouse Camera -> Right Stick with sensitivity control, and NumPad kp0..kp9 with NumLock on or off.",
            "Upgraded Online Multiplayer & 2v2: lobby search now shows host nicknames and connection status/ping bars, full 4-player 2v2 P2P mesh, fixed leaving a room and rejoining another, plus Steam invite and response=4 fixes.",
            "Fixed emulator audio queue backlog and stuttering bug for smooth, low-latency audio.",
        ],
    },
    ChangelogEntry {
        version: "v1.1.0",
        title: "Keyboard Prompt Fixes, Launcher Utility Bar & Full Audit",
        items: &[
            "Fixed keyboard button prompts not applying when launching via JoJo EoH.exe or changing config in the launcher.",
            "Fixed 'options = return' input config error (normalized to 'enter') so Start/Options works cleanly on keyboard.",
            "Upgraded custom keycap renderer with aspect-aware wide keycaps ([ENT], [SPC], [LMB], [RMB]), built-in 5x7 fallback font, vivid BC3 gold-border encoding, and CpuDirty atlas re-matching.",
            "Added compact Launcher utility bar with version badge, GitHub link icon, built-in GitHub Releases Update Checker, and Update Log viewer.",
            "Hardened C++ runtime audit fixes: mutex locks & null checks in libScePad, bounded string copies in libSceNetCtl, SDL timer/surface leak guards, WSACleanup on exit, and reduced controller log spam.",
        ],
    },
    ChangelogEntry {
        version: "v1.0.3",
        title: "Windows on ARM64, Prism SSE4.2 & Qualcomm Adreno Support",
        items: &[
            "Automatic Windows on ARM64 (IsWow64Process2) & Qualcomm Adreno GPU (vendorID 0x5143) detection with first-launch Safe Preset (720p + FSR 3.1; DLSS/XeSS hidden on Adreno).",
            "Recompiled x86_64 host C++ wrapper targeting SSE4.2 instead of AVX2 for faster Microsoft Prism translation.",
            "Added Adreno Vulkan extension feature checks, D16_UNORM_S8_UINT -> D24/D32 depth-stencil fallback, and disabled linear render-target readbacks to preserve TBDR/UBWC speed.",
        ],
    },
    ChangelogEntry {
        version: "v1.0.2",
        title: "Native Rust Launcher, Offline/Online Modes & Steam Input Glyphs",
        items: &[
            "Built ultra-fast standalone Rust launcher (EoH_Launcher.exe) with zero Steam checks at startup.",
            "Added Offline Mode (no Steam required) and Online Mode (Steam P2P check on Play).",
            "Added real-time Steam Input PNG glyphs, SDL3 offline controller fallback, and dynamic custom keyboard/mouse keycaps.",
        ],
    },
    ChangelogEntry {
        version: "v1.0.1",
        title: "Pure PC P2P Multiplayer & Steamworks Integration",
        items: &[
            "Rebuilt multiplayer stack on Steamworks AppID 480 with Valve Steam Datagram Relay (SDR) virtual peer IPs (10.0.0.x).",
            "Added Steam Overlay (Shift+Tab) invites, +connect_lobby auto-join, and guest-heap callback dispatching.",
        ],
    },
    ChangelogEntry {
        version: "v1.0.0",
        title: "Initial Standalone PC Build & Low-End Optimizations",
        items: &[
            "Async Vulkan pipeline disk caching, render resolution scaler (720p-4K), built-in FSR/RCAS, isolated OptiScaler support, Discord RPC, and Trophy Viewer.",
        ],
    },
];

#[derive(Debug, Clone)]
pub struct ReleaseInfo {
    pub tag_name: String,
    pub name: String,
    pub html_url: String,
    pub published_at: String,
    pub body: String,
}

#[derive(Debug, Clone)]
pub enum UpdateCheckState {
    Idle,
    Checking,
    UpToDate(ReleaseInfo),
    UpdateAvailable(ReleaseInfo),
    NoReleasesYet,
    Error(String),
}

fn parse_semver_tuple(raw: &str) -> (u32, u32, u32) {
    let cleaned = raw
        .trim()
        .trim_start_matches('v')
        .trim_start_matches('V')
        .split('-')
        .next()
        .unwrap_or("");
    let mut parts = cleaned.split('.').map(|p| p.parse::<u32>().unwrap_or(0));
    let major = parts.next().unwrap_or(0);
    let minor = parts.next().unwrap_or(0);
    let patch = parts.next().unwrap_or(0);
    (major, minor, patch)
}

pub fn is_remote_newer(current: &str, remote: &str) -> bool {
    parse_semver_tuple(remote) > parse_semver_tuple(current)
}

fn parse_github_release_json(body_bytes: &[u8]) -> UpdateCheckState {
    let Ok(val) = serde_json::from_slice::<serde_json::Value>(body_bytes) else {
        return UpdateCheckState::Error("Invalid JSON response from GitHub.".to_string());
    };
    let tag = val
        .get("tag_name")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    if tag.is_empty() {
        return UpdateCheckState::NoReleasesYet;
    }
    let name = val
        .get("name")
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .unwrap_or(&tag)
        .to_string();
    let html_url = val
        .get("html_url")
        .and_then(|v| v.as_str())
        .filter(|s| s.starts_with("https://github.com/"))
        .unwrap_or(GITHUB_RELEASES_URL)
        .to_string();
    let published_at = val
        .get("published_at")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .split('T')
        .next()
        .unwrap_or("")
        .to_string();
    let body = val
        .get("body")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();

    let info = ReleaseInfo {
        tag_name: tag.clone(),
        name,
        html_url,
        published_at,
        body,
    };
    if is_remote_newer(APP_VERSION, &tag) {
        UpdateCheckState::UpdateAvailable(info)
    } else {
        UpdateCheckState::UpToDate(info)
    }
}

#[cfg(target_os = "windows")]
mod platform {
    use super::{
        parse_github_release_json, UpdateCheckState, APP_VERSION, GITHUB_API_HOST, GITHUB_API_PATH,
    };
    use std::ffi::OsStr;
    use std::os::raw::c_void;
    use std::os::windows::ffi::OsStrExt;
    use std::ptr;

    use windows_sys::Win32::Foundation::FreeLibrary;
    use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryW};

    fn to_wide_null(s: &str) -> Vec<u16> {
        OsStr::new(s).encode_wide().chain(Some(0)).collect()
    }

    pub fn open_url_in_browser(url: &str) {
        unsafe {
            let dll = to_wide_null("shell32.dll");
            let hmod = LoadLibraryW(dll.as_ptr());
            if hmod.is_null() {
                return;
            }
            if let Some(sym) = GetProcAddress(hmod, b"ShellExecuteW\0".as_ptr()) {
                type ShellExecuteWFn = unsafe extern "system" fn(
                    *mut c_void,
                    *const u16,
                    *const u16,
                    *const u16,
                    *const u16,
                    i32,
                ) -> isize;
                let shell_exec: ShellExecuteWFn = std::mem::transmute(sym);
                let op = to_wide_null("open");
                let target = to_wide_null(url);
                shell_exec(
                    ptr::null_mut(),
                    op.as_ptr(),
                    target.as_ptr(),
                    ptr::null(),
                    ptr::null(),
                    1, // SW_SHOWNORMAL
                );
            }
            FreeLibrary(hmod);
        }
    }

    pub fn check_github_latest_release() -> UpdateCheckState {
        const WINHTTP_ACCESS_TYPE_DEFAULT_PROXY: u32 = 0;
        const INTERNET_DEFAULT_HTTPS_PORT: u16 = 443;
        const WINHTTP_FLAG_SECURE: u32 = 0x0080_0000;
        const WINHTTP_ADDREQ_FLAG_ADD: u32 = 0x2000_0000;
        const WINHTTP_QUERY_STATUS_CODE: u32 = 19;
        const WINHTTP_QUERY_FLAG_NUMBER: u32 = 0x2000_0000;
        const MAX_RESPONSE_BYTES: usize = 512 * 1024;

        unsafe {
            let dll = to_wide_null("winhttp.dll");
            let hmod = LoadLibraryW(dll.as_ptr());
            if hmod.is_null() {
                return UpdateCheckState::Error("Could not load winhttp.dll".to_string());
            }

            let res = (|| -> UpdateCheckState {
                let Some(f_open) = GetProcAddress(hmod, b"WinHttpOpen\0".as_ptr()) else {
                    return UpdateCheckState::Error("WinHttpOpen missing".to_string());
                };
                let Some(f_timeouts) = GetProcAddress(hmod, b"WinHttpSetTimeouts\0".as_ptr())
                else {
                    return UpdateCheckState::Error("WinHttpSetTimeouts missing".to_string());
                };
                let Some(f_connect) = GetProcAddress(hmod, b"WinHttpConnect\0".as_ptr()) else {
                    return UpdateCheckState::Error("WinHttpConnect missing".to_string());
                };
                let Some(f_open_req) = GetProcAddress(hmod, b"WinHttpOpenRequest\0".as_ptr())
                else {
                    return UpdateCheckState::Error("WinHttpOpenRequest missing".to_string());
                };
                let Some(f_add_hdr) =
                    GetProcAddress(hmod, b"WinHttpAddRequestHeaders\0".as_ptr())
                else {
                    return UpdateCheckState::Error("WinHttpAddRequestHeaders missing".to_string());
                };
                let Some(f_send) = GetProcAddress(hmod, b"WinHttpSendRequest\0".as_ptr()) else {
                    return UpdateCheckState::Error("WinHttpSendRequest missing".to_string());
                };
                let Some(f_recv) = GetProcAddress(hmod, b"WinHttpReceiveResponse\0".as_ptr())
                else {
                    return UpdateCheckState::Error("WinHttpReceiveResponse missing".to_string());
                };
                let Some(f_query_hdr) = GetProcAddress(hmod, b"WinHttpQueryHeaders\0".as_ptr())
                else {
                    return UpdateCheckState::Error("WinHttpQueryHeaders missing".to_string());
                };
                let Some(f_query_avail) =
                    GetProcAddress(hmod, b"WinHttpQueryDataAvailable\0".as_ptr())
                else {
                    return UpdateCheckState::Error(
                        "WinHttpQueryDataAvailable missing".to_string(),
                    );
                };
                let Some(f_read) = GetProcAddress(hmod, b"WinHttpReadData\0".as_ptr()) else {
                    return UpdateCheckState::Error("WinHttpReadData missing".to_string());
                };
                let Some(f_close) = GetProcAddress(hmod, b"WinHttpCloseHandle\0".as_ptr()) else {
                    return UpdateCheckState::Error("WinHttpCloseHandle missing".to_string());
                };

                type WinHttpOpenFn = unsafe extern "system" fn(
                    *const u16,
                    u32,
                    *const u16,
                    *const u16,
                    u32,
                ) -> *mut c_void;
                type WinHttpSetTimeoutsFn =
                    unsafe extern "system" fn(*mut c_void, i32, i32, i32, i32) -> i32;
                type WinHttpConnectFn =
                    unsafe extern "system" fn(*mut c_void, *const u16, u16, u32) -> *mut c_void;
                type WinHttpOpenRequestFn = unsafe extern "system" fn(
                    *mut c_void,
                    *const u16,
                    *const u16,
                    *const u16,
                    *const u16,
                    *const *const u16,
                    u32,
                ) -> *mut c_void;
                type WinHttpAddRequestHeadersFn =
                    unsafe extern "system" fn(*mut c_void, *const u16, u32, u32) -> i32;
                type WinHttpSendRequestFn = unsafe extern "system" fn(
                    *mut c_void,
                    *const u16,
                    u32,
                    *mut c_void,
                    u32,
                    u32,
                    usize,
                ) -> i32;
                type WinHttpReceiveResponseFn =
                    unsafe extern "system" fn(*mut c_void, *mut c_void) -> i32;
                type WinHttpQueryHeadersFn = unsafe extern "system" fn(
                    *mut c_void,
                    u32,
                    *const u16,
                    *mut c_void,
                    *mut u32,
                    *mut u32,
                ) -> i32;
                type WinHttpQueryDataAvailableFn =
                    unsafe extern "system" fn(*mut c_void, *mut u32) -> i32;
                type WinHttpReadDataFn =
                    unsafe extern "system" fn(*mut c_void, *mut c_void, u32, *mut u32) -> i32;
                type WinHttpCloseHandleFn = unsafe extern "system" fn(*mut c_void) -> i32;

                let winhttp_open: WinHttpOpenFn = std::mem::transmute(f_open);
                let winhttp_timeouts: WinHttpSetTimeoutsFn = std::mem::transmute(f_timeouts);
                let winhttp_connect: WinHttpConnectFn = std::mem::transmute(f_connect);
                let winhttp_open_req: WinHttpOpenRequestFn = std::mem::transmute(f_open_req);
                let winhttp_add_hdr: WinHttpAddRequestHeadersFn = std::mem::transmute(f_add_hdr);
                let winhttp_send: WinHttpSendRequestFn = std::mem::transmute(f_send);
                let winhttp_recv: WinHttpReceiveResponseFn = std::mem::transmute(f_recv);
                let winhttp_query_hdr: WinHttpQueryHeadersFn = std::mem::transmute(f_query_hdr);
                let winhttp_query_avail: WinHttpQueryDataAvailableFn =
                    std::mem::transmute(f_query_avail);
                let winhttp_read: WinHttpReadDataFn = std::mem::transmute(f_read);
                let winhttp_close: WinHttpCloseHandleFn = std::mem::transmute(f_close);

                let ua = to_wide_null(&format!("JoJo-EoH-Launcher/{APP_VERSION}"));
                let session = winhttp_open(
                    ua.as_ptr(),
                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                    ptr::null(),
                    ptr::null(),
                    0,
                );
                if session.is_null() {
                    return UpdateCheckState::Error("WinHttpOpen failed.".to_string());
                }

                winhttp_timeouts(session, 5000, 5000, 5000, 6000);

                let host = to_wide_null(GITHUB_API_HOST);
                let conn = winhttp_connect(session, host.as_ptr(), INTERNET_DEFAULT_HTTPS_PORT, 0);
                if conn.is_null() {
                    winhttp_close(session);
                    return UpdateCheckState::Error(
                        "Could not connect to api.github.com.".to_string(),
                    );
                }

                let verb = to_wide_null("GET");
                let path = to_wide_null(GITHUB_API_PATH);
                let req = winhttp_open_req(
                    conn,
                    verb.as_ptr(),
                    path.as_ptr(),
                    ptr::null(),
                    ptr::null(),
                    ptr::null(),
                    WINHTTP_FLAG_SECURE,
                );
                if req.is_null() {
                    winhttp_close(conn);
                    winhttp_close(session);
                    return UpdateCheckState::Error("Failed to create HTTPS request.".to_string());
                }

                let hdr = to_wide_null("Accept: application/vnd.github+json\r\n");
                winhttp_add_hdr(req, hdr.as_ptr(), u32::MAX, WINHTTP_ADDREQ_FLAG_ADD);

                let ok_send = winhttp_send(req, ptr::null(), 0, ptr::null_mut(), 0, 0, 0);
                if ok_send == 0 || winhttp_recv(req, ptr::null_mut()) == 0 {
                    winhttp_close(req);
                    winhttp_close(conn);
                    winhttp_close(session);
                    return UpdateCheckState::Error(
                        "Unable to reach GitHub (offline or firewall blocked).".to_string(),
                    );
                }

                let mut status_code: u32 = 0;
                let mut status_len: u32 = std::mem::size_of::<u32>() as u32;
                winhttp_query_hdr(
                    req,
                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    ptr::null(),
                    (&mut status_code as *mut u32).cast::<c_void>(),
                    &mut status_len,
                    ptr::null_mut(),
                );

                let mut body_bytes: Vec<u8> = Vec::new();
                if status_code == 200 {
                    loop {
                        let mut avail: u32 = 0;
                        if winhttp_query_avail(req, &mut avail) == 0 || avail == 0 {
                            break;
                        }
                        let remaining = MAX_RESPONSE_BYTES.saturating_sub(body_bytes.len());
                        if remaining == 0 {
                            break;
                        }
                        let to_read = (avail as usize).min(remaining).min(16384);
                        let mut chunk = vec![0u8; to_read];
                        let mut read_now: u32 = 0;
                        if winhttp_read(
                            req,
                            chunk.as_mut_ptr().cast::<c_void>(),
                            to_read as u32,
                            &mut read_now,
                        ) == 0
                            || read_now == 0
                        {
                            break;
                        }
                        body_bytes.extend_from_slice(&chunk[..read_now as usize]);
                    }
                }

                winhttp_close(req);
                winhttp_close(conn);
                winhttp_close(session);

                if status_code == 404 {
                    return UpdateCheckState::NoReleasesYet;
                }
                if status_code == 403 || status_code == 429 {
                    return UpdateCheckState::Error(
                        "GitHub API rate limit reached. Try again later or open Releases directly."
                            .to_string(),
                    );
                }
                if status_code != 200 {
                    return UpdateCheckState::Error(format!(
                        "GitHub returned HTTP {status_code}."
                    ));
                }

                parse_github_release_json(&body_bytes)
            })();

            FreeLibrary(hmod);
            res
        }
    }
}

#[cfg(not(target_os = "windows"))]
mod platform {
    use super::{
        parse_github_release_json, UpdateCheckState, APP_VERSION, GITHUB_API_HOST, GITHUB_API_PATH,
    };
    use std::process::Command;

    pub fn open_url_in_browser(url: &str) {
        let _ = Command::new("xdg-open").arg(url).spawn();
    }

    pub fn check_github_latest_release() -> UpdateCheckState {
        let url = format!("https://{GITHUB_API_HOST}{GITHUB_API_PATH}");
        let ua = format!("JoJo-EoH-Launcher/{APP_VERSION}");
        match Command::new("curl")
            .args([
                "-fsSL",
                "--max-time",
                "6",
                "-H",
                "Accept: application/vnd.github+json",
                "-A",
                &ua,
                &url,
            ])
            .output()
        {
            Ok(out) if out.status.success() => parse_github_release_json(&out.stdout),
            Ok(_) => UpdateCheckState::Error(
                "Unable to reach GitHub Releases (offline, rate-limited, or no release yet)."
                    .to_string(),
            ),
            Err(_) => UpdateCheckState::Error(
                "curl not found; click 'Open GitHub' to check Releases in your browser."
                    .to_string(),
            ),
        }
    }
}

/// Opens a URL in the user's default browser (ShellExecuteW on Windows, xdg-open on Linux).
pub fn open_url_in_browser(url: &str) {
    platform::open_url_in_browser(url);
}

/// Queries GitHub Releases API asynchronously (WinHTTP on Windows, curl on Linux).
pub fn check_github_latest_release() -> UpdateCheckState {
    platform::check_github_latest_release()
}
