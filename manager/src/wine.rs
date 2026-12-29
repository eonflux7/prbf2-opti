use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum WineOverrideStatus {
    Configured,
    Missing,
    OtherValue(String),
    UserRegNotFound,
}

/// Discover common Wine / Proton prefixes on Linux (Steam compatdata, PR bench prefix, ~/.wine, Lutris).
pub fn discover_wine_prefixes() -> Vec<PathBuf> {
    let mut found = BTreeSet::new();
    let Some(home) = dirs::home_dir() else {
        return Vec::new();
    };

    let direct_candidates = [
        home.join(".wine"),
        home.join(".local/share/pr-bench/winepfx"),
        home.join(".local/share/pr-bench/compatdata/pfx"),
    ];
    for p in direct_candidates {
        if p.join("user.reg").is_file() {
            found.insert(p);
        }
    }

    // Check Steam compatdata prefixes (e.g. non-Steam PRBF2 shortcuts)
    let steam_compat = home.join(".local/share/Steam/steamapps/compatdata");
    if let Ok(entries) = fs::read_dir(steam_compat) {
        for entry in entries.flatten() {
            let pfx = entry.path().join("pfx");
            if pfx.join("user.reg").is_file() {
                found.insert(pfx);
            }
        }
    }

    // Check ~/Games/* prefixes (Lutris / Bottles / custom)
    for base in [home.join("Games"), home.join("games")] {
        if let Ok(entries) = fs::read_dir(base) {
            for entry in entries.flatten() {
                let p = entry.path();
                if p.join("user.reg").is_file() {
                    found.insert(p.clone());
                }
                if p.join("pfx/user.reg").is_file() {
                    found.insert(p.join("pfx"));
                }
            }
        }
    }

    found.into_iter().collect()
}

pub fn check_d3d9_override(prefix_dir: &Path) -> WineOverrideStatus {
    let user_reg = prefix_dir.join("user.reg");
    let Ok(content) = fs::read_to_string(&user_reg) else {
        return WineOverrideStatus::UserRegNotFound;
    };

    let mut in_section = false;
    for raw in content.lines() {
        let line = raw.trim();
        if line.starts_with('[') {
            in_section = line
                .to_ascii_lowercase()
                .starts_with("[software\\\\wine\\\\dlloverrides]");
            continue;
        }
        if !in_section {
            continue;
        }
        let lower = line.to_ascii_lowercase();
        if lower.starts_with("\"d3d9\"=") || lower.starts_with("\"*d3d9\"=") {
            let val = line
                .split_once('=')
                .map(|(_, v)| v.trim().trim_matches('"').to_string())
                .unwrap_or_default();
            if val.eq_ignore_ascii_case("native,builtin")
                || val.eq_ignore_ascii_case("native")
            {
                return WineOverrideStatus::Configured;
            }
            return WineOverrideStatus::OtherValue(val);
        }
    }
    WineOverrideStatus::Missing
}

/// Safely add/update `"d3d9"="native,builtin"` inside `<prefix>/user.reg`, creating `user.reg.propti.bak`.
pub fn apply_d3d9_override(prefix_dir: &Path) -> Result<String, String> {
    let user_reg = prefix_dir.join("user.reg");
    if !user_reg.is_file() {
        return Err(format!("user.reg not found in {}", prefix_dir.display()));
    }
    let content = fs::read_to_string(&user_reg)
        .map_err(|e| format!("Failed reading {}: {}", user_reg.display(), e))?;

    let backup = prefix_dir.join("user.reg.propti.bak");
    if !backup.is_file() {
        crate::platform::copy_file_atomic(&user_reg, &backup)?;
    }

    let mut lines: Vec<String> = content.lines().map(|l| l.to_string()).collect();
    let mut section_idx = None;
    let mut existing_key_idx = None;
    let mut section_end_idx = lines.len();

    for (i, raw) in lines.iter().enumerate() {
        let trimmed = raw.trim();
        if trimmed.starts_with('[') {
            if section_idx.is_some() {
                section_end_idx = i;
                break;
            }
            if trimmed
                .to_ascii_lowercase()
                .starts_with("[software\\\\wine\\\\dlloverrides]")
            {
                section_idx = Some(i);
            }
        } else if section_idx.is_some() {
            let lower = trimmed.to_ascii_lowercase();
            if lower.starts_with("\"d3d9\"=") || lower.starts_with("\"*d3d9\"=") {
                existing_key_idx = Some(i);
            }
        }
    }

    let entry = "\"d3d9\"=\"native,builtin\"".to_string();
    if let Some(idx) = existing_key_idx {
        lines[idx] = entry;
    } else if section_idx.is_some() {
        // Insert just before the next section header (skip trailing blank lines in section).
        let mut insert_at = section_end_idx;
        while insert_at > 0 && lines[insert_at - 1].trim().is_empty() {
            insert_at -= 1;
        }
        lines.insert(insert_at, entry);
    } else {
        if !lines.last().is_some_and(|l| l.trim().is_empty()) {
            lines.push(String::new());
        }
        lines.push("[Software\\\\Wine\\\\DllOverrides]".to_string());
        lines.push(entry);
    }

    let mut out = lines.join("\n");
    out.push('\n');
    crate::platform::write_atomic(&user_reg, out.as_bytes())?;

    if is_wineserver_running() {
        Ok(format!(
            "Configured \"d3d9\"=\"native,builtin\" in {} (note: wineserver is currently running — close Wine/PR and re-check if Wine overwrites user.reg on exit)",
            user_reg.display()
        ))
    } else {
        Ok(format!(
            "Configured \"d3d9\"=\"native,builtin\" in {}",
            user_reg.display()
        ))
    }
}

fn is_wineserver_running() -> bool {
    #[cfg(target_os = "linux")]
    {
        if let Ok(entries) = fs::read_dir("/proc") {
            for entry in entries.flatten() {
                let fname = entry.file_name();
                let Some(s) = fname.to_str() else { continue };
                if s.parse::<u32>().is_err() {
                    continue;
                }
                if let Ok(comm) = fs::read_to_string(entry.path().join("comm")) {
                    if comm.trim().starts_with("wineserver") {
                        return true;
                    }
                }
            }
        }
        false
    }
    #[cfg(not(target_os = "linux"))]
    {
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    #[test]
    fn patches_and_detects_user_reg() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_wine_{}", nanos));
        fs::create_dir_all(&dir).unwrap();
        fs::write(
            dir.join("user.reg"),
            "WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\DllOverrides] 1700000000\n\"foo\"=\"native\"\n\n[Software\\\\Other]\n\"x\"=\"1\"\n",
        )
        .unwrap();

        assert_eq!(check_d3d9_override(&dir), WineOverrideStatus::Missing);
        apply_d3d9_override(&dir).unwrap();
        assert_eq!(check_d3d9_override(&dir), WineOverrideStatus::Configured);

        let _ = fs::remove_dir_all(&dir);
    }
}
