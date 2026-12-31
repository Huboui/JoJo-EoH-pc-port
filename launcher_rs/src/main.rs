// SPDX-License-Identifier: GPL-2.0-or-later
#![cfg_attr(target_os = "windows", windows_subsystem = "windows")]

mod config;
mod hw_detect;
mod logger;
mod steam_check;
mod trophies;
mod updater;

use config::{
    format_keycap_badge, get_exe_dir, get_game_executable, has_game_files,
    open_folder_in_file_manager, LauncherConfig, PlayMode,
};
use hw_detect::HardwareProfile;
use updater::{
    open_url_in_browser, UpdateCheckState, APP_VERSION, GITHUB_RELEASES_URL, GITHUB_REPO_URL,
    LOCAL_CHANGELOG,
};
use eframe::egui::{self, Color32, ColorImage, RichText, Rounding, Stroke, TextureHandle, Vec2};
use std::fs;
use std::path::PathBuf;
use std::process::Command;
use std::sync::mpsc::{self, Receiver};
use std::thread;
use trophies::TrophyEntry;

#[derive(PartialEq, Eq, Clone, Copy)]
enum Tab {
    Display,
    Controls,
    Trophies,
    General,
}

const REMAP_ACTIONS: &[(&str, &str)] = &[
    ("cross", "Cross / A Button"),
    ("circle", "Circle / B Button"),
    ("square", "Square / X Button"),
    ("triangle", "Triangle / Y Button"),
    ("l1", "L1 / Left Bumper"),
    ("r1", "R1 / Right Bumper"),
    ("l2", "L2 / Left Trigger"),
    ("r2", "R2 / Right Trigger"),
    ("l3", "L3 / Left Stick Click"),
    ("r3", "R3 / Right Stick Click"),
    ("options", "Options / Start"),
    ("touchpad", "Touchpad / Select"),
    ("pad_up", "D-Pad Up"),
    ("pad_down", "D-Pad Down"),
    ("pad_left", "D-Pad Left"),
    ("pad_right", "D-Pad Right"),
    ("axis_left_y_minus", "Left Stick Up"),
    ("axis_left_y_plus", "Left Stick Down"),
    ("axis_left_x_minus", "Left Stick Left"),
    ("axis_left_x_plus", "Left Stick Right"),
    ("axis_right_y_minus", "Right Stick Up"),
    ("axis_right_y_plus", "Right Stick Down"),
    ("axis_right_x_minus", "Right Stick Left"),
    ("axis_right_x_plus", "Right Stick Right"),
];

const DISPLAY_MODES: &[&str] = &["Windowed", "Borderless Windowed", "Exclusive Fullscreen"];
const ASPECT_RATIOS: &[&str] = &["16:9", "21:9 Ultrawide", "16:10", "4:3"];
const RESOLUTIONS: &[&str] = &[
    "720p (Low-End / 50% Scale)",
    "900p (Performance / 75% Scale)",
    "1080p (Native)",
    "1440p (2K / 133% Scale)",
    "4K (2160p / 200% Scale)",
];
const OPTI_BACKENDS: &[&str] = &["Off", "FSR 3.1 / FSR 4", "Intel XeSS", "NVIDIA DLSS"];
const OPTI_BACKENDS_ARM: &[&str] = &["Off", "FSR 3.1 / FSR 4"];
const OPTI_QUALITIES: &[&str] = &[
    "Quality (1.5x)",
    "Balanced (1.7x)",
    "Performance (2.0x)",
    "Ultra Performance (3.0x)",
];
const INPUT_DEVICES: &[&str] = &["Gamepad", "Keyboard & Mouse"];
const PROMPT_STYLES: &[&str] = &[
    "Auto",
    "PlayStation",
    "Xbox",
    "Switch",
    "Steam Deck",
    "Keyboard",
];
const GAME_LANGUAGES: &[&str] = &[
    "System Default",
    "English",
    "French",
    "Spanish",
    "Italian",
    "Japanese",
];

#[cfg(target_os = "windows")]
extern "system" {
    fn GetAsyncKeyState(vkey: i32) -> i16;
}

/// Poll Win32 virtual keys for NumPad (which egui::Key collapses with top-row digits)
/// and extra mouse side buttons (VK_XBUTTON1 / VK_XBUTTON2).
#[cfg(target_os = "windows")]
fn poll_win32_numpad_and_extra_keys() -> Option<&'static str> {
    const VKS: &[(i32, &str)] = &[
        (0x60, "kp0"),               // VK_NUMPAD0
        (0x61, "kp1"),               // VK_NUMPAD1
        (0x62, "kp2"),               // VK_NUMPAD2
        (0x63, "kp3"),               // VK_NUMPAD3
        (0x64, "kp4"),               // VK_NUMPAD4
        (0x65, "kp5"),               // VK_NUMPAD5
        (0x66, "kp6"),               // VK_NUMPAD6
        (0x67, "kp7"),               // VK_NUMPAD7
        (0x68, "kp8"),               // VK_NUMPAD8
        (0x69, "kp9"),               // VK_NUMPAD9
        (0x6A, "kpasterisk"),        // VK_MULTIPLY
        (0x6B, "kpplus"),            // VK_ADD
        (0x6D, "kpminus"),           // VK_SUBTRACT
        (0x6E, "kpperiod"),          // VK_DECIMAL
        (0x6F, "kpslash"),           // VK_DIVIDE
        (0x0C, "kp5"),               // VK_CLEAR (NumPad 5 when NumLock is OFF)
        (0x05, "sidebuttonback"),    // VK_XBUTTON1 (Mouse 4)
        (0x06, "sidebuttonforward"), // VK_XBUTTON2 (Mouse 5)
    ];
    for &(vk, name) in VKS {
        let state = unsafe { GetAsyncKeyState(vk) };
        if (state as u16 & 0x8000) != 0 {
            return Some(name);
        }
    }
    None
}

#[cfg(not(target_os = "windows"))]
fn poll_win32_numpad_and_extra_keys() -> Option<&'static str> {
    None
}

#[cfg(target_os = "windows")]
fn poll_win32_modifier_key() -> Option<&'static str> {
    const MODS: &[(i32, &str)] = &[
        (0xA0, "lshift"), // VK_LSHIFT
        (0xA1, "rshift"), // VK_RSHIFT
        (0xA2, "lctrl"),  // VK_LCONTROL
        (0xA3, "rctrl"),  // VK_RCONTROL
        (0xA4, "lalt"),   // VK_LMENU
        (0xA5, "ralt"),   // VK_RMENU
    ];
    for &(vk, name) in MODS {
        let state = unsafe { GetAsyncKeyState(vk) };
        if (state as u16 & 0x8000) != 0 {
            return Some(name);
        }
    }
    None
}

#[cfg(not(target_os = "windows"))]
fn poll_win32_modifier_key() -> Option<&'static str> {
    None
}

fn egui_key_to_binding(key: egui::Key) -> Option<&'static str> {
    use egui::Key::*;
    Some(match key {
        A => "a", B => "b", C => "c", D => "d", E => "e", F => "f", G => "g", H => "h",
        I => "i", J => "j", K => "k", L => "l", M => "m", N => "n", O => "o", P => "p",
        Q => "q", R => "r", S => "s", T => "t", U => "u", V => "v", W => "w", X => "x",
        Y => "y", Z => "z",
        Num0 => "0", Num1 => "1", Num2 => "2", Num3 => "3", Num4 => "4",
        Num5 => "5", Num6 => "6", Num7 => "7", Num8 => "8", Num9 => "9",
        Space => "space",
        Enter => "enter",
        Tab => "tab",
        Backspace => "backspace",
        Insert => "insert",
        Delete => "delete",
        Home => "home",
        End => "end",
        PageUp => "pgup",
        PageDown => "pgdown",
        ArrowUp => "up",
        ArrowDown => "down",
        ArrowLeft => "left",
        ArrowRight => "right",
        F1 => "f1", F2 => "f2", F3 => "f3", F4 => "f4", F5 => "f5", F6 => "f6",
        F7 => "f7", F8 => "f8", F9 => "f9", F10 => "f10", F11 => "f11", F12 => "f12",
        Comma => "comma",
        Period => "period",
        Semicolon => "semicolon",
        Colon => "colon",
        Slash => "slash",
        Backslash => "backslash",
        Minus => "minus",
        Plus => "plus",
        Equals => "equals",
        OpenBracket => "lbracket",
        CloseBracket => "rbracket",
        Backtick => "grave",
        Quote => "apostrophe",
        _ => return None,
    })
}

struct TrophyUiItem {
    name: String,
    detail: String,
    grade: String,
    unlocked: bool,
    timestamp: u64,
    texture: Option<TextureHandle>,
}

struct LauncherApp {
    base_dir: PathBuf,
    cfg: LauncherConfig,
    hw: HardwareProfile,
    has_game_data: bool,
    active_tab: Tab,
    bg_texture: Option<TextureHandle>,
    remapping_action: Option<String>,
    remap_skip_frames: u8,
    trophies_started: bool,
    trophies_rx: Option<Receiver<Vec<TrophyEntry>>>,
    trophies: Vec<TrophyUiItem>,
    status_msg: String,
    update_state: UpdateCheckState,
    update_rx: Option<Receiver<UpdateCheckState>>,
    show_changelog_modal: bool,
    show_updater_modal: bool,
}

impl LauncherApp {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        let base_dir = get_exe_dir();
        let hw = hw_detect::detect_hardware();
        let (cfg, preset_applied) = LauncherConfig::load_with_hw(&base_dir, hw.is_arm_or_adreno());
        if preset_applied {
            cfg.update_optiscaler_ini(&base_dir, true);
        }

        // Apply JoJo Dark & Gold theme
        let mut visuals = egui::Visuals::dark();
        visuals.panel_fill = Color32::from_rgba_unmultiplied(18, 12, 32, 215);
        visuals.window_fill = Color32::from_rgba_unmultiplied(20, 13, 36, 235);
        visuals.widgets.noninteractive.bg_fill = Color32::from_rgba_unmultiplied(30, 20, 50, 200);
        visuals.widgets.inactive.bg_fill = Color32::from_rgba_unmultiplied(46, 30, 74, 215);
        visuals.widgets.hovered.bg_fill = Color32::from_rgb(218, 162, 52);
        visuals.widgets.active.bg_fill = Color32::from_rgb(245, 196, 72);
        visuals.selection.bg_fill = Color32::from_rgb(218, 162, 52);
        visuals.selection.stroke = Stroke::new(1.0_f32, Color32::from_rgb(255, 224, 120));
        cc.egui_ctx.set_visuals(visuals);

        // Load launcher_bg.png wallpaper quickly (single decode, cached on GPU)
        let mut bg_texture = None;
        for name in ["launcher_bg.png", "launcher_bg.jpg"] {
            let path = base_dir.join(name);
            if let Ok(bytes) = fs::read(&path) {
                if let Ok(img) = image::load_from_memory(&bytes) {
                    let rgba = img.to_rgba8();
                    let size = [rgba.width() as usize, rgba.height() as usize];
                    let color_img = ColorImage::from_rgba_unmultiplied(size, rgba.as_raw());
                    bg_texture = Some(cc.egui_ctx.load_texture(
                        "launcher_bg",
                        color_img,
                        egui::TextureOptions::LINEAR,
                    ));
                    break;
                }
            }
        }

        logger::init(&base_dir);
        logger::info(&format!(
            "Launcher v{APP_VERSION} started (os={}, arch={}, arm64_host={}, adreno_gpu={}, gpu='{}')",
            std::env::consts::OS,
            std::env::consts::ARCH,
            hw.is_arm64_host,
            hw.is_adreno_gpu,
            hw.gpu_name
        ));
        if preset_applied {
            logger::info("Applied ARM64 / Adreno Safe Preset (720p + FSR 3.1).");
        }

        let status_msg = if preset_applied {
            "ARM64 / Adreno Safe Preset applied (720p + FSR 3.1).".to_string()
        } else if hw.is_arm_or_adreno() {
            "Ready (ARM64 / Adreno Safe Mode active)".to_string()
        } else {
            "Ready".to_string()
        };

        let has_game_data = has_game_files(&base_dir);

        // ZERO Steam checks at startup! Opens instantly even with Steam closed.
        Self {
            base_dir,
            cfg,
            hw,
            has_game_data,
            active_tab: Tab::Display,
            bg_texture,
            remapping_action: None,
            remap_skip_frames: 0,
            trophies_started: false,
            trophies_rx: None,
            trophies: Vec::new(),
            status_msg,
            update_state: UpdateCheckState::Idle,
            update_rx: None,
            show_changelog_modal: false,
            show_updater_modal: false,
        }
    }

    fn trigger_update_check(&mut self) {
        if matches!(self.update_state, UpdateCheckState::Checking) {
            return;
        }
        self.update_state = UpdateCheckState::Checking;
        let (tx, rx) = mpsc::channel();
        self.update_rx = Some(rx);
        thread::spawn(move || {
            let result = updater::check_github_latest_release();
            let _ = tx.send(result);
        });
    }

    fn save_all(&self) {
        self.cfg.save(&self.base_dir);
        self.cfg
            .update_optiscaler_ini(&self.base_dir, self.hw.is_arm_or_adreno());
    }

    fn start_trophy_loader(&mut self) {
        if self.trophies_started {
            return;
        }
        self.trophies_started = true;
        let (tx, rx) = mpsc::channel();
        self.trophies_rx = Some(rx);
        thread::spawn(move || {
            let items = trophies::load_trophies_blocking();
            let _ = tx.send(items);
        });
    }

    fn launch_game(&mut self, ctx: &egui::Context) {
        self.save_all();

        let mode_flag = match self.cfg.general.play_mode {
            PlayMode::Offline => "--offline",
            PlayMode::Online => {
                // Check Steam ONLY when launching in Online Mode!
                if !steam_check::verify_steam_running_for_online(&self.base_dir) {
                    steam_check::show_error_box(
                        "JoJo EoH - Steam Required",
                        "Steam must be running in the background to launch in Online Mode. Please open Steam or switch to Offline Mode.",
                    );
                    logger::error("Online launch blocked: Steam is not running.");
                    self.status_msg = "Online launch blocked: Steam is not running.".to_string();
                    return;
                }
                "--online"
            }
        };

        self.has_game_data = has_game_files(&self.base_dir);

        let Some(game_exe) = get_game_executable(&self.base_dir) else {
            #[cfg(target_os = "windows")]
            let msg = "Could not find EoH_Game.exe next to EoH_Launcher.exe.";
            #[cfg(not(target_os = "windows"))]
            let msg = "Could not find EoH_Game next to EoH_Launcher.";
            logger::error(&format!("Executable missing next to launcher: {msg}"));
            steam_check::show_error_box("JoJo EoH - Executable Missing", msg);
            return;
        };

        logger::info(&format!(
            "Spawning {} with args [--boot-direct, {}]",
            game_exe
                .file_name()
                .map(|n| n.to_string_lossy().into_owned())
                .unwrap_or_else(|| "EoH_Game".to_string()),
            mode_flag
        ));

        let spawn_res = Command::new(&game_exe)
            .current_dir(&self.base_dir)
            .args(["--boot-direct", mode_flag])
            .spawn();

        match spawn_res {
            Ok(child) => {
                logger::info(&format!("Game process started (pid={}).", child.id()));
                self.status_msg = format!(
                    "Launched ({})",
                    if self.cfg.general.play_mode == PlayMode::Online {
                        "Online P2P"
                    } else {
                        "Offline"
                    }
                );
                if self.cfg.general.close_launcher_on_launch {
                    ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                }
            }
            Err(e) => {
                logger::error(&format!("Failed to start game executable: {e}"));
                steam_check::show_error_box(
                    "JoJo EoH - Launch Failed",
                    &format!("Failed to start {}: {e}", game_exe.display()),
                );
            }
        }
    }
}

impl eframe::App for LauncherApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        // Poll async update checker results
        if let Some(rx) = &self.update_rx {
            if let Ok(state) = rx.try_recv() {
                match &state {
                    UpdateCheckState::UpdateAvailable(info) => {
                        self.status_msg = format!("Update available: {}", info.tag_name);
                    }
                    UpdateCheckState::UpToDate(_) => {
                        self.status_msg = format!("Up to date (v{APP_VERSION})");
                    }
                    _ => {}
                }
                self.update_state = state;
                self.update_rx = None;
            } else {
                ctx.request_repaint_after(std::time::Duration::from_millis(80));
            }
        }

        // Poll async trophy loader results
        if let Some(rx) = &self.trophies_rx {
            if let Ok(loaded) = rx.try_recv() {
                self.trophies = loaded
                    .into_iter()
                    .map(|t| {
                        let texture = t.icon_rgba.map(|(w, h, rgba)| {
                            ctx.load_texture(
                                format!("trophy_{}", t.id),
                                ColorImage::from_rgba_unmultiplied([w, h], &rgba),
                                egui::TextureOptions::LINEAR,
                            )
                        });
                        TrophyUiItem {
                            name: t.name,
                            detail: t.detail,
                            grade: t.grade,
                            unlocked: t.unlocked,
                            timestamp: t.timestamp,
                            texture,
                        }
                    })
                    .collect();
                self.trophies_rx = None;
            } else {
                ctx.request_repaint_after(std::time::Duration::from_millis(50));
            }
        }

        // Decrement remap skip counter (capture runs inside the dedicated remap modal)
        if self.remap_skip_frames > 0 {
            self.remap_skip_frames -= 1;
            ctx.request_repaint();
        }

        // Paint full-window background wallpaper
        let screen_rect = ctx.screen_rect();
        if let Some(bg) = &self.bg_texture {
            let painter = ctx.layer_painter(egui::LayerId::background());
            painter.image(
                bg.id(),
                screen_rect,
                egui::Rect::from_min_max(egui::pos2(0.0, 0.0), egui::pos2(1.0, 1.0)),
                Color32::WHITE,
            );
            painter.rect_filled(
                screen_rect,
                0.0,
                Color32::from_rgba_unmultiplied(12, 8, 22, 185),
            );
        }

        let gold = Color32::from_rgb(245, 196, 72);
        let muted = Color32::from_rgb(185, 182, 200);

        egui::CentralPanel::default()
            .frame(egui::Frame::none().inner_margin(egui::Margin::same(16.0)))
            .show(ctx, |ui| {
                // Header + Compact Utility Icon Bar (Version, GitHub, Update Log, Update Checker)
                ui.horizontal(|ui| {
                    ui.vertical(|ui| {
                        ui.label(
                            RichText::new("JOJO'S BIZARRE ADVENTURE: EYES OF HEAVEN")
                                .size(21.0)
                                .strong()
                                .color(gold),
                        );
                        ui.label(
                            RichText::new("Standalone PC Launcher  |  Zero-Stall Startup  |  Steam Input & Custom Keycaps")
                                .size(12.0)
                                .color(muted),
                        );
                    });

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.spacing_mut().item_spacing.x = 6.0;

                        // 1. Update Checker small icon button
                        let has_update = matches!(self.update_state, UpdateCheckState::UpdateAvailable(_));
                        let is_checking = matches!(self.update_state, UpdateCheckState::Checking);
                        let upd_tip = match &self.update_state {
                            UpdateCheckState::UpdateAvailable(r) => {
                                format!("Update available: {} (Click to view)", r.tag_name)
                            }
                            UpdateCheckState::UpToDate(r) => {
                                format!("Up to date ({}) - Click to re-check", r.tag_name)
                            }
                            UpdateCheckState::Checking => "Checking GitHub Releases...".to_string(),
                            _ => "Check for Updates (GitHub Releases)".to_string(),
                        };
                        if draw_small_icon_btn(ui, "upd_btn", &upd_tip, has_update, |painter, rect, fg| {
                            let c = rect.center();
                            let r = rect.width() * 0.27;
                            let stroke = Stroke::new(2.0_f32, fg);
                            // Circular arc (3/4 loop)
                            let mut pts = Vec::with_capacity(14);
                            for step in 0..=12 {
                                let ang = -std::f32::consts::FRAC_PI_2
                                    + (step as f32 / 12.0) * std::f32::consts::PI * 1.55;
                                pts.push(egui::pos2(c.x + r * ang.cos(), c.y + r * ang.sin()));
                            }
                            painter.add(egui::Shape::line(pts, stroke));
                            // Arrowhead at top-right of loop
                            let tip = egui::pos2(c.x + r * 0.15, c.y - r);
                            painter.line_segment([tip, egui::pos2(tip.x - 4.5, tip.y - 2.5)], stroke);
                            painter.line_segment([tip, egui::pos2(tip.x - 3.5, tip.y + 4.0)], stroke);
                            if is_checking {
                                painter.circle_filled(c, 2.2, gold);
                            }
                        }) {
                            self.show_updater_modal = true;
                            self.trigger_update_check();
                        }

                        // 2. Update Log / Changelog small icon button
                        if draw_small_icon_btn(ui, "log_btn", "Update Log / Changelog", false, |painter, rect, fg| {
                            let stroke = Stroke::new(1.8_f32, fg);
                            let doc = rect.shrink2(Vec2::new(8.5, 6.5));
                            painter.rect_stroke(doc, Rounding::same(2.0), stroke);
                            let y1 = doc.top() + doc.height() * 0.30;
                            let y2 = doc.top() + doc.height() * 0.54;
                            let y3 = doc.top() + doc.height() * 0.78;
                            painter.line_segment([egui::pos2(doc.left() + 3.0, y1), egui::pos2(doc.right() - 3.0, y1)], stroke);
                            painter.line_segment([egui::pos2(doc.left() + 3.0, y2), egui::pos2(doc.right() - 3.0, y2)], stroke);
                            painter.line_segment([egui::pos2(doc.left() + 3.0, y3), egui::pos2(doc.right() - 5.5, y3)], stroke);
                        }) {
                            self.show_changelog_modal = !self.show_changelog_modal;
                        }

                        // 2b. Open Portable Logs Folder icon button
                        if draw_small_icon_btn(ui, "logs_dir_btn", "Open Logs Folder (./logs)", false, |painter, rect, fg| {
                            let stroke = Stroke::new(1.7_f32, fg);
                            // Crisp folder outline
                            let l = rect.left() + 6.5;
                            let r = rect.right() - 6.5;
                            let t = rect.top() + 8.0;
                            let b = rect.bottom() - 7.5;
                            let tab_r = l + (r - l) * 0.42;
                            let tab_y = t + 3.0;
                            painter.add(egui::Shape::closed_line(
                                vec![
                                    egui::pos2(l, b),
                                    egui::pos2(l, t),
                                    egui::pos2(tab_r, t),
                                    egui::pos2(tab_r + 2.5, tab_y),
                                    egui::pos2(r, tab_y),
                                    egui::pos2(r, b),
                                ],
                                stroke,
                            ));
                        }) {
                            let dir = logger::logs_dir(&self.base_dir);
                            let _ = fs::create_dir_all(&dir);
                            open_folder_in_file_manager(&dir);
                            self.status_msg = "Opened portable logs/ folder.".to_string();
                        }

                        // 3. GitHub small icon button (opens GitHub repo in browser)
                        if draw_small_icon_btn(ui, "gh_btn", "Open GitHub Repository (Huboui/JoJo-EoH-pc-port)", false, |painter, rect, fg| {
                            let c = rect.center();
                            let r = rect.width() * 0.25;
                            // Crisp stylized Octocat head + ears silhouette
                            let head_c = egui::pos2(c.x, c.y + 1.0);
                            painter.circle_filled(head_c, r, fg);
                            // Left & right cat ears
                            painter.add(egui::Shape::convex_polygon(
                                vec![
                                    egui::pos2(head_c.x - r * 0.85, head_c.y - r * 0.35),
                                    egui::pos2(head_c.x - r * 0.78, head_c.y - r * 1.18),
                                    egui::pos2(head_c.x - r * 0.15, head_c.y - r * 0.82),
                                ],
                                fg,
                                Stroke::NONE,
                            ));
                            painter.add(egui::Shape::convex_polygon(
                                vec![
                                    egui::pos2(head_c.x + r * 0.85, head_c.y - r * 0.35),
                                    egui::pos2(head_c.x + r * 0.78, head_c.y - r * 1.18),
                                    egui::pos2(head_c.x + r * 0.15, head_c.y - r * 0.82),
                                ],
                                fg,
                                Stroke::NONE,
                            ));
                            // Dark visor cutout + tiny eyes for clear GitHub mark
                            let dark = Color32::from_rgb(24, 16, 44);
                            painter.rect_filled(
                                egui::Rect::from_center_size(
                                    egui::pos2(head_c.x, head_c.y + 0.5),
                                    Vec2::new(r * 1.25, r * 0.72),
                                ),
                                Rounding::same(r * 0.36),
                                dark,
                            );
                            painter.circle_filled(egui::pos2(head_c.x - r * 0.30, head_c.y + 0.5), 1.3, fg);
                            painter.circle_filled(egui::pos2(head_c.x + r * 0.30, head_c.y + 0.5), 1.3, fg);
                        }) {
                            open_url_in_browser(GITHUB_REPO_URL);
                            self.status_msg = "Opened GitHub repository in browser.".to_string();
                        }

                        // 4. Compact Version pill (clicking opens Update Log)
                        let ver_btn = egui::Button::new(
                            RichText::new(format!("v{APP_VERSION}"))
                                .size(11.5)
                                .strong()
                                .color(gold),
                        )
                        .fill(Color32::from_rgba_unmultiplied(34, 22, 58, 225))
                        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(138, 102, 42)))
                        .rounding(Rounding::same(6.0))
                        .min_size(Vec2::new(54.0, 30.0));
                        if ui
                            .add(ver_btn)
                            .on_hover_text(format!("JoJo EoH PC Port v{APP_VERSION} - Click for Update Log"))
                            .clicked()
                        {
                            self.show_changelog_modal = !self.show_changelog_modal;
                        }
                    });
                });

                ui.add_space(10.0);

                // Play Mode Selector Strip (Always visible!)
                egui::Frame::none()
                    .fill(Color32::from_rgba_unmultiplied(24, 16, 44, 220))
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(110, 74, 160)))
                    .rounding(Rounding::same(6.0))
                    .inner_margin(egui::Margin::symmetric(12.0, 8.0))
                    .show(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new("PLAY MODE:").strong().color(gold));
                            let changed_off = ui
                                .radio_value(
                                    &mut self.cfg.general.play_mode,
                                    PlayMode::Offline,
                                    RichText::new("Offline Mode (No Steam Needed)").strong(),
                                )
                                .changed();
                            ui.add_space(12.0);
                            let changed_on = ui
                                .radio_value(
                                    &mut self.cfg.general.play_mode,
                                    PlayMode::Online,
                                    RichText::new("Online Mode (Steam P2P)").strong(),
                                )
                                .changed();
                            if changed_off || changed_on {
                                self.save_all();
                            }
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                let hint = match self.cfg.general.play_mode {
                                    PlayMode::Offline => "Story, Free Battle & Local (Steam skipped)",
                                    PlayMode::Online => "Requires Steam open on Play (SDR P2P)",
                                };
                                ui.label(RichText::new(hint).size(11.5).color(muted));
                            });
                        });
                    });

                ui.add_space(10.0);

                // Non-intrusive Missing Game Files banner when no game_data/CUSA*/eboot.bin is detected
                if !self.has_game_data {
                    egui::Frame::none()
                        .fill(Color32::from_rgba_unmultiplied(92, 54, 18, 225))
                        .stroke(Stroke::new(1.0_f32, gold))
                        .rounding(Rounding::same(6.0))
                        .inner_margin(egui::Margin::symmetric(12.0, 8.0))
                        .show(ui, |ui| {
                            ui.horizontal(|ui| {
                                ui.vertical(|ui| {
                                    ui.label(
                                        RichText::new("Game Files Not Found (game_data/CUSA*/eboot.bin)")
                                            .strong()
                                            .color(gold),
                                    );
                                    ui.label(
                                        RichText::new(
                                            "Copy your PS4 Eyes of Heaven dump into game_data/CUSA04909/ (or your region's CUSA folder) to play.",
                                        )
                                        .size(11.5)
                                        .color(Color32::WHITE),
                                    );
                                });
                                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                    if ui.button("Re-check").clicked() {
                                        self.has_game_data = has_game_files(&self.base_dir);
                                        self.status_msg = if self.has_game_data {
                                            "Game files detected!".to_string()
                                        } else {
                                            "Still no game_data/CUSA*/eboot.bin found.".to_string()
                                        };
                                    }
                                    let open_btn = egui::Button::new(
                                        RichText::new("Open game_data Folder")
                                            .strong()
                                            .color(Color32::from_rgb(20, 12, 32)),
                                    )
                                    .fill(gold);
                                    if ui.add(open_btn).clicked() {
                                        let target = self.base_dir.join("game_data").join("CUSA04909");
                                        let _ = fs::create_dir_all(&target);
                                        open_folder_in_file_manager(&target);
                                        self.status_msg = "Opened game_data/CUSA04909/ folder.".to_string();
                                        self.has_game_data = has_game_files(&self.base_dir);
                                    }
                                });
                            });
                        });
                    ui.add_space(8.0);
                }

                // Navigation Tabs (Pure ASCII labels - zero missing glyph question marks!)
                ui.horizontal(|ui| {
                    for (tab, label) in [
                        (Tab::Display, "Display & Graphics"),
                        (Tab::Controls, "Controls & Keybindings"),
                        (Tab::Trophies, "Trophies"),
                        (Tab::General, "General & Mode"),
                    ] {
                        let selected = self.active_tab == tab;
                        let btn = egui::Button::new(
                            RichText::new(label)
                                .strong()
                                .color(if selected { Color32::from_rgb(20, 12, 32) } else { Color32::WHITE }),
                        )
                        .fill(if selected {
                            gold
                        } else {
                            Color32::from_rgba_unmultiplied(40, 26, 64, 225)
                        })
                        .min_size(Vec2::new(160.0, 34.0));
                        if ui.add(btn).clicked() {
                            self.active_tab = tab;
                            if tab == Tab::Trophies {
                                self.start_trophy_loader();
                            }
                        }
                    }
                });

                ui.add_space(8.0);

                // Main Content Panel
                let footer_h = 62.0;
                egui::Frame::none()
                    .fill(Color32::from_rgba_unmultiplied(20, 13, 36, 220))
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(84, 54, 126)))
                    .rounding(Rounding::same(8.0))
                    .inner_margin(egui::Margin::same(14.0))
                    .show(ui, |ui| {
                        let avail_h = (ui.available_height() - footer_h).max(200.0);
                        egui::ScrollArea::vertical()
                            .max_height(avail_h)
                            .auto_shrink([false, false])
                            .show(ui, |ui| match self.active_tab {
                                Tab::Display => self.draw_display_tab(ui, gold, muted),
                                Tab::Controls => self.draw_controls_tab(ui, gold, muted),
                                Tab::Trophies => self.draw_trophies_tab(ui, gold, muted),
                                Tab::General => self.draw_general_tab(ui, gold, muted),
                            });
                    });

                ui.add_space(10.0);

                // Footer Bar
                ui.horizontal(|ui| {
                    let play_label = match self.cfg.general.play_mode {
                        PlayMode::Offline => "PLAY (OFFLINE)",
                        PlayMode::Online => "PLAY (ONLINE P2P)",
                    };
                    let play_btn = egui::Button::new(
                        RichText::new(play_label)
                            .size(16.0)
                            .strong()
                            .color(Color32::from_rgb(22, 12, 34)),
                    )
                    .fill(gold)
                    .min_size(Vec2::new(230.0, 44.0));
                    if ui.add(play_btn).clicked() {
                        self.launch_game(ctx);
                    }

                    ui.add_space(12.0);
                    ui.label(RichText::new(&self.status_msg).color(muted));

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if ui
                            .add(egui::Button::new(RichText::new("Exit").strong()).min_size(Vec2::new(110.0, 44.0)))
                            .clicked()
                        {
                            self.save_all();
                            ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                        }
                    });
                });
            });

        // Floating Modals: Key/Mouse Rebind Capture, Update Log & Update Checker
        self.draw_remap_modal(ctx, gold, muted);
        self.draw_modals(ctx, gold, muted);
    }
}

fn draw_small_icon_btn(
    ui: &mut egui::Ui,
    id: &str,
    tooltip: &str,
    badge_dot: bool,
    draw_icon: impl FnOnce(&egui::Painter, egui::Rect, Color32),
) -> bool {
    let size = Vec2::splat(30.0);
    let (rect, resp) = ui.allocate_exact_size(size, egui::Sense::click());
    let hovered = resp.hovered();
    let bg = if hovered {
        Color32::from_rgb(218, 162, 52)
    } else {
        Color32::from_rgba_unmultiplied(38, 24, 62, 230)
    };
    let border = if hovered {
        Color32::from_rgb(255, 224, 120)
    } else {
        Color32::from_rgb(112, 78, 162)
    };
    let fg = if hovered {
        Color32::from_rgb(20, 12, 32)
    } else {
        Color32::from_rgb(240, 236, 250)
    };
    let painter = ui.painter();
    painter.rect_filled(rect, Rounding::same(6.0), bg);
    painter.rect_stroke(rect, Rounding::same(6.0), Stroke::new(1.0_f32, border));
    draw_icon(painter, rect, fg);
    if badge_dot {
        painter.circle_filled(
            egui::pos2(rect.right() - 5.0, rect.top() + 5.0),
            3.5,
            Color32::from_rgb(80, 235, 115),
        );
    }
    let _ = id;
    resp.on_hover_text(tooltip).clicked()
}

impl LauncherApp {
    fn draw_display_tab(&mut self, ui: &mut egui::Ui, gold: Color32, muted: Color32) {
        ui.label(RichText::new("DISPLAY & GRAPHICS").size(15.0).strong().color(gold));
        ui.label(RichText::new("Configure display mode, internal resolution scaler, and OptiScaler upscaling.").color(muted));
        if self.hw.is_arm_or_adreno() {
            ui.add_space(6.0);
            egui::Frame::none()
                .fill(Color32::from_rgba_unmultiplied(92, 66, 18, 220))
                .stroke(Stroke::new(1.0_f32, gold))
                .rounding(Rounding::same(5.0))
                .inner_margin(egui::Margin::symmetric(10.0, 6.0))
                .show(ui, |ui| {
                    let host_txt = if self.hw.is_arm64_host {
                        "Windows on ARM64 (Prism)"
                    } else {
                        "x86_64"
                    };
                    let gpu_txt = if self.hw.gpu_name.is_empty() {
                        "Qualcomm Adreno"
                    } else {
                        &self.hw.gpu_name
                    };
                    ui.label(
                        RichText::new(format!(
                            "ARM / Adreno Safe Preset Active  |  Host: {host_txt}  |  GPU: {gpu_txt}\n\
                             Recommended: 720p/900p + FSR 3.1 (built-in Vulkan FSR fallback ready). DLSS and XeSS are hidden on Adreno."
                        ))
                        .size(11.5)
                        .color(Color32::WHITE),
                    );
                });
        }
        ui.add_space(10.0);

        let mut changed = false;
        egui::Grid::new("display_grid")
            .num_columns(2)
            .spacing([24.0, 10.0])
            .show(ui, |ui| {
                ui.label("Display Mode:");
                egui::ComboBox::from_id_salt("display_mode")
                    .width(280.0)
                    .selected_text(&self.cfg.display.display_mode)
                    .show_ui(ui, |ui| {
                        for m in DISPLAY_MODES {
                            changed |= ui.selectable_value(&mut self.cfg.display.display_mode, m.to_string(), *m).changed();
                        }
                    });
                ui.end_row();

                ui.label("Aspect Ratio:");
                egui::ComboBox::from_id_salt("aspect_ratio")
                    .width(280.0)
                    .selected_text(&self.cfg.display.aspect_ratio)
                    .show_ui(ui, |ui| {
                        for a in ASPECT_RATIOS {
                            changed |= ui.selectable_value(&mut self.cfg.display.aspect_ratio, a.to_string(), *a).changed();
                        }
                    });
                ui.end_row();

                ui.label("Render Resolution:");
                egui::ComboBox::from_id_salt("render_resolution")
                    .width(280.0)
                    .selected_text(&self.cfg.display.render_resolution)
                    .show_ui(ui, |ui| {
                        for r in RESOLUTIONS {
                            changed |= ui.selectable_value(&mut self.cfg.display.render_resolution, r.to_string(), *r).changed();
                        }
                    });
                ui.end_row();

                ui.label("OptiScaler Backend:");
                let allowed_backends = if self.hw.is_arm_or_adreno() {
                    OPTI_BACKENDS_ARM
                } else {
                    OPTI_BACKENDS
                };
                let selected_backend_label = if self.hw.is_arm_or_adreno()
                    && self.cfg.optiscaler.backend == "Off"
                {
                    "Off (Built-in Vulkan FSR)"
                } else {
                    self.cfg.optiscaler.backend.as_str()
                };
                egui::ComboBox::from_id_salt("opti_backend")
                    .width(280.0)
                    .selected_text(selected_backend_label)
                    .show_ui(ui, |ui| {
                        for b in allowed_backends {
                            let label = if self.hw.is_arm_or_adreno() && *b == "Off" {
                                "Off (Built-in Vulkan FSR)"
                            } else {
                                *b
                            };
                            changed |= ui.selectable_value(&mut self.cfg.optiscaler.backend, b.to_string(), label).changed();
                        }
                    });
                ui.end_row();

                ui.label("OptiScaler Quality:");
                egui::ComboBox::from_id_salt("opti_quality")
                    .width(280.0)
                    .selected_text(&self.cfg.optiscaler.quality)
                    .show_ui(ui, |ui| {
                        for q in OPTI_QUALITIES {
                            changed |= ui.selectable_value(&mut self.cfg.optiscaler.quality, q.to_string(), *q).changed();
                        }
                    });
                ui.end_row();
            });

        ui.add_space(12.0);
        ui.separator();
        ui.add_space(8.0);
        ui.label(RichText::new("PERFORMANCE, PATCHES & MODS").strong().color(gold));

        changed |= ui.checkbox(&mut self.cfg.display.fsr_enabled, "Enable built-in AMD FSR 1.0 upscaling").changed();
        changed |= ui.checkbox(&mut self.cfg.display.rcas_enabled, "Enable RCAS sharpening pass").changed();
        changed |= ui.checkbox(&mut self.cfg.display.disk_pipeline_cache, "Enable Async Vulkan disk pipeline caching").changed();
        changed |= ui.checkbox(&mut self.cfg.display.high_cpu_priority, "High CPU process scheduling priority").changed();

        ui.add_space(4.0);
        changed |= ui
            .checkbox(
                &mut self.cfg.display.enable_60fps,
                "Enable 60 FPS Mode (Offline Only)",
            )
            .on_hover_text(
                "Offline only; PC must hold 60 FPS or gameplay slows down. Online matches auto-sync to 30 FPS.",
            )
            .changed();
        ui.label(
            RichText::new("    Offline only; PC must hold 60 FPS or gameplay slows down. Online matches auto-sync to 30 FPS.")
                .size(11.0)
                .color(muted),
        );

        changed |= ui
            .checkbox(
                &mut self.cfg.display.enable_custom_textures,
                "Enable Custom Texture Packs (loads from custom_textures/)",
            )
            .on_hover_text(
                "Automatically loads custom PNG/DDS texture replacements from the custom_textures/ folder.",
            )
            .changed();

        if changed {
            self.save_all();
        }
    }

    fn draw_controls_tab(&mut self, ui: &mut egui::Ui, gold: Color32, muted: Color32) {
        ui.label(RichText::new("CONTROLS & DYNAMIC BUTTON PROMPTS").size(15.0).strong().color(gold));
        ui.label(RichText::new("In-game icons match your Steam Input controller (or SDL3 offline) or your exact custom keycaps below.").color(muted));
        ui.add_space(8.0);

        let mut changed = false;
        egui::Grid::new("controls_hdr")
            .num_columns(2)
            .spacing([24.0, 8.0])
            .show(ui, |ui| {
                ui.label("Active Input Device:");
                let mut dev_changed = false;
                egui::ComboBox::from_id_salt("active_dev")
                    .width(260.0)
                    .selected_text(&self.cfg.controls.active_input_device)
                    .show_ui(ui, |ui| {
                        for d in INPUT_DEVICES {
                            if ui
                                .selectable_value(&mut self.cfg.controls.active_input_device, d.to_string(), *d)
                                .changed()
                            {
                                dev_changed = true;
                                changed = true;
                            }
                        }
                    });
                if dev_changed {
                    if self.cfg.controls.active_input_device.contains("Keyboard") {
                        self.cfg.controls.prompt_style = "Keyboard".to_string();
                    } else if self.cfg.controls.prompt_style == "Keyboard" {
                        self.cfg.controls.prompt_style = "Auto".to_string();
                    }
                }
                ui.end_row();

                ui.label("Button Prompt Style:");
                egui::ComboBox::from_id_salt("prompt_style")
                    .width(260.0)
                    .selected_text(&self.cfg.controls.prompt_style)
                    .show_ui(ui, |ui| {
                        for p in PROMPT_STYLES {
                            changed |= ui
                                .selectable_value(&mut self.cfg.controls.prompt_style, p.to_string(), *p)
                                .changed();
                        }
                    });
                ui.end_row();
            });

        ui.add_space(10.0);
        ui.separator();
        ui.add_space(6.0);

        // Mouse Camera (Mouse -> Right Stick) section
        ui.label(RichText::new("MOUSE CAMERA (MOUSE -> RIGHT STICK)").strong().color(gold));
        changed |= ui
            .checkbox(
                &mut self.cfg.controls.enable_mouse_camera,
                "Enable Mouse Camera (Move mouse to rotate in-game camera)",
            )
            .changed();
        ui.horizontal(|ui| {
            ui.label("Mouse Camera Sensitivity:");
            changed |= ui
                .add_enabled(
                    self.cfg.controls.enable_mouse_camera,
                    egui::Slider::new(&mut self.cfg.controls.mouse_sensitivity, 0.2..=3.0)
                        .step_by(0.05)
                        .fixed_decimals(2),
                )
                .changed();
        });
        ui.label(
            RichText::new(
                "In-game: Mouse Camera auto-locks the cursor when enabled. Press F7 anytime to toggle cursor lock/unlock.",
            )
            .size(11.5)
            .color(muted),
        );

        if changed {
            self.save_all();
        }

        ui.add_space(10.0);
        ui.separator();
        ui.add_space(6.0);

        ui.label(
            RichText::new(
                "KEYBOARD, NUMPAD & MOUSE BUTTON BINDINGS  (Supports LMB, RMB, MMB, M4, M5, Mouse Wheel & NumPad 0-9 / + - * / .)",
            )
            .size(11.5)
            .color(muted),
        );
        ui.add_space(4.0);

        egui::Grid::new("keybind_table")
            .striped(true)
            .num_columns(3)
            .min_col_width(140.0)
            .spacing([18.0, 6.0])
            .show(ui, |ui| {
                ui.label(RichText::new("PS4 Action").strong().color(gold));
                ui.label(RichText::new("Bound Keycap").strong().color(gold));
                ui.label(RichText::new("Action").strong().color(gold));
                ui.end_row();

                for (key, label) in REMAP_ACTIONS {
                    ui.label(*label);
                    let cur = self
                        .cfg
                        .controls
                        .keybindings
                        .get(*key)
                        .map(|s| s.as_str())
                        .unwrap_or("?");
                    let badge = format!("[{}]", format_keycap_badge(cur));
                    ui.label(RichText::new(badge).strong().color(gold));
                    let is_active = self.remapping_action.as_deref() == Some(*key);
                    let btn_txt = if is_active { "Listening..." } else { "Change" };
                    if ui.button(btn_txt).clicked() {
                        self.remapping_action = Some((*key).to_string());
                        self.remap_skip_frames = 3;
                    }
                    ui.end_row();
                }
            });

        ui.add_space(10.0);
        if ui.button("Reset All Keybindings to Defaults").clicked() {
            self.cfg.controls.keybindings = config::default_keybindings();
            self.remapping_action = None;
            self.save_all();
        }
    }

    fn draw_remap_modal(&mut self, ctx: &egui::Context, gold: Color32, muted: Color32) {
        let Some(action) = self.remapping_action.clone() else {
            return;
        };
        // Keep polling at ~60Hz while modal is open so Win32 NumPad / Mouse4 / Mouse5 are detected immediately
        ctx.request_repaint_after(std::time::Duration::from_millis(16));

        let action_label = REMAP_ACTIONS
            .iter()
            .find(|(k, _)| *k == action.as_str())
            .map(|(_, l)| (*l).to_string())
            .unwrap_or_else(|| action.clone());

        let mut captured: Option<String> = None;
        let mut cancelled = false;

        // Dim backdrop to prevent accidental clicks on underlying Controls tab buttons
        let screen = ctx.screen_rect();
        egui::Area::new(egui::Id::new("remap_backdrop"))
            .fixed_pos(screen.min)
            .order(egui::Order::Middle)
            .interactable(true)
            .show(ctx, |ui| {
                ui.allocate_response(screen.size(), egui::Sense::click());
                ui.painter().rect_filled(
                    screen,
                    0.0,
                    Color32::from_rgba_unmultiplied(8, 5, 16, 175),
                );
            });

        let mut capture_pad_rect = egui::Rect::NOTHING;
        egui::Window::new("Rebind Control")
            .collapsible(false)
            .resizable(false)
            .order(egui::Order::Foreground)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .default_width(440.0)
            .show(ctx, |ui| {
                ui.vertical_centered(|ui| {
                    ui.label(
                        RichText::new(format!("Binding: {action_label}"))
                            .size(16.0)
                            .strong()
                            .color(gold),
                    );
                    ui.add_space(6.0);

                    // Dedicated Mouse/Key Capture Pad (clicking LMB/RMB/MMB/M4/M5 inside binds it cleanly)
                    let pad_size = Vec2::new(400.0, 74.0);
                    let (rect, _resp) = ui.allocate_exact_size(pad_size, egui::Sense::click());
                    capture_pad_rect = rect;
                    let p = ui.painter();
                    p.rect_filled(
                        rect,
                        Rounding::same(8.0),
                        Color32::from_rgba_unmultiplied(64, 42, 102, 235),
                    );
                    p.rect_stroke(rect, Rounding::same(8.0), Stroke::new(2.0_f32, gold));
                    p.text(
                        egui::pos2(rect.center().x, rect.center().y - 11.0),
                        egui::Align2::CENTER_CENTER,
                        "Press ANY Keyboard / NumPad Key",
                        egui::FontId::proportional(14.5),
                        Color32::WHITE,
                    );
                    p.text(
                        egui::pos2(rect.center().x, rect.center().y + 12.0),
                        egui::Align2::CENTER_CENTER,
                        "or CLICK HERE (LMB / RMB / MMB / M4 / M5) or SCROLL WHEEL",
                        egui::FontId::proportional(11.5),
                        gold,
                    );

                    ui.add_space(10.0);
                    ui.label(RichText::new("Or quick-bind a mouse button:").size(11.5).color(muted));
                    ui.add_space(4.0);
                    ui.horizontal(|ui| {
                        for (lbl, tok) in [
                            ("LMB", "leftbutton"),
                            ("RMB", "rightbutton"),
                            ("MMB", "middlebutton"),
                            ("M4", "sidebuttonback"),
                            ("M5", "sidebuttonforward"),
                            ("Wheel Up", "mousewheelup"),
                            ("Wheel Dn", "mousewheeldown"),
                        ] {
                            if ui.button(lbl).clicked() {
                                captured = Some(tok.to_string());
                            }
                        }
                    });
                    ui.add_space(8.0);
                    if ui.button("Cancel (ESC)").clicked() {
                        cancelled = true;
                    }
                });
            });

        if self.remap_skip_frames == 0 && captured.is_none() && !cancelled {
            // 1. Check Win32 NumPad & Mouse4/5 FIRST so NumPad digits bind as kp0..kp9 (not top-row 0..9!)
            if let Some(vk_name) = poll_win32_numpad_and_extra_keys() {
                captured = Some(vk_name.to_string());
            } else {
                ctx.input(|i| {
                    if i.key_pressed(egui::Key::Escape) {
                        cancelled = true;
                        return;
                    }
                    for ev in &i.events {
                        match ev {
                            egui::Event::Key {
                                key,
                                pressed: true,
                                repeat: false,
                                ..
                            } => {
                                if let Some(name) = egui_key_to_binding(*key) {
                                    captured = Some(name.to_string());
                                    return;
                                }
                            }
                            egui::Event::PointerButton {
                                pos,
                                button,
                                pressed: true,
                                ..
                            } => {
                                // Primary click only captures inside the Capture Pad so quick-bind/Cancel buttons work!
                                if *button == egui::PointerButton::Primary
                                    && !capture_pad_rect.contains(*pos)
                                {
                                    continue;
                                }
                                let name = match button {
                                    egui::PointerButton::Primary => "leftbutton",
                                    egui::PointerButton::Secondary => "rightbutton",
                                    egui::PointerButton::Middle => "middlebutton",
                                    egui::PointerButton::Extra1 => "sidebuttonback",
                                    egui::PointerButton::Extra2 => "sidebuttonforward",
                                };
                                captured = Some(name.to_string());
                                return;
                            }
                            egui::Event::MouseWheel { delta, .. } => {
                                if delta.y > 0.0 {
                                    captured = Some("mousewheelup".to_string());
                                    return;
                                } else if delta.y < 0.0 {
                                    captured = Some("mousewheeldown".to_string());
                                    return;
                                }
                            }
                            _ => {}
                        }
                    }
                    // Fallback: raw Shift/Ctrl/Alt modifiers (distinguishing Left vs Right via Win32)
                    if captured.is_none() && (i.modifiers.shift || i.modifiers.ctrl || i.modifiers.alt) {
                        if let Some(m) = poll_win32_modifier_key() {
                            captured = Some(m.to_string());
                        } else if i.modifiers.shift {
                            captured = Some("lshift".to_string());
                        } else if i.modifiers.ctrl {
                            captured = Some("lctrl".to_string());
                        } else if i.modifiers.alt {
                            captured = Some("lalt".to_string());
                        }
                    }
                });
            }
        }

        if cancelled {
            self.remapping_action = None;
        } else if let Some(val) = captured {
            let badge = format_keycap_badge(&val);
            self.cfg.controls.keybindings.insert(action, val);
            self.save_all();
            self.status_msg = format!("Bound {action_label} -> [{badge}]");
            self.remapping_action = None;
        }
    }

    fn draw_trophies_tab(&mut self, ui: &mut egui::Ui, gold: Color32, muted: Color32) {
        ui.label(RichText::new("EYES OF HEAVEN TROPHY VIEWER").size(15.0).strong().color(gold));
        if self.trophies_rx.is_some() {
            ui.label(RichText::new("Loading trophies and icons in background...").color(muted));
            ui.spinner();
            return;
        }
        if self.trophies.is_empty() {
            ui.label(RichText::new("No trophy cache found yet. Boot the game once to extract NPWR09694_00 trophy data.").color(muted));
            return;
        }

        let total = self.trophies.len();
        let unlocked = self.trophies.iter().filter(|t| t.unlocked).count();
        let plat = self.trophies.iter().filter(|t| t.unlocked && t.grade == "Platinum").count();
        let gcnt = self.trophies.iter().filter(|t| t.unlocked && t.grade == "Gold").count();
        let scnt = self.trophies.iter().filter(|t| t.unlocked && t.grade == "Silver").count();
        let bcnt = self.trophies.iter().filter(|t| t.unlocked && t.grade == "Bronze").count();

        let prog = if total > 0 { unlocked as f32 / total as f32 } else { 0.0 };
        ui.add(egui::ProgressBar::new(prog).text(format!("{unlocked} / {total} Unlocked ({:.1}%)", prog * 100.0)));
        ui.horizontal(|ui| {
            ui.colored_label(Color32::from_rgb(100, 215, 255), format!("Platinum: {plat}"));
            ui.colored_label(Color32::from_rgb(255, 214, 56), format!("Gold: {gcnt}"));
            ui.colored_label(Color32::from_rgb(215, 215, 220), format!("Silver: {scnt}"));
            ui.colored_label(Color32::from_rgb(215, 140, 68), format!("Bronze: {bcnt}"));
        });
        ui.add_space(6.0);
        ui.separator();

        for t in &self.trophies {
            egui::Frame::none()
                .fill(Color32::from_rgba_unmultiplied(30, 20, 52, 200))
                .rounding(Rounding::same(6.0))
                .inner_margin(egui::Margin::same(8.0))
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        if let Some(tex) = &t.texture {
                            ui.image((tex.id(), Vec2::splat(48.0)));
                        } else {
                            ui.allocate_ui(Vec2::splat(48.0), |ui| {
                                ui.centered_and_justified(|ui| ui.label("T"));
                            });
                        }
                        ui.vertical(|ui| {
                            ui.horizontal(|ui| {
                                ui.label(RichText::new(&t.name).strong().color(Color32::WHITE));
                                let gcol = match t.grade.as_str() {
                                    "Platinum" => Color32::from_rgb(100, 215, 255),
                                    "Gold" => Color32::from_rgb(255, 214, 56),
                                    "Silver" => Color32::from_rgb(215, 215, 220),
                                    _ => Color32::from_rgb(215, 140, 68),
                                };
                                ui.label(RichText::new(format!("[{}]", t.grade)).color(gcol));
                                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                    if t.unlocked {
                                        let ts_txt = if t.timestamp > 0 {
                                            format!("UNLOCKED ({})", t.timestamp)
                                        } else {
                                            "UNLOCKED".to_string()
                                        };
                                        ui.label(RichText::new(ts_txt).strong().color(Color32::from_rgb(95, 230, 115)));
                                    } else {
                                        ui.label(RichText::new("LOCKED").color(Color32::from_rgb(155, 155, 165)));
                                    }
                                });
                            });
                            ui.label(RichText::new(&t.detail).color(muted));
                        });
                    });
                });
            ui.add_space(4.0);
        }
    }

    fn draw_general_tab(&mut self, ui: &mut egui::Ui, gold: Color32, muted: Color32) {
        ui.label(RichText::new("GENERAL OPTIONS & PLAY MODE").size(15.0).strong().color(gold));
        ui.add_space(8.0);

        let mut changed = false;
        changed |= ui
            .checkbox(
                &mut self.cfg.general.close_launcher_on_launch,
                "Close Launcher automatically after game launches",
            )
            .changed();
        changed |= ui
            .checkbox(
                &mut self.cfg.general.enable_discord_rpc,
                "Enable Discord Rich Presence",
            )
            .changed();
        ui.label(RichText::new("Shows 'Playing JoJo's Bizarre Adventure: Eyes of Heaven' with elapsed time on Discord.").color(muted));

        ui.add_space(10.0);
        ui.horizontal(|ui| {
            ui.label("Game Language:");
            egui::ComboBox::from_id_salt("game_language")
                .width(220.0)
                .selected_text(&self.cfg.general.game_language)
                .show_ui(ui, |ui| {
                    for lang in GAME_LANGUAGES {
                        changed |= ui
                            .selectable_value(
                                &mut self.cfg.general.game_language,
                                lang.to_string(),
                                *lang,
                            )
                            .changed();
                    }
                });
        });
        ui.label(RichText::new("Overrides PS4 console language for supported multi-language regions.").size(11.5).color(muted));

        ui.add_space(12.0);
        ui.separator();
        ui.add_space(8.0);
        ui.label(RichText::new("MULTIPLAYER MODE DETAILS").strong().color(gold));
        #[cfg(target_os = "windows")]
        let exe_name = "EoH_Game.exe";
        #[cfg(not(target_os = "windows"))]
        let exe_name = "./EoH_Game";
        ui.label(format!("Offline Mode: Launches {exe_name} --boot-direct --offline. Skips SteamAPI_Init() and disables all online/lobby hooks so Story, Free Battle, and Local modes run with Steam completely closed."));
        ui.add_space(4.0);
        ui.label(format!("Online Mode (Steam P2P): Verifies Steam is running when you click Play, then launches {exe_name} --boot-direct --online with Valve Steam Datagram Relay P2P lobbies, Shift+Tab invites, and Steam Input button glyphs."));

        ui.add_space(12.0);
        ui.separator();
        ui.add_space(8.0);
        ui.label(RichText::new("TITLE INFORMATION").strong().color(gold));
        ui.label("Title:    JoJo's Bizarre Adventure: Eyes of Heaven");
        ui.label(format!("Version:  v{APP_VERSION}   |   Title ID: Multi-Region (CUSA*)   |   Steam AppID: 480"));
        ui.label("Config:   launcher_config.toml");
        let arch_label = if cfg!(target_os = "windows") {
            if self.hw.is_arm64_host {
                "Windows on ARM64 (Microsoft Prism emulation)"
            } else {
                "Windows x86_64 native"
            }
        } else if self.hw.is_arm64_host {
            "Linux ARM64"
        } else {
            "Linux x86_64 native"
        };
        let gpu_label = if self.hw.gpu_name.is_empty() {
            "Unknown (Vulkan not probed)".to_string()
        } else {
            format!("{} (0x{:04X})", self.hw.gpu_name, self.hw.gpu_vendor_id)
        };
        ui.label(format!("Host:     {arch_label}"));
        ui.label(format!("GPU:      {gpu_label}"));

        if changed {
            self.save_all();
        }
    }

    fn draw_modals(&mut self, ctx: &egui::Context, gold: Color32, muted: Color32) {
        if self.show_changelog_modal {
            let mut open = true;
            egui::Window::new(format!("Update Log  (Current: v{APP_VERSION})"))
                .open(&mut open)
                .collapsible(false)
                .resizable(true)
                .default_size([560.0, 420.0])
                .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
                .show(ctx, |ui| {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(format!("Installed Version: v{APP_VERSION}")).strong().color(gold));
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui.button("Open GitHub Releases").clicked() {
                                open_url_in_browser(GITHUB_RELEASES_URL);
                            }
                            if ui.button("Check for Updates").clicked() {
                                self.show_updater_modal = true;
                                self.trigger_update_check();
                            }
                        });
                    });
                    ui.separator();

                    egui::ScrollArea::vertical().max_height(330.0).show(ui, |ui| {
                        if let UpdateCheckState::UpdateAvailable(rel) | UpdateCheckState::UpToDate(rel) = &self.update_state {
                            if !rel.body.trim().is_empty() {
                                egui::Frame::none()
                                    .fill(Color32::from_rgba_unmultiplied(46, 30, 74, 210))
                                    .rounding(Rounding::same(6.0))
                                    .inner_margin(egui::Margin::same(8.0))
                                    .show(ui, |ui| {
                                        ui.label(
                                            RichText::new(format!("Latest GitHub Release: {} ({})", rel.tag_name, rel.published_at))
                                                .strong()
                                                .color(Color32::from_rgb(95, 230, 115)),
                                        );
                                        ui.label(RichText::new(&rel.body).size(12.0).color(Color32::WHITE));
                                    });
                                ui.add_space(8.0);
                            }
                        }

                        for entry in LOCAL_CHANGELOG {
                            ui.label(
                                RichText::new(format!("{}  -  {}", entry.version, entry.title))
                                    .strong()
                                    .color(gold),
                            );
                            for item in entry.items {
                                ui.label(RichText::new(format!("  * {item}")).size(12.0).color(muted));
                            }
                            ui.add_space(8.0);
                        }
                    });
                });
            if !open {
                self.show_changelog_modal = false;
            }
        }

        if self.show_updater_modal {
            let mut open = true;
            egui::Window::new("Update Checker")
                .open(&mut open)
                .collapsible(false)
                .resizable(false)
                .default_size([460.0, 240.0])
                .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
                .show(ctx, |ui| {
                    ui.label(RichText::new(format!("Installed Version: v{APP_VERSION}")).strong().color(gold));
                    ui.label(RichText::new(format!("Repository: {GITHUB_REPO_URL}")).size(11.5).color(muted));
                    ui.add_space(8.0);
                    ui.separator();
                    ui.add_space(8.0);

                    match &self.update_state {
                        UpdateCheckState::Idle => {
                            ui.label("Click 'Check Now' to query GitHub Releases.");
                        }
                        UpdateCheckState::Checking => {
                            ui.horizontal(|ui| {
                                ui.spinner();
                                ui.label("Contacting GitHub Releases API...");
                            });
                        }
                        UpdateCheckState::UpToDate(rel) => {
                            ui.label(
                                RichText::new(format!("You are up to date! (Latest on GitHub: {})", rel.tag_name))
                                    .strong()
                                    .color(Color32::from_rgb(95, 230, 115)),
                            );
                            if !rel.published_at.is_empty() {
                                ui.label(RichText::new(format!("Published: {}", rel.published_at)).color(muted));
                            }
                        }
                        UpdateCheckState::UpdateAvailable(rel) => {
                            ui.label(
                                RichText::new(format!("New Update Available: {}!", rel.tag_name))
                                    .size(15.0)
                                    .strong()
                                    .color(Color32::from_rgb(95, 230, 115)),
                            );
                            if !rel.name.is_empty() && rel.name != rel.tag_name {
                                ui.label(RichText::new(&rel.name).strong());
                            }
                            if !rel.body.trim().is_empty() {
                                ui.add_space(4.0);
                                egui::ScrollArea::vertical().max_height(100.0).show(ui, |ui| {
                                    ui.label(RichText::new(&rel.body).size(11.5).color(muted));
                                });
                            }
                            ui.add_space(8.0);
                            if ui
                                .add(
                                    egui::Button::new(
                                        RichText::new("Download Latest Release on GitHub")
                                            .strong()
                                            .color(Color32::from_rgb(20, 12, 32)),
                                    )
                                    .fill(gold),
                                )
                                .clicked()
                            {
                                open_url_in_browser(&rel.html_url);
                            }
                        }
                        UpdateCheckState::NoReleasesYet => {
                            ui.label(RichText::new("No published GitHub Releases found yet.").color(muted));
                            ui.label(RichText::new(format!("You are running local build v{APP_VERSION}.")).color(muted));
                        }
                        UpdateCheckState::Error(err) => {
                            ui.label(RichText::new(format!("Update check failed: {err}")).color(Color32::from_rgb(255, 130, 110)));
                        }
                    }

                    ui.add_space(12.0);
                    ui.horizontal(|ui| {
                        let checking = matches!(self.update_state, UpdateCheckState::Checking);
                        if ui.add_enabled(!checking, egui::Button::new("Check Again")).clicked() {
                            self.trigger_update_check();
                        }
                        if ui.button("View Update Log").clicked() {
                            self.show_changelog_modal = true;
                        }
                        if ui.button("Open GitHub").clicked() {
                            open_url_in_browser(GITHUB_REPO_URL);
                        }
                    });
                });
            if !open {
                self.show_updater_modal = false;
            }
        }
    }
}

fn main() -> eframe::Result<()> {
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("JoJo's Bizarre Adventure: Eyes of Heaven - Launcher")
            .with_inner_size([960.0, 660.0])
            .with_min_inner_size([780.0, 540.0]),
        renderer: eframe::Renderer::Glow,
        ..Default::default()
    };
    eframe::run_native(
        "JoJo EoH Launcher",
        options,
        Box::new(|cc| Ok(Box::new(LauncherApp::new(cc)))),
    )
}
