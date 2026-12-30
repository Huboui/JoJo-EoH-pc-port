// SPDX-License-Identifier: GPL-2.0-or-later

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum PlayMode {
    Offline,
    Online,
}

impl Default for PlayMode {
    fn default() -> Self {
        PlayMode::Offline
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct GeneralConfig {
    pub play_mode: PlayMode,
    pub close_launcher_on_launch: bool,
    pub enable_discord_rpc: bool,
    pub game_language: String,
}

impl Default for GeneralConfig {
    fn default() -> Self {
        Self {
            play_mode: PlayMode::Offline,
            close_launcher_on_launch: true,
            enable_discord_rpc: true,
            game_language: "System Default".to_string(),
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct DisplayConfig {
    pub display_mode: String,
    pub aspect_ratio: String,
    pub render_resolution: String,
    pub fsr_enabled: bool,
    pub rcas_enabled: bool,
    pub disk_pipeline_cache: bool,
    pub high_cpu_priority: bool,
    pub enable_60fps: bool,
    pub enable_custom_textures: bool,
}

impl Default for DisplayConfig {
    fn default() -> Self {
        Self {
            display_mode: "Borderless Windowed".to_string(),
            aspect_ratio: "16:9".to_string(),
            render_resolution: "1080p (Native)".to_string(),
            fsr_enabled: false,
            rcas_enabled: false,
            disk_pipeline_cache: true,
            high_cpu_priority: true,
            enable_60fps: false,
            enable_custom_textures: true,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct OptiScalerConfig {
    pub backend: String,
    pub quality: String,
}

impl Default for OptiScalerConfig {
    fn default() -> Self {
        Self {
            backend: "FSR 3.1 / FSR 4".to_string(),
            quality: "Quality (1.5x)".to_string(),
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct ControlsConfig {
    pub active_input_device: String,
    pub prompt_style: String,
    pub enable_mouse_camera: bool,
    pub mouse_sensitivity: f32,
    pub keybindings: BTreeMap<String, String>,
}

impl Default for ControlsConfig {
    fn default() -> Self {
        Self {
            active_input_device: "Gamepad".to_string(),
            prompt_style: "Auto".to_string(),
            enable_mouse_camera: false,
            mouse_sensitivity: 1.0,
            keybindings: default_keybindings(),
        }
    }
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct LauncherConfig {
    pub general: GeneralConfig,
    pub display: DisplayConfig,
    pub optiscaler: OptiScalerConfig,
    pub controls: ControlsConfig,
}

pub fn default_keybindings() -> BTreeMap<String, String> {
    let pairs = [
        ("cross", "n"),
        ("circle", "b"),
        ("square", "v"),
        ("triangle", "c"),
        ("l1", "q"),
        ("r1", "u"),
        ("l2", "e"),
        ("r2", "o"),
        ("l3", "x"),
        ("r3", "m"),
        ("options", "enter"),
        ("touchpad", "space"),
        ("pad_up", "up"),
        ("pad_down", "down"),
        ("pad_left", "left"),
        ("pad_right", "right"),
        ("axis_left_x_minus", "a"),
        ("axis_left_x_plus", "d"),
        ("axis_left_y_minus", "w"),
        ("axis_left_y_plus", "s"),
        ("axis_right_x_minus", "j"),
        ("axis_right_x_plus", "l"),
        ("axis_right_y_minus", "i"),
        ("axis_right_y_plus", "k"),
    ];
    pairs
        .into_iter()
        .map(|(k, v)| (k.to_string(), v.to_string()))
        .collect()
}

pub fn normalize_binding_name(raw: &str) -> String {
    let lower = raw.trim().to_ascii_lowercase();
    match lower.as_str() {
        "return" => "enter".to_string(),
        "lmb" | "mouse_left" | "mouseleft" => "leftbutton".to_string(),
        "rmb" | "mouse_right" | "mouseright" => "rightbutton".to_string(),
        "mmb" | "mouse_middle" | "mousemiddle" => "middlebutton".to_string(),
        "mouse4" | "m4" | "x1" => "sidebuttonback".to_string(),
        "mouse5" | "m5" | "x2" => "sidebuttonforward".to_string(),
        "mwheelup" | "wheel_up" | "scrollup" => "mousewheelup".to_string(),
        "mwheeldown" | "wheel_down" | "scrolldown" => "mousewheeldown".to_string(),
        "kpmultiply" | "kp_multiply" | "numpad_multiply" => "kpasterisk".to_string(),
        "kpdivide" | "kp_divide" | "numpad_divide" => "kpslash".to_string(),
        "kpadd" | "kp_add" | "numpad_add" => "kpplus".to_string(),
        "kpsubtract" | "kp_subtract" | "numpad_subtract" => "kpminus".to_string(),
        "kpdecimal" | "kp_decimal" | "kpdot" | "numpad_decimal" => "kpperiod".to_string(),
        "kp_enter" | "numpad_enter" => "kpenter".to_string(),
        "esc" => "escape".to_string(),
        other => {
            if let Some(d) = other.strip_prefix("numpad") {
                if d.len() == 1 && d.as_bytes()[0].is_ascii_digit() {
                    return format!("kp{d}");
                }
            }
            if let Some(d) = other.strip_prefix("kp_") {
                if d.len() == 1 && d.as_bytes()[0].is_ascii_digit() {
                    return format!("kp{d}");
                }
            }
            other.to_string()
        }
    }
}

pub fn format_keycap_badge(raw: &str) -> String {
    let norm = normalize_binding_name(raw);
    match norm.as_str() {
        "leftbutton" => "LMB".to_string(),
        "rightbutton" => "RMB".to_string(),
        "middlebutton" => "MMB".to_string(),
        "sidebuttonback" => "M4".to_string(),
        "sidebuttonforward" => "M5".to_string(),
        "mousewheelup" => "MWU".to_string(),
        "mousewheeldown" => "MWD".to_string(),
        "kp0" => "KP0".to_string(),
        "kp1" => "KP1".to_string(),
        "kp2" => "KP2".to_string(),
        "kp3" => "KP3".to_string(),
        "kp4" => "KP4".to_string(),
        "kp5" => "KP5".to_string(),
        "kp6" => "KP6".to_string(),
        "kp7" => "KP7".to_string(),
        "kp8" => "KP8".to_string(),
        "kp9" => "KP9".to_string(),
        "kpplus" => "KP+".to_string(),
        "kpminus" => "KP-".to_string(),
        "kpasterisk" => "KP*".to_string(),
        "kpslash" => "KP/".to_string(),
        "kpperiod" => "KP.".to_string(),
        "kpcomma" => "KP,".to_string(),
        "kpequals" => "KP=".to_string(),
        "kpenter" => "KP ENT".to_string(),
        "space" => "SPC".to_string(),
        "enter" => "ENT".to_string(),
        "escape" => "ESC".to_string(),
        "backspace" => "BSP".to_string(),
        "tab" => "TAB".to_string(),
        "lshift" => "LSHF".to_string(),
        "rshift" => "RSHF".to_string(),
        "lctrl" => "LCTL".to_string(),
        "rctrl" => "RCTL".to_string(),
        "lalt" => "LALT".to_string(),
        "ralt" => "RALT".to_string(),
        "up" => "UP".to_string(),
        "down" => "DOWN".to_string(),
        "left" => "LEFT".to_string(),
        "right" => "RIGHT".to_string(),
        other => other.to_ascii_uppercase(),
    }
}

pub fn get_exe_dir() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        .unwrap_or_else(|| PathBuf::from("."))
}

#[cfg(target_os = "windows")]
pub fn get_appdata_shadps4_dir() -> PathBuf {
    if let Ok(appdata) = std::env::var("APPDATA") {
        PathBuf::from(appdata).join("shadPS4")
    } else {
        get_exe_dir().join("user")
    }
}

#[cfg(not(target_os = "windows"))]
pub fn get_appdata_shadps4_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_DATA_HOME") {
        if !xdg.trim().is_empty() {
            return PathBuf::from(xdg).join("shadPS4");
        }
    }
    if let Ok(home) = std::env::var("HOME") {
        if !home.trim().is_empty() {
            return PathBuf::from(home).join(".local").join("share").join("shadPS4");
        }
    }
    get_exe_dir().join("user")
}

/// Returns true if any `game_data/CUSA*/eboot.bin` (case-insensitive) exists.
pub fn has_game_files(base_dir: &Path) -> bool {
    let gd_dir = base_dir.join("game_data");
    let Ok(entries) = fs::read_dir(&gd_dir) else {
        return false;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        if !path.is_dir() {
            continue;
        }
        let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
            continue;
        };
        if !name.to_ascii_uppercase().starts_with("CUSA") {
            continue;
        }
        if path.join("eboot.bin").is_file() || path.join("EBOOT.BIN").is_file() {
            return true;
        }
    }
    false
}

/// Resolves the game executable next to the launcher (`EoH_Game.exe` on Windows, `./EoH_Game` on Linux).
pub fn get_game_executable(base_dir: &Path) -> Option<PathBuf> {
    #[cfg(target_os = "windows")]
    let candidates = ["EoH_Game.exe", "JoJo EoH.exe"];
    #[cfg(not(target_os = "windows"))]
    let candidates = ["EoH_Game", "shadps4"];

    for name in candidates {
        let p = base_dir.join(name);
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

/// Opens a folder in the OS file manager (Explorer on Windows, xdg-open on Linux).
pub fn open_folder_in_file_manager(path: &Path) {
    #[cfg(target_os = "windows")]
    {
        let _ = std::process::Command::new("explorer").arg(path).spawn();
    }
    #[cfg(not(target_os = "windows"))]
    {
        let _ = std::process::Command::new("xdg-open").arg(path).spawn();
    }
}

impl LauncherConfig {
    pub fn apply_arm_adreno_safe_preset(&mut self) {
        self.display.render_resolution = "720p (Low-End / 50% Scale)".to_string();
        self.display.fsr_enabled = true;
        self.display.rcas_enabled = true;
        self.optiscaler.backend = "FSR 3.1 / FSR 4".to_string();
        self.optiscaler.quality = "Quality (1.5x)".to_string();
    }

    pub fn clamp_for_arm_adreno(&mut self) {
        if self.optiscaler.backend.contains("XeSS") || self.optiscaler.backend.contains("DLSS") {
            self.optiscaler.backend = "FSR 3.1 / FSR 4".to_string();
        }
    }

    pub fn load_with_hw(base_dir: &Path, is_arm_or_adreno: bool) -> (Self, bool) {
        let toml_path = base_dir.join("launcher_config.toml");
        if let Ok(text) = fs::read_to_string(&toml_path) {
            if let Ok(mut cfg) = toml::from_str::<LauncherConfig>(&text) {
                cfg.fill_missing_bindings();
                if is_arm_or_adreno {
                    cfg.clamp_for_arm_adreno();
                }
                return (cfg, false);
            }
        }
        // One-time migration fallback from legacy launcher_config.json
        let json_path = base_dir.join("launcher_config.json");
        if let Ok(text) = fs::read_to_string(&json_path) {
            if let Ok(val) = serde_json::from_str::<serde_json::Value>(&text) {
                let mut cfg = LauncherConfig::default();
                if let Some(d) = val.get("display") {
                    if let Some(v) = d.get("display_mode").and_then(|x| x.as_str()) {
                        cfg.display.display_mode = v.to_string();
                    }
                    if let Some(v) = d.get("aspect_ratio").and_then(|x| x.as_str()) {
                        cfg.display.aspect_ratio = v.to_string();
                    }
                    if let Some(v) = d.get("render_resolution").and_then(|x| x.as_str()) {
                        cfg.display.render_resolution = v.to_string();
                    }
                    if let Some(v) = d.get("fsr_enabled").and_then(|x| x.as_bool()) {
                        cfg.display.fsr_enabled = v;
                    }
                    if let Some(v) = d.get("rcas_enabled").and_then(|x| x.as_bool()) {
                        cfg.display.rcas_enabled = v;
                    }
                    if let Some(v) = d.get("disk_pipeline_cache").and_then(|x| x.as_bool()) {
                        cfg.display.disk_pipeline_cache = v;
                    }
                    if let Some(v) = d.get("high_cpu_priority").and_then(|x| x.as_bool()) {
                        cfg.display.high_cpu_priority = v;
                    }
                    if let Some(v) = d.get("enable_60fps").and_then(|x| x.as_bool()) {
                        cfg.display.enable_60fps = v;
                    }
                    if let Some(v) = d.get("enable_custom_textures").and_then(|x| x.as_bool()) {
                        cfg.display.enable_custom_textures = v;
                    }
                }
                if let Some(o) = val.get("optiscaler") {
                    if let Some(v) = o.get("backend").and_then(|x| x.as_str()) {
                        cfg.optiscaler.backend = v.to_string();
                    }
                    if let Some(v) = o.get("quality").and_then(|x| x.as_str()) {
                        cfg.optiscaler.quality = v.to_string();
                    }
                }
                if let Some(c) = val.get("controls") {
                    if let Some(v) = c.get("active_input_device").and_then(|x| x.as_str()) {
                        cfg.controls.active_input_device = v.to_string();
                    }
                    if let Some(v) = c.get("prompt_style").and_then(|x| x.as_str()) {
                        cfg.controls.prompt_style = v.to_string();
                    }
                    if let Some(v) = c.get("enable_mouse_camera").and_then(|x| x.as_bool()) {
                        cfg.controls.enable_mouse_camera = v;
                    }
                    if let Some(v) = c.get("mouse_sensitivity").and_then(|x| x.as_f64()) {
                        cfg.controls.mouse_sensitivity = (v as f32).clamp(0.1, 5.0);
                    }
                    if let Some(kb) = c.get("keybindings").and_then(|x| x.as_object()) {
                        for (k, v) in kb {
                            if let Some(s) = v.as_str() {
                                cfg.controls
                                    .keybindings
                                    .insert(k.clone(), normalize_binding_name(s));
                            }
                        }
                    }
                }
                if let Some(g) = val.get("general") {
                    if let Some(v) = g.get("close_launcher_on_launch").and_then(|x| x.as_bool()) {
                        cfg.general.close_launcher_on_launch = v;
                    }
                    if let Some(v) = g.get("enable_discord_rpc").and_then(|x| x.as_bool()) {
                        cfg.general.enable_discord_rpc = v;
                    }
                    if let Some(v) = g.get("game_language").and_then(|x| x.as_str()) {
                        cfg.general.game_language = v.to_string();
                    }
                }
                cfg.fill_missing_bindings();
                if is_arm_or_adreno {
                    cfg.clamp_for_arm_adreno();
                }
                return (cfg, false);
            }
        }
        let mut cfg = LauncherConfig::default();
        if is_arm_or_adreno {
            cfg.apply_arm_adreno_safe_preset();
            cfg.save(base_dir);
        }
        (cfg, is_arm_or_adreno)
    }

    pub fn fill_missing_bindings(&mut self) {
        for (k, v) in default_keybindings() {
            self.controls.keybindings.entry(k).or_insert(v);
        }
        for val in self.controls.keybindings.values_mut() {
            *val = normalize_binding_name(val);
        }
    }

    pub fn save(&self, base_dir: &Path) {
        let path = base_dir.join("launcher_config.toml");
        if let Ok(content) = toml::to_string_pretty(self) {
            let _ = fs::write(path, content);
        }
        self.save_input_ini(base_dir);
    }

    pub fn save_input_ini(&self, base_dir: &Path) {
        let input_dir = get_appdata_shadps4_dir().join("input_config");
        let _ = fs::create_dir_all(&input_dir);
        let mut s = String::from(
            "# JoJo's Bizarre Adventure: Eyes of Heaven (Multi-Region) Input Configuration\n\
             # Generated automatically by EoH_Launcher\n\n",
        );
        for (btn, key) in &self.controls.keybindings {
            let norm = normalize_binding_name(key);
            if btn == "touchpad" {
                s.push_str(&format!("touchpad_center = {norm}\n"));
            } else {
                s.push_str(&format!("{btn} = {norm}\n"));
            }
        }
        if self.controls.enable_mouse_camera {
            let sens = self.controls.mouse_sensitivity.clamp(0.1, 5.0);
            s.push_str(&format!(
                "\n# Mouse Camera (Mouse -> Right Stick)\n\
                 mouse_to_joystick = right\n\
                 mouse_movement_params = 0.35, {sens:.2}, 0.125\n"
            ));
        }
        s.push_str(
            "\n# Standard Controller mappings\n\
             triangle = triangle\ncross = cross\nsquare = square\ncircle = circle\n\
             l1 = l1\nl2 = l2\nl3 = l3\nr1 = r1\nr2 = r2\nr3 = r3\n\
             options = options\ntouchpad_center = back\n\
             pad_up = pad_up\npad_down = pad_down\npad_left = pad_left\npad_right = pad_right\n\
             axis_left_x = axis_left_x\naxis_left_y = axis_left_y\n\
             axis_right_x = axis_right_x\naxis_right_y = axis_right_y\n\
             analog_deadzone = leftjoystick, 5, 127\n\
             analog_deadzone = rightjoystick, 5, 127\n",
        );

        let mut targets: Vec<String> = vec![
            "CUSA04909.ini".to_string(),
            "CUSA03027.ini".to_string(),
            "CUSA02631.ini".to_string(),
            "CUSA04897.ini".to_string(),
            "default.ini".to_string(),
        ];
        if let Ok(entries) = fs::read_dir(base_dir.join("game_data")) {
            for entry in entries.flatten() {
                if entry.path().is_dir() {
                    if let Some(name) = entry.file_name().to_str() {
                        let upper = name.to_ascii_uppercase();
                        if upper.starts_with("CUSA") && upper.len() >= 9 {
                            let ini_name = format!("{upper}.ini");
                            if !targets.contains(&ini_name) {
                                targets.push(ini_name);
                            }
                        }
                    }
                }
            }
        }
        for name in targets {
            let _ = fs::write(input_dir.join(name), &s);
        }
    }

    pub fn update_optiscaler_ini(&self, base_dir: &Path, is_arm_or_adreno: bool) {
        let mut ini_path = base_dir.join("optiscaler").join("OptiScaler.ini");
        if !ini_path.exists() {
            ini_path = base_dir.join("OptiScaler.ini");
        }
        if !ini_path.exists() {
            return;
        }
        let Ok(content) = fs::read_to_string(&ini_path) else {
            return;
        };
        let upscaler = if self.optiscaler.backend == "Off" {
            "off"
        } else if !is_arm_or_adreno && self.optiscaler.backend.contains("XeSS") {
            "xess"
        } else if !is_arm_or_adreno && self.optiscaler.backend.contains("DLSS") {
            "dlss"
        } else {
            "fsr31"
        };
        let ratio_enabled = self.optiscaler.backend != "Off";
        let ratio_val = if self.optiscaler.quality.contains("Balanced") {
            "1.7"
        } else if self.optiscaler.quality.contains("Ultra Performance") {
            "3.0"
        } else if self.optiscaler.quality.contains("Performance") {
            "2.0"
        } else {
            "1.5"
        };

        let mut out_lines = Vec::new();
        for raw_line in content.lines() {
            let line = raw_line.trim_end_matches('\r');
            if line.starts_with("VulkanUpscaler=") {
                out_lines.push(format!("VulkanUpscaler={upscaler}"));
            } else if line.starts_with("UpscaleRatioOverrideEnabled=") {
                out_lines.push(format!(
                    "UpscaleRatioOverrideEnabled={}",
                    if ratio_enabled { "true" } else { "false" }
                ));
            } else if line.starts_with("UpscaleRatioOverrideValue=") {
                out_lines.push(format!("UpscaleRatioOverrideValue={ratio_val}"));
            } else {
                out_lines.push(line.to_string());
            }
        }
        let _ = fs::write(ini_path, out_lines.join("\n") + "\n");
    }
}
