use std::path::Path;

/// 1:1 mirror of `propti::Config` in `runtime/common/config.h` and `config.cpp`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PrOptiConfig {
    pub enabled: bool,
    pub log: bool,
    pub crash_dumps: bool,
    pub allow_unverified: bool,
    pub status_overlay: i32, // 0 = off, 1 = menu + console (default), 2 = always
    pub check_updates: bool,

    // Tier 1 (Single-threaded algorithmic fixes)
    pub cull: bool,
    pub sim: bool,
    pub light_fast: bool,
    pub rashader: bool,
    pub instancing: bool,
    pub terrain: bool,
    pub hud_render: bool,

    // Tier 2 (Worker-thread parallelization; thread-safe allocator integrated in pr_opti.dll)
    pub mt_cull: bool,
    pub mt_enqueue: bool,
    pub mt_overlap: bool,
    pub mt_overgrowth: bool,
    pub threads: i32, // 0 = auto (physical-core-aware, max 4), range 0..=16

    // Load-time optimizations
    pub fast_gamespy_check: bool,
    pub skip_first_shader_reload: bool,
    pub single_read_cfx: bool,
    pub deferred_shaders: bool,
    pub fast_archive_index: bool,
    pub fast_console: bool,
    pub tex_prefetch: bool,
    pub fast_hud_init: bool,
    pub fast_cpu_probe: bool,
    pub shader_fx_cache: bool,
    pub fast_ui_tex_load: bool,
    pub throttle_shader_load_ui: bool,

    // Disconnect, frame-tail & 32-bit VA optimizations
    pub fast_disconnect: bool,
    pub skip_geom_preload: bool,
    pub sound_obstruction_cache: bool,
    pub reclaim_memory: bool,
    pub default_pool_textures: i32, // 0 = off, 1 = auto (default), 2 = force

    // Visual polish (opt-in by default)
    pub smooth_lod: bool,
    pub smooth_lod_ms: i32, // range 50..=2000, default 250
    pub terrain_detail_lod: bool,

    /// Extra unrecognized `key=value` lines preserved on round-trip save.
    pub extra_lines: Vec<String>,
}

impl Default for PrOptiConfig {
    fn default() -> Self {
        Self::recommended()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConfigPreset {
    Recommended,
    SafeSingleThread,
    LoadTimeOnly,
    Disabled,
}

impl PrOptiConfig {
    pub fn recommended() -> Self {
        Self {
            enabled: true,
            log: true,
            crash_dumps: true,
            allow_unverified: false,
            status_overlay: 1,
            check_updates: true,
            cull: true,
            sim: true,
            light_fast: true,
            rashader: true,
            instancing: true,
            terrain: true,
            hud_render: true,
            mt_cull: true,
            mt_enqueue: true,
            mt_overlap: true,
            mt_overgrowth: true,
            threads: 0,
            fast_gamespy_check: true,
            skip_first_shader_reload: true,
            single_read_cfx: true,
            deferred_shaders: false,
            fast_archive_index: true,
            fast_console: true,
            tex_prefetch: true,
            fast_hud_init: true,
            fast_cpu_probe: true,
            shader_fx_cache: true,
            fast_ui_tex_load: true,
            throttle_shader_load_ui: true,
            fast_disconnect: true,
            skip_geom_preload: true,
            sound_obstruction_cache: true,
            reclaim_memory: true,
            default_pool_textures: 1,
            smooth_lod: false,
            smooth_lod_ms: 250,
            terrain_detail_lod: false,
            extra_lines: Vec::new(),
        }
    }

    pub fn safe_single_thread() -> Self {
        let mut c = Self::recommended();
        c.mt_cull = false;
        c.mt_enqueue = false;
        c.mt_overlap = false;
        c.mt_overgrowth = false;
        c
    }

    pub fn load_time_only() -> Self {
        let mut c = Self::safe_single_thread();
        c.cull = false;
        c.sim = false;
        c.light_fast = false;
        c.rashader = false;
        c.instancing = false;
        c.terrain = false;
        c.hud_render = false;
        c.skip_geom_preload = false;
        c.sound_obstruction_cache = false;
        c
    }

    pub fn disabled() -> Self {
        let mut c = Self::recommended();
        c.enabled = false;
        c
    }

    pub fn apply_preset(&mut self, preset: ConfigPreset) {
        let extra = std::mem::take(&mut self.extra_lines);
        *self = match preset {
            ConfigPreset::Recommended => Self::recommended(),
            ConfigPreset::SafeSingleThread => Self::safe_single_thread(),
            ConfigPreset::LoadTimeOnly => Self::load_time_only(),
            ConfigPreset::Disabled => Self::disabled(),
        };
        self.extra_lines = extra;
    }

    pub fn load_from_file(path: &Path) -> Result<Self, String> {
        let content = crate::platform::read_text_lossy(path)?;
        Ok(Self::parse(&content))
    }

    pub fn parse(content: &str) -> Self {
        let mut cfg = Self::recommended();
        let content = content.strip_prefix('\u{FEFF}').unwrap_or(content);
        for raw_line in content.lines() {
            let line = raw_line
                .split([';', '#'])
                .next()
                .unwrap_or("")
                .trim();
            if line.is_empty() || line.starts_with('[') {
                continue;
            }
            let Some((raw_k, raw_v)) = line.split_once('=') else {
                continue;
            };
            let k = raw_k.trim().to_ascii_lowercase();
            let v = raw_v.trim();
            match k.as_str() {
                "enabled" | "enable" => cfg.enabled = parse_bool(v),
                "log" => cfg.log = parse_bool(v),
                "crash_dumps" | "crash_dump" => cfg.crash_dumps = parse_bool(v),
                "allow_unverified" => cfg.allow_unverified = parse_bool(v),
                "status_overlay" => {
                    cfg.status_overlay = match v.to_ascii_lowercase().as_str() {
                        "0" | "off" | "false" | "no" | "none" | "disabled" => 0,
                        "1" | "menu" | "default" | "true" | "on" => 1,
                        "2" | "always" => 2,
                        _ => cfg.status_overlay,
                    };
                }
                "check_updates" | "update_check" => cfg.check_updates = parse_bool(v),
                "cull" | "cull_prep" | "1a" => cfg.cull = parse_bool(v),
                "sim" | "sim_opt" | "w5" => cfg.sim = parse_bool(v),
                "light_fast" | "1b_light" => cfg.light_fast = parse_bool(v),
                "rashader" | "1c" => cfg.rashader = parse_bool(v),
                "instancing" | "hw_instancing" | "1f" => cfg.instancing = parse_bool(v),
                "terrain" | "terrain_opt" | "w8_terrain" => cfg.terrain = parse_bool(v),
                "hud_render" | "fast_hud_render" | "w8_hud" => cfg.hud_render = parse_bool(v),
                "mt_cull" | "2a" => cfg.mt_cull = parse_bool(v),
                "mt_enqueue" | "2b" => cfg.mt_enqueue = parse_bool(v),
                "mt_overlap" | "2c" => cfg.mt_overlap = parse_bool(v),
                "mt_overgrowth" | "2d" => cfg.mt_overgrowth = parse_bool(v),
                "fast_gamespy_check" | "gamespy_fast" | "l1" => {
                    cfg.fast_gamespy_check = parse_bool(v)
                }
                "skip_first_shader_reload" | "l2a" => cfg.skip_first_shader_reload = parse_bool(v),
                "single_read_cfx" | "l2b" => cfg.single_read_cfx = parse_bool(v),
                "deferred_shaders" | "l2c" => cfg.deferred_shaders = parse_bool(v),
                "fast_archive_index" | "l5" => cfg.fast_archive_index = parse_bool(v),
                "fast_console" | "l6" => cfg.fast_console = parse_bool(v),
                "tex_prefetch" | "l7" => cfg.tex_prefetch = parse_bool(v),
                "fast_hud_init" | "l8" => cfg.fast_hud_init = parse_bool(v),
                "fast_cpu_probe" | "l9" => cfg.fast_cpu_probe = parse_bool(v),
                "shader_fx_cache" | "l10" => cfg.shader_fx_cache = parse_bool(v),
                "fast_ui_tex_load" | "l11" => cfg.fast_ui_tex_load = parse_bool(v),
                "throttle_shader_load_ui" | "l12" => cfg.throttle_shader_load_ui = parse_bool(v),
                "fast_disconnect" | "d1" => cfg.fast_disconnect = parse_bool(v),
                "skip_geom_preload" | "geom_preload_skip" => {
                    cfg.skip_geom_preload = parse_bool(v)
                }
                "sound_obstruction_cache" | "snd_occ_cache" => {
                    cfg.sound_obstruction_cache = parse_bool(v)
                }
                "reclaim_memory" | "va_reclaim" => cfg.reclaim_memory = parse_bool(v),
                "default_pool_textures" | "va_default_pool" => {
                    cfg.default_pool_textures = match v.to_ascii_lowercase().as_str() {
                        "0" | "off" | "false" | "no" | "disabled" => 0,
                        "1" | "auto" | "true" | "yes" | "on" | "default" => 1,
                        "2" | "force" | "always" => 2,
                        _ => cfg.default_pool_textures,
                    };
                }
                "smooth_lod" | "lod_fade" => cfg.smooth_lod = parse_bool(v),
                "smooth_lod_ms" | "lod_fade_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.smooth_lod_ms = n.clamp(50, 2000);
                    }
                }
                "terrain_detail_lod" | "smooth_terrain_lod" => {
                    cfg.terrain_detail_lod = parse_bool(v)
                }
                "threads" | "workers" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.threads = n.clamp(0, 16);
                    }
                }
                _ => {
                    cfg.extra_lines.push(line.to_string());
                }
            }
        }
        cfg
    }

    pub fn serialize(&self) -> String {
        let b = |v: bool| if v { 1 } else { 0 };
        let mut out = String::new();
        out.push_str("# PR:BF2 Runtime Optimization Configuration (managed by PR Opti Manager)\n");
        out.push_str("# Changes take effect on next game launch. PR_OPTI_FLAGS env var overrides this file.\n\n");
        out.push_str(&format!("enabled={}\n", b(self.enabled)));
        out.push_str(&format!("log={}\n", b(self.log)));
        let overlay_str = match self.status_overlay {
            0 => "off",
            2 => "always",
            _ => "menu",
        };
        out.push_str(&format!("crash_dumps={}\n", b(self.crash_dumps)));
        out.push_str(&format!("allow_unverified={}\n", b(self.allow_unverified)));
        out.push_str(&format!("status_overlay={}\n", overlay_str));
        out.push_str(&format!("check_updates={}\n\n", b(self.check_updates)));

        out.push_str("# Tier 1: Single-threaded CPU optimizations\n");
        out.push_str(&format!("cull={}\n", b(self.cull)));
        out.push_str(&format!("sim={}\n", b(self.sim)));
        out.push_str(&format!("light_fast={}\n", b(self.light_fast)));
        out.push_str(&format!("rashader={}\n", b(self.rashader)));
        out.push_str(&format!("instancing={}\n", b(self.instancing)));
        out.push_str(&format!("terrain={}\n", b(self.terrain)));
        out.push_str(&format!("hud_render={}\n\n", b(self.hud_render)));

        out.push_str("# Tier 2: Multi-threaded worker parallelization\n");
        out.push_str(&format!("mt_cull={}\n", b(self.mt_cull)));
        out.push_str(&format!("mt_enqueue={}\n", b(self.mt_enqueue)));
        out.push_str(&format!("mt_overlap={}\n", b(self.mt_overlap)));
        out.push_str(&format!("mt_overgrowth={}\n", b(self.mt_overgrowth)));
        out.push_str(&format!("threads={}\n\n", self.threads.clamp(0, 16)));

        out.push_str("# Load-time optimizations\n");
        out.push_str(&format!("fast_gamespy_check={}\n", b(self.fast_gamespy_check)));
        out.push_str(&format!(
            "skip_first_shader_reload={}\n",
            b(self.skip_first_shader_reload)
        ));
        out.push_str(&format!("single_read_cfx={}\n", b(self.single_read_cfx)));
        out.push_str(&format!("deferred_shaders={}\n", b(self.deferred_shaders)));
        out.push_str(&format!("fast_archive_index={}\n", b(self.fast_archive_index)));
        out.push_str(&format!("fast_console={}\n", b(self.fast_console)));
        out.push_str(&format!("tex_prefetch={}\n", b(self.tex_prefetch)));
        out.push_str(&format!("fast_hud_init={}\n", b(self.fast_hud_init)));
        out.push_str(&format!("fast_cpu_probe={}\n", b(self.fast_cpu_probe)));
        out.push_str(&format!("shader_fx_cache={}\n", b(self.shader_fx_cache)));
        out.push_str(&format!("fast_ui_tex_load={}\n", b(self.fast_ui_tex_load)));
        out.push_str(&format!(
            "throttle_shader_load_ui={}\n\n",
            b(self.throttle_shader_load_ui)
        ));

        out.push_str("# Disconnect, frame-tail & 32-bit VA optimizations\n");
        out.push_str(&format!("fast_disconnect={}\n", b(self.fast_disconnect)));
        out.push_str(&format!("skip_geom_preload={}\n", b(self.skip_geom_preload)));
        out.push_str(&format!(
            "sound_obstruction_cache={}\n",
            b(self.sound_obstruction_cache)
        ));
        out.push_str(&format!("reclaim_memory={}\n", b(self.reclaim_memory)));
        out.push_str(&format!(
            "default_pool_textures={}\n\n",
            self.default_pool_textures.clamp(0, 2)
        ));

        out.push_str("# Visual polish (opt-in by default)\n");
        out.push_str(&format!("smooth_lod={}\n", b(self.smooth_lod)));
        out.push_str(&format!(
            "smooth_lod_ms={}\n",
            self.smooth_lod_ms.clamp(50, 2000)
        ));
        out.push_str(&format!(
            "terrain_detail_lod={}\n",
            b(self.terrain_detail_lod)
        ));

        if !self.extra_lines.is_empty() {
            out.push_str("\n# Custom / preserved keys\n");
            for line in &self.extra_lines {
                out.push_str(line);
                out.push('\n');
            }
        }
        out
    }

    pub fn save_to_file(&self, path: &Path) -> Result<(), String> {
        crate::platform::write_atomic(path, self.serialize().as_bytes())
    }
}

fn parse_bool(v: &str) -> bool {
    matches!(
        v.trim().to_ascii_lowercase().as_str(),
        "1" | "true" | "yes" | "on"
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn round_trip_preserves_values_and_extras() {
        let mut cfg = PrOptiConfig::safe_single_thread();
        cfg.instancing = false;
        cfg.terrain = false;
        cfg.hud_render = false;
        cfg.status_overlay = 2;
        cfg.check_updates = false;
        cfg.threads = 6;
        cfg.deferred_shaders = true;
        cfg.shader_fx_cache = false;
        cfg.throttle_shader_load_ui = false;
        cfg.fast_disconnect = false;
        cfg.default_pool_textures = 2;
        cfg.smooth_lod = true;
        cfg.smooth_lod_ms = 300;
        cfg.terrain_detail_lod = true;
        cfg.extra_lines.push("custom_flag=42".to_string());
        let text = cfg.serialize();
        let parsed = PrOptiConfig::parse(&text);
        assert_eq!(parsed, cfg);
    }

    #[test]
    fn load_time_only_disables_tier1_including_terrain_and_hud() {
        let cfg = PrOptiConfig::load_time_only();
        assert!(!cfg.cull);
        assert!(!cfg.sim);
        assert!(!cfg.light_fast);
        assert!(!cfg.rashader);
        assert!(!cfg.instancing);
        assert!(!cfg.terrain);
        assert!(!cfg.hud_render);
        assert!(cfg.fast_archive_index);
        assert!(cfg.fast_cpu_probe);
        assert!(cfg.shader_fx_cache);
        assert!(cfg.fast_ui_tex_load);
    }

    #[test]
    fn parses_cpp_aliases() {
        let parsed = PrOptiConfig::parse(
            "\u{FEFF}enable=1 # master switch\n1a=0 ; disable cull\n1f=0 ; disable instancing\nw8_terrain=0 # off\nfast_hud_render=no ; off\n2b=0\nl2c=yes\nl9=0\nl10=no\nl11=false\nl12=0\nd1=0\ngeom_preload_skip=0\nsnd_occ_cache=0\nva_reclaim=0\nva_default_pool=0\nlod_fade=1\nlod_fade_ms=350\nsmooth_terrain_lod=1\nworkers=20\n",
        );
        assert!(parsed.enabled);
        assert!(!parsed.cull);
        assert!(!parsed.instancing);
        assert!(!parsed.terrain);
        assert!(!parsed.hud_render);
        assert!(!parsed.mt_enqueue);
        assert!(parsed.deferred_shaders);
        assert!(!parsed.fast_cpu_probe);
        assert!(!parsed.shader_fx_cache);
        assert!(!parsed.fast_ui_tex_load);
        assert!(!parsed.throttle_shader_load_ui);
        assert!(!parsed.fast_disconnect);
        assert!(!parsed.skip_geom_preload);
        assert!(!parsed.sound_obstruction_cache);
        assert!(!parsed.reclaim_memory);
        assert_eq!(parsed.default_pool_textures, 0);
        assert!(parsed.smooth_lod);
        assert_eq!(parsed.smooth_lod_ms, 350);
        assert!(parsed.terrain_detail_lod);
        assert_eq!(parsed.threads, 16);
        assert!(parsed.extra_lines.is_empty());
    }

    #[test]
    fn default_pool_textures_tristate_round_trip() {
        for (input, expected, serialized) in [
            ("default_pool_textures = 0\n", 0, "default_pool_textures=0\n"),
            ("default_pool_textures = 1\n", 1, "default_pool_textures=1\n"),
            ("default_pool_textures = 2\n", 2, "default_pool_textures=2\n"),
            ("default_pool_textures = off\n", 0, "default_pool_textures=0\n"),
            ("default_pool_textures = auto\n", 1, "default_pool_textures=1\n"),
            ("default_pool_textures = force\n", 2, "default_pool_textures=2\n"),
            ("default_pool_textures = always\n", 2, "default_pool_textures=2\n"),
            ("default_pool_textures = true\n", 1, "default_pool_textures=1\n"),
            ("default_pool_textures = invalid\n", 1, "default_pool_textures=1\n"),
        ] {
            let parsed = PrOptiConfig::parse(input);
            assert_eq!(parsed.default_pool_textures, expected, "input: {}", input);
            let out = parsed.serialize();
            assert!(
                out.contains(serialized),
                "expected {:?} in serialized output for {:?}",
                serialized,
                input
            );
            assert_eq!(PrOptiConfig::parse(&out).default_pool_textures, expected);
        }
    }

    #[test]
    fn invalid_threads_keeps_default() {
        let parsed = PrOptiConfig::parse("threads=abc\n");
        assert_eq!(parsed.threads, 0);
    }
}
