// SPDX-License-Identifier: GPL-2.0-or-later

use crate::config::get_appdata_shadps4_dir;
use quick_xml::events::Event;
use quick_xml::reader::Reader;
use serde::Deserialize;
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};

const KNOWN_EOH_NP_COMM_IDS: &[&str] = &[
    "NPWR09694_00", // EU
    "NPWR09261_00", // JP
    "NPWR10359_00", // US / Asia
];

pub struct TrophyEntry {
    pub id: i32,
    pub name: String,
    pub detail: String,
    pub grade: String,
    pub unlocked: bool,
    pub timestamp: u64,
    pub icon_rgba: Option<(usize, usize, Vec<u8>)>,
}

#[derive(Deserialize)]
struct CachedTrophy {
    id: i32,
    name: String,
    detail: String,
    grade: String,
    icon: String,
}

fn read_unlock_map(np_comm_id: &str) -> HashMap<i32, (bool, u64)> {
    let mut map = HashMap::new();
    let xml_path = get_appdata_shadps4_dir()
        .join("home")
        .join("1000")
        .join("trophy")
        .join(format!("{np_comm_id}.xml"));
    let Ok(xml) = fs::read_to_string(xml_path) else {
        return map;
    };
    let mut reader = Reader::from_str(&xml);
    reader.config_mut().trim_text(true);
    loop {
        match reader.read_event() {
            Ok(Event::Start(e)) | Ok(Event::Empty(e)) if e.name().as_ref() == b"trophy" => {
                let mut id = -1i32;
                let mut unlocked = false;
                let mut ts = 0u64;
                for attr in e.attributes().flatten() {
                    let key = attr.key.as_ref();
                    let val = attr.unescape_value().unwrap_or_default();
                    if key == b"id" {
                        id = val.parse().unwrap_or(-1);
                    } else if key == b"unlockstate" {
                        unlocked = val == "true" || val == "1";
                    } else if key == b"timestamp" {
                        ts = val.parse().unwrap_or(0);
                    }
                }
                if id >= 0 && unlocked {
                    map.insert(id, (true, ts));
                }
            }
            Ok(Event::Eof) | Err(_) => break,
            _ => {}
        }
    }
    map
}

fn decode_icon(path: &PathBuf) -> Option<(usize, usize, Vec<u8>)> {
    let bytes = fs::read(path).ok()?;
    let img = image::load_from_memory(&bytes).ok()?.to_rgba8();
    let (w, h) = img.dimensions();
    Some((w as usize, h as usize, img.into_raw()))
}

fn find_trophy_xml(trophy_dir: &Path) -> Option<PathBuf> {
    let xml_dir = trophy_dir.join("Xml");
    for preferred in ["TROP_01.XML", "TROP.XML", "TROP_00.XML"] {
        let candidate = xml_dir.join(preferred);
        if candidate.is_file() {
            return Some(candidate);
        }
    }
    let mut fallback_xmls = Vec::new();
    if let Ok(entries) = fs::read_dir(&xml_dir) {
        for entry in entries.flatten() {
            let path = entry.path();
            if !path.is_file() {
                continue;
            }
            if let Some(name) = path.file_name().and_then(|n| n.to_str()) {
                let upper = name.to_ascii_uppercase();
                if upper.starts_with("TROP") && upper.ends_with(".XML") {
                    fallback_xmls.push(path);
                }
            }
        }
    }
    fallback_xmls.sort();
    fallback_xmls.into_iter().next()
}

fn has_valid_trophy_data(trophy_dir: &Path) -> bool {
    trophy_dir.join("trophies_cache.json").is_file() || find_trophy_xml(trophy_dir).is_some()
}

fn detect_np_comm_id(trophy_root: &Path) -> Option<String> {
    // 1. Check known Eyes of Heaven NPCommIDs first
    for &known in KNOWN_EOH_NP_COMM_IDS {
        if has_valid_trophy_data(&trophy_root.join(known)) {
            return Some(known.to_string());
        }
    }

    // 2. Fallback: scan for any NPWR* folder containing valid trophy XML or cache
    let mut candidates = Vec::new();
    if let Ok(entries) = fs::read_dir(trophy_root) {
        for entry in entries.flatten() {
            let path = entry.path();
            if !path.is_dir() {
                continue;
            }
            if let Some(name) = path.file_name().and_then(|n| n.to_str()) {
                if name.to_ascii_uppercase().starts_with("NPWR") && has_valid_trophy_data(&path) {
                    candidates.push(name.to_string());
                }
            }
        }
    }
    candidates.sort();
    candidates.into_iter().next()
}

pub fn load_trophies_blocking() -> Vec<TrophyEntry> {
    let trophy_root = get_appdata_shadps4_dir().join("trophy");
    let Some(np_comm_id) = detect_np_comm_id(&trophy_root) else {
        return Vec::new();
    };
    let trophy_dir = trophy_root.join(&np_comm_id);
    let cache_file = trophy_dir.join("trophies_cache.json");
    let icons_dir = trophy_dir.join("Icons");
    let unlocks = read_unlock_map(&np_comm_id);

    let mut entries = Vec::new();

    // Fast path: trophies_cache.json
    if let Ok(text) = fs::read_to_string(&cache_file) {
        if let Ok(cached) = serde_json::from_str::<Vec<CachedTrophy>>(&text) {
            for c in cached {
                let (unlocked, ts) = unlocks.get(&c.id).copied().unwrap_or((false, 0));
                let icon_rgba = decode_icon(&icons_dir.join(&c.icon));
                entries.push(TrophyEntry {
                    id: c.id,
                    name: c.name,
                    detail: c.detail,
                    grade: c.grade,
                    unlocked,
                    timestamp: ts,
                    icon_rgba,
                });
            }
        }
    }

    // Fallback: parse TROP_01.XML / TROP.XML / TROP*.XML directly
    if entries.is_empty() {
        if let Some(xml_path) = find_trophy_xml(&trophy_dir) {
            if let Ok(xml) = fs::read_to_string(xml_path) {
                let mut reader = Reader::from_str(&xml);
                reader.config_mut().trim_text(true);
                let mut cur_id = -1i32;
                let mut cur_grade = String::new();
                let mut cur_name = String::new();
                let mut cur_detail = String::new();
                let mut in_name = false;
                let mut in_detail = false;
                loop {
                    match reader.read_event() {
                        Ok(Event::Start(e)) => match e.name().as_ref() {
                            b"trophy" => {
                                cur_id = -1;
                                cur_grade = "Bronze".to_string();
                                cur_name.clear();
                                cur_detail.clear();
                                for attr in e.attributes().flatten() {
                                    let k = attr.key.as_ref();
                                    let v = attr.unescape_value().unwrap_or_default();
                                    if k == b"id" {
                                        cur_id = v.parse().unwrap_or(-1);
                                    } else if k == b"ttype" {
                                        cur_grade = match v.as_ref() {
                                            "P" => "Platinum",
                                            "G" => "Gold",
                                            "S" => "Silver",
                                            _ => "Bronze",
                                        }
                                        .to_string();
                                    }
                                }
                            }
                            b"name" => in_name = true,
                            b"detail" => in_detail = true,
                            _ => {}
                        },
                        Ok(Event::Text(t)) => {
                            let txt = t.unescape().unwrap_or_default().to_string();
                            if in_name {
                                cur_name.push_str(&txt);
                            } else if in_detail {
                                cur_detail.push_str(&txt);
                            }
                        }
                        Ok(Event::End(e)) => match e.name().as_ref() {
                            b"name" => in_name = false,
                            b"detail" => in_detail = false,
                            b"trophy" => {
                                if cur_id >= 0 {
                                    let (unlocked, ts) =
                                        unlocks.get(&cur_id).copied().unwrap_or((false, 0));
                                    let icon_name = format!("TROP{cur_id:03}.PNG");
                                    let icon_rgba = decode_icon(&icons_dir.join(icon_name));
                                    entries.push(TrophyEntry {
                                        id: cur_id,
                                        name: cur_name.clone(),
                                        detail: cur_detail.clone(),
                                        grade: cur_grade.clone(),
                                        unlocked,
                                        timestamp: ts,
                                        icon_rgba,
                                    });
                                }
                            }
                            _ => {}
                        },
                        Ok(Event::Eof) | Err(_) => break,
                        _ => {}
                    }
                }
            }
        }
    }

    entries.sort_by(|a, b| {
        let ap = a.grade == "Platinum";
        let bp = b.grade == "Platinum";
        bp.cmp(&ap)
            .then_with(|| b.unlocked.cmp(&a.unlocked))
            .then_with(|| a.id.cmp(&b.id))
    });
    entries
}
