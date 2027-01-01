use std::path::Path;

/// 1:1 mirror of `prqol::QolConfig` in `runtime/pr_qol/src/qol_config.h` and `qol_config.cpp`.
#[derive(Debug, Clone, PartialEq)]
pub struct PrQolConfig {
    pub enabled: bool,
    pub log: bool,
    pub crash_dumps: bool,
    pub allow_unverified: bool,
    pub status_overlay: i32, // 0 = off, 1 = menu + console (default), 2 = always
    pub check_updates: bool,

    // Phase 1: Input modernization
    pub raw_input: bool,
    pub hardware_cursor: i32, // -1 = auto (PRLauncher), 0 = force off, 1 = force on
    pub kbd_overflow_fix: bool,
    pub fix_look_deadzone: bool,
    pub fix_axis_quantization: bool,
    pub fix_dropped_taps: bool,
    pub fix_joystick_freeze: bool,

    // Phase 2: Network compensation, socket tuning & remote interpolation
    pub net_interp_fix: bool,
    pub force_lan_rate: bool,
    pub interp_ms: i32, // 0 = keep Usersettings.con, else 50..=420
    pub extrap_ms: i32, // 0 = preserve retail, else 50..=1200
    pub net_socket_tuning: bool,
    pub net_qos_priority: bool,
    pub fix_remote_soldier_interp: bool,
    pub infantry_interp_mode: i32, // 0 = legacy 4-slot, 1 = 32-slot Hermite + damped extrap (0ms delay), 2 = adaptive pure-interp
    pub infantry_interp_max_ms: i32, // max adaptive interp window in mode 2 (100..=420 ms)
    pub fix_remote_turret_interp: bool,
    pub fix_remote_vehicle_interp: bool,
    pub fix_remote_projectile_interp: bool,
    pub remote_weapon_deviation: bool,
    pub fix_recoil_replay: bool,
    pub recoil_snap_smooth_ms: i32, // 0 = off, else 10..=150 ms visual camera reconciliation tau
    pub pos_snap_smooth_ms: i32, // 0 = off, else 10..=150 ms visual 1P infantry & vehicle pos reconciliation tau
    pub fix_replay_prev_transform: bool,
    pub fix_soldier_collision_sync: bool,

    // Phase 3: Hybrid frame pacer & display latency
    pub frame_pacer: bool,
    pub pacer_mode: i32,        // 0 = fixed, 1 = reflex, 2 = latent_vsync
    pub fps_cap_game: i32,      // 0 = engine lockFPS
    pub fps_cap_menu: i32,      // default 0 (opt-in)
    pub fps_cap_unfocused: i32, // default 0 (opt-in)
    pub render_ahead_limit: i32, // 0 = vanilla (2), 1 = strict 0-queue sync (lowest latency)
    pub fix_interp_time_precision: bool,
    pub fix_frame_interp_guards: bool,

    // Phase 4: Verified retail PR bugfixes & graphics/audio fidelity
    pub fix_minimap_laa: bool,
    pub fix_audio_ram: bool,
    pub fix_video_fallback: bool,
    pub fix_water_snap: bool,
    pub fix_global_time_precision: bool,
    pub fix_water_ring_guard: bool,
    pub fix_ground_fx_mat: bool,
    pub fix_logo_url: bool,
    pub fix_first_spawn_kit: bool,
    pub fix_large_map_jitter: bool,
    pub anisotropy: i32, // 0 = vanilla (2x/4x), 2..=16 = forced world AF
    pub aniso_lod_bias: f32, // -1.0..=0.0; opt-in world AF mipmap LOD bias (0.0 = stock)
    pub msaa_atoc: bool, // AMD/Intel ATOC vendor fix + MSAA Alpha-to-Coverage on fences/wires/cutouts
    pub shadow_map_size: i32, // 0 = stock 1024; 1024/2048/4096 = dynamic shadow map resolution
    pub shadow_stabilize: bool, // world-space texel-grid snapped sun shadow projection
    pub fix_audio_doppler: bool,
    pub audio_hotplug: bool,
    pub audio_render_listener: bool, // render-rate 3D listener orientation smoothing
    pub audio_max_voices: i32,       // 0 = vanilla (16/32/32/128 cap); 16..=128 = lifted voice cap
    pub audio_hrtf: i32,             // 0 = auto/alsoft.ini, 1 = on (headphones), 2 = off (speakers)
    pub audio_hrtf_id: i32,          // -1 = default/alsoft.ini; 0..=64 = specific ALC_HRTF_ID_SOFT index
    pub audio_eax: bool,             // false = off (default, vanilla parity + HRTF), true = on (EAX 3.0)
    pub audio_limiter: bool,

    // Phase 5: Alt-Tab & opt-in ergonomics
    pub borderless: bool,
    pub flash_on_load: bool,
    pub unfocused_volume: f32, // 0.0..=1.0
    pub loading_volume: f32,   // 0.0..=1.0
    pub earplugs_key: i32,     // 0 = disabled; else Win32 VK code
    pub earplugs_volume: f32,  // 0.0..=1.0
    pub zoom_sens_scale: bool,
    pub zoom_sens_coeff: f32, // 0.0..=3.0 (0.0 = focal-length, 1.0 = linear FOV, 1.33 = BF4 USA)
    pub ads_sens_scale: f32,  // 0.1..=1.0 (opt-in ADS multiplier, clamped <= retail)

    /// Extra unrecognized `key=value` lines preserved on round-trip save.
    pub extra_lines: Vec<String>,
}

impl Default for PrQolConfig {
    fn default() -> Self {
        Self::recommended()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum QolPreset {
    Recommended,
    BugfixesOnly,
    Disabled,
}

impl PrQolConfig {
    pub fn recommended() -> Self {
        Self {
            enabled: true,
            log: true,
            crash_dumps: true,
            allow_unverified: false,
            status_overlay: 1,
            check_updates: true,
            raw_input: true,
            hardware_cursor: -1,
            kbd_overflow_fix: true,
            fix_look_deadzone: true,
            fix_axis_quantization: true,
            fix_dropped_taps: true,
            fix_joystick_freeze: true,
            net_interp_fix: false,
            force_lan_rate: false,
            interp_ms: 100,
            extrap_ms: 200,
            net_socket_tuning: false,
            net_qos_priority: false,
            fix_remote_soldier_interp: true,
            infantry_interp_mode: 0,
            infantry_interp_max_ms: 320,
            fix_remote_turret_interp: true,
            fix_remote_vehicle_interp: false,
            fix_remote_projectile_interp: false,
            remote_weapon_deviation: false,
            fix_recoil_replay: true,
            recoil_snap_smooth_ms: 35,
            pos_snap_smooth_ms: 45,
            fix_replay_prev_transform: false,
            fix_soldier_collision_sync: false,
            frame_pacer: true,
            pacer_mode: 0,
            fps_cap_game: 0,
            fps_cap_menu: 0,
            fps_cap_unfocused: 0,
            render_ahead_limit: 0,
            fix_interp_time_precision: true,
            fix_frame_interp_guards: true,
            fix_minimap_laa: true,
            fix_audio_ram: true,
            fix_video_fallback: true,
            fix_water_snap: true,
            fix_global_time_precision: true,
            fix_water_ring_guard: true,
            fix_ground_fx_mat: true,
            fix_logo_url: true,
            fix_first_spawn_kit: true,
            fix_large_map_jitter: true,
            anisotropy: 0,
            aniso_lod_bias: 0.0,
            msaa_atoc: false,
            shadow_map_size: 0,
            shadow_stabilize: false,
            fix_audio_doppler: true,
            audio_hotplug: true,
            audio_render_listener: true,
            audio_max_voices: 128,
            audio_hrtf: 0,
            audio_hrtf_id: -1,
            audio_eax: false,
            audio_limiter: true,
            borderless: false,
            flash_on_load: true,
            unfocused_volume: 1.0,
            loading_volume: 1.0,
            earplugs_key: 0,
            earplugs_volume: 0.25,
            zoom_sens_scale: false,
            zoom_sens_coeff: 0.0,
            ads_sens_scale: 1.0,
            extra_lines: Vec::new(),
        }
    }

    pub fn bugfixes_only() -> Self {
        let mut c = Self::recommended();
        c.raw_input = false;
        c.hardware_cursor = -1;
        c.net_interp_fix = false;
        c.force_lan_rate = false;
        c.net_socket_tuning = false;
        c.net_qos_priority = false;
        c.fix_remote_soldier_interp = false;
        c.infantry_interp_mode = 0;
        c.infantry_interp_max_ms = 320;
        c.fix_remote_turret_interp = false;
        c.fix_remote_vehicle_interp = false;
        c.fix_remote_projectile_interp = false;
        c.remote_weapon_deviation = false;
        c.fix_recoil_replay = false;
        c.recoil_snap_smooth_ms = 0;
        c.pos_snap_smooth_ms = 0;
        c.fix_replay_prev_transform = false;
        c.fix_soldier_collision_sync = false;
        c.frame_pacer = false;
        c.pacer_mode = 0;
        c.render_ahead_limit = 0;
        c.borderless = false;
        c.flash_on_load = false;
        c.unfocused_volume = 1.0;
        c.loading_volume = 1.0;
        c.earplugs_key = 0;
        c.anisotropy = 0;
        c.aniso_lod_bias = 0.0;
        c.msaa_atoc = false;
        c.shadow_map_size = 0;
        c.shadow_stabilize = false;
        c.audio_render_listener = false;
        c.audio_max_voices = 0;
        c.audio_hrtf = 0;
        c.audio_hrtf_id = -1;
        c.audio_eax = false;
        c.audio_limiter = false;
        c.zoom_sens_scale = false;
        c.zoom_sens_coeff = 0.0;
        c.ads_sens_scale = 1.0;
        c
    }

    pub fn disabled() -> Self {
        let mut c = Self::recommended();
        c.enabled = false;
        c
    }

    pub fn apply_preset(&mut self, preset: QolPreset) {
        let extra = std::mem::take(&mut self.extra_lines);
        *self = match preset {
            QolPreset::Recommended => Self::recommended(),
            QolPreset::BugfixesOnly => Self::bugfixes_only(),
            QolPreset::Disabled => Self::disabled(),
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
                "enabled" => cfg.enabled = parse_bool(v),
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
                "raw_input" => cfg.raw_input = parse_bool(v),
                "hardware_cursor" => {
                    let l = v.to_ascii_lowercase();
                    cfg.hardware_cursor = match l.as_str() {
                        "-1" | "auto" | "launcher" | "default" => -1,
                        "0" | "off" | "false" | "no" | "disabled" => 0,
                        "1" | "on" | "true" | "yes" | "enabled" => 1,
                        _ => v.parse::<i32>().unwrap_or(cfg.hardware_cursor).clamp(-1, 1),
                    };
                }
                "kbd_overflow_fix" => cfg.kbd_overflow_fix = parse_bool(v),
                "fix_look_deadzone" => cfg.fix_look_deadzone = parse_bool(v),
                "fix_axis_quantization" => cfg.fix_axis_quantization = parse_bool(v),
                "fix_dropped_taps" => cfg.fix_dropped_taps = parse_bool(v),
                "fix_joystick_freeze" => cfg.fix_joystick_freeze = parse_bool(v),
                "net_interp_fix" => cfg.net_interp_fix = parse_bool(v),
                "force_lan_rate" => cfg.force_lan_rate = parse_bool(v),
                "interp_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.interp_ms = if n == 0 { 0 } else { n.clamp(50, 420) };
                    }
                }
                "extrap_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.extrap_ms = if n == 0 { 0 } else { n.clamp(50, 1200) };
                    }
                }
                "net_socket_tuning" => cfg.net_socket_tuning = parse_bool(v),
                "net_qos_priority" => cfg.net_qos_priority = parse_bool(v),
                "fix_remote_soldier_interp" => cfg.fix_remote_soldier_interp = parse_bool(v),
                "infantry_interp_mode" => {
                    let lv = v.trim().to_ascii_lowercase();
                    cfg.infantry_interp_mode = match lv.as_str() {
                        "0" | "legacy" | "off" => 0,
                        "1" | "enhanced" | "damped" | "default" => 1,
                        "2" | "adaptive" | "pure_interp" => 2,
                        _ => lv
                            .parse::<i32>()
                            .map(|n| n.clamp(0, 2))
                            .unwrap_or(cfg.infantry_interp_mode),
                    };
                }
                "infantry_interp_max_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.infantry_interp_max_ms = n.clamp(100, 420);
                    }
                }
                "fix_remote_turret_interp" => cfg.fix_remote_turret_interp = parse_bool(v),
                "fix_remote_vehicle_interp" => cfg.fix_remote_vehicle_interp = parse_bool(v),
                "fix_remote_projectile_interp" => cfg.fix_remote_projectile_interp = parse_bool(v),
                "remote_weapon_deviation" => cfg.remote_weapon_deviation = parse_bool(v),
                "fix_recoil_replay" => cfg.fix_recoil_replay = parse_bool(v),
                "recoil_snap_smooth_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.recoil_snap_smooth_ms = if n <= 0 { 0 } else { n.clamp(10, 150) };
                    }
                }
                "pos_snap_smooth_ms" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.pos_snap_smooth_ms = if n <= 0 { 0 } else { n.clamp(10, 150) };
                    }
                }
                "fix_replay_prev_transform" => cfg.fix_replay_prev_transform = parse_bool(v),
                "fix_soldier_collision_sync" => cfg.fix_soldier_collision_sync = parse_bool(v),
                "frame_pacer" => cfg.frame_pacer = parse_bool(v),
                "pacer_mode" => {
                    cfg.pacer_mode = parse_pacer_mode(v, cfg.pacer_mode);
                }
                "fps_cap_game" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.fps_cap_game = n.clamp(0, 500);
                    }
                }
                "fps_cap_menu" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.fps_cap_menu = n.clamp(0, 500);
                    }
                }
                "fps_cap_unfocused" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.fps_cap_unfocused = n.clamp(0, 500);
                    }
                }
                "render_ahead_limit" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.render_ahead_limit = n.clamp(0, 5);
                    }
                }
                "fix_interp_time_precision" => cfg.fix_interp_time_precision = parse_bool(v),
                "fix_frame_interp_guards" => cfg.fix_frame_interp_guards = parse_bool(v),
                "fix_minimap_laa" => cfg.fix_minimap_laa = parse_bool(v),
                "fix_audio_ram" => cfg.fix_audio_ram = parse_bool(v),
                "fix_video_fallback" => cfg.fix_video_fallback = parse_bool(v),
                "fix_water_snap" => cfg.fix_water_snap = parse_bool(v),
                "fix_global_time_precision" => cfg.fix_global_time_precision = parse_bool(v),
                "fix_water_ring_guard" => cfg.fix_water_ring_guard = parse_bool(v),
                "fix_ground_fx_mat" => cfg.fix_ground_fx_mat = parse_bool(v),
                "fix_logo_url" => cfg.fix_logo_url = parse_bool(v),
                "fix_first_spawn_kit" => cfg.fix_first_spawn_kit = parse_bool(v),
                "fix_large_map_jitter" => cfg.fix_large_map_jitter = parse_bool(v),
                "anisotropy" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.anisotropy = n.clamp(0, 16);
                    }
                }
                "aniso_lod_bias" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.aniso_lod_bias = f.clamp(-1.0, 0.0);
                    }
                }
                "msaa_atoc" => cfg.msaa_atoc = parse_bool(v),
                "shadow_map_size" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.shadow_map_size = if n <= 0 {
                            0
                        } else if n <= 1024 {
                            1024
                        } else if n <= 2048 {
                            2048
                        } else {
                            4096
                        };
                    }
                }
                "shadow_stabilize" => cfg.shadow_stabilize = parse_bool(v),
                "fix_audio_doppler" => cfg.fix_audio_doppler = parse_bool(v),
                "audio_hotplug" => cfg.audio_hotplug = parse_bool(v),
                "audio_render_listener" => cfg.audio_render_listener = parse_bool(v),
                "audio_max_voices" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.audio_max_voices = if n <= 0 { 0 } else { n.clamp(16, 128) };
                    }
                }
                "audio_hrtf" => {
                    cfg.audio_hrtf = parse_audio_hrtf(v, cfg.audio_hrtf);
                }
                "audio_hrtf_id" => {
                    if let Ok(n) = v.parse::<i32>() {
                        cfg.audio_hrtf_id = if n < 0 { -1 } else { n.clamp(0, 64) };
                    }
                }
                "audio_eax" => cfg.audio_eax = parse_bool(v),
                "audio_limiter" => cfg.audio_limiter = parse_bool(v),
                "borderless" => cfg.borderless = parse_bool(v),
                "flash_on_load" => cfg.flash_on_load = parse_bool(v),
                "unfocused_volume" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.unfocused_volume = f.clamp(0.0, 1.0);
                    }
                }
                "loading_volume" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.loading_volume = f.clamp(0.0, 1.0);
                    }
                }
                "earplugs_key" => {
                    cfg.earplugs_key = parse_virtual_key(v, cfg.earplugs_key);
                }
                "earplugs_volume" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.earplugs_volume = f.clamp(0.0, 1.0);
                    }
                }
                "ultrawide_fov" => {} // removed legacy key; drop on save
                "zoom_sens_scale" => cfg.zoom_sens_scale = parse_bool(v),
                "zoom_sens_coeff" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.zoom_sens_coeff = f.clamp(0.0, 3.0);
                    }
                }
                "ads_sens_scale" => {
                    if let Ok(f) = v.parse::<f32>() {
                        cfg.ads_sens_scale = f.clamp(0.1, 1.0);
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
        let interp = if self.interp_ms == 0 {
            0
        } else {
            self.interp_ms.clamp(50, 420)
        };
        let extrap = if self.extrap_ms == 0 {
            0
        } else {
            self.extrap_ms.clamp(50, 1200)
        };
        let recoil_smooth = if self.recoil_snap_smooth_ms <= 0 {
            0
        } else {
            self.recoil_snap_smooth_ms.clamp(10, 150)
        };
        let pos_smooth = if self.pos_snap_smooth_ms <= 0 {
            0
        } else {
            self.pos_snap_smooth_ms.clamp(10, 150)
        };
        let mut out = String::new();
        out.push_str("[pr_qol]\n");
        out.push_str("# PR:BF2 Client QoL & Retail Bugfix Configuration (managed by PR Opti Manager)\n");
        out.push_str("# Changes take effect on next game launch. PR_QOL_FLAGS env var overrides this file.\n\n");
        out.push_str(&format!("enabled = {}\n", b(self.enabled)));
        out.push_str(&format!("log = {}\n", b(self.log)));
        let overlay_str = match self.status_overlay {
            0 => "off",
            2 => "always",
            _ => "menu",
        };
        out.push_str(&format!("crash_dumps = {}\n", b(self.crash_dumps)));
        out.push_str(&format!("allow_unverified = {}\n", b(self.allow_unverified)));
        out.push_str(&format!("status_overlay = {}\n", overlay_str));
        out.push_str(&format!("check_updates = {}\n\n", b(self.check_updates)));

        out.push_str("; Phase 1: Input modernization\n");
        out.push_str(&format!("raw_input = {}\n", b(self.raw_input)));
        out.push_str(&format!(
            "hardware_cursor = {}\n",
            self.hardware_cursor.clamp(-1, 1)
        ));
        out.push_str(&format!("kbd_overflow_fix = {}\n", b(self.kbd_overflow_fix)));
        out.push_str(&format!("fix_look_deadzone = {}\n", b(self.fix_look_deadzone)));
        out.push_str(&format!(
            "fix_axis_quantization = {}\n",
            b(self.fix_axis_quantization)
        ));
        out.push_str(&format!("fix_dropped_taps = {}\n", b(self.fix_dropped_taps)));
        out.push_str(&format!("fix_joystick_freeze = {}\n\n", b(self.fix_joystick_freeze)));

        out.push_str("; Phase 2: Network compensation, socket tuning & remote interpolation\n");
        out.push_str(&format!("net_interp_fix = {}\n", b(self.net_interp_fix)));
        out.push_str(&format!("force_lan_rate = {}\n", b(self.force_lan_rate)));
        out.push_str(&format!("interp_ms = {}\n", interp));
        out.push_str(&format!("extrap_ms = {}\n", extrap));
        out.push_str(&format!("net_socket_tuning = {}\n", b(self.net_socket_tuning)));
        out.push_str(&format!("net_qos_priority = {}\n", b(self.net_qos_priority)));
        out.push_str(&format!(
            "fix_remote_soldier_interp = {}\n",
            b(self.fix_remote_soldier_interp)
        ));
        out.push_str(&format!(
            "infantry_interp_mode = {}\n",
            self.infantry_interp_mode.clamp(0, 2)
        ));
        out.push_str(&format!(
            "infantry_interp_max_ms = {}\n",
            self.infantry_interp_max_ms.clamp(100, 420)
        ));
        out.push_str(&format!(
            "fix_remote_turret_interp = {}\n",
            b(self.fix_remote_turret_interp)
        ));
        out.push_str(&format!(
            "fix_remote_vehicle_interp = {}\n",
            b(self.fix_remote_vehicle_interp)
        ));
        out.push_str(&format!(
            "fix_remote_projectile_interp = {}\n",
            b(self.fix_remote_projectile_interp)
        ));
        out.push_str(&format!(
            "remote_weapon_deviation = {}\n",
            b(self.remote_weapon_deviation)
        ));
        out.push_str(&format!(
            "fix_recoil_replay = {}\n",
            b(self.fix_recoil_replay)
        ));
        out.push_str(&format!("recoil_snap_smooth_ms = {}\n", recoil_smooth));
        out.push_str(&format!("pos_snap_smooth_ms = {}\n", pos_smooth));
        out.push_str(&format!(
            "fix_replay_prev_transform = {}\n",
            b(self.fix_replay_prev_transform)
        ));
        out.push_str(&format!(
            "fix_soldier_collision_sync = {}\n\n",
            b(self.fix_soldier_collision_sync)
        ));

        out.push_str("; Phase 3: Hybrid frame pacer & display latency\n");
        out.push_str(&format!("frame_pacer = {}\n", b(self.frame_pacer)));
        out.push_str(&format!("pacer_mode = {}\n", self.pacer_mode.clamp(0, 2)));
        out.push_str(&format!("fps_cap_game = {}\n", self.fps_cap_game.clamp(0, 500)));
        out.push_str(&format!("fps_cap_menu = {}\n", self.fps_cap_menu.clamp(0, 500)));
        out.push_str(&format!(
            "fps_cap_unfocused = {}\n",
            self.fps_cap_unfocused.clamp(0, 500)
        ));
        out.push_str(&format!(
            "render_ahead_limit = {}\n",
            self.render_ahead_limit.clamp(0, 5)
        ));
        out.push_str(&format!(
            "fix_interp_time_precision = {}\n",
            b(self.fix_interp_time_precision)
        ));
        out.push_str(&format!(
            "fix_frame_interp_guards = {}\n\n",
            b(self.fix_frame_interp_guards)
        ));

        out.push_str("; Phase 4: Verified retail PR bugfixes & graphics/audio fidelity\n");
        out.push_str(&format!("fix_minimap_laa = {}\n", b(self.fix_minimap_laa)));
        out.push_str(&format!("fix_audio_ram = {}\n", b(self.fix_audio_ram)));
        out.push_str(&format!("fix_video_fallback = {}\n", b(self.fix_video_fallback)));
        out.push_str(&format!("fix_water_snap = {}\n", b(self.fix_water_snap)));
        out.push_str(&format!(
            "fix_global_time_precision = {}\n",
            b(self.fix_global_time_precision)
        ));
        out.push_str(&format!("fix_water_ring_guard = {}\n", b(self.fix_water_ring_guard)));
        out.push_str(&format!("fix_ground_fx_mat = {}\n", b(self.fix_ground_fx_mat)));
        out.push_str(&format!("fix_logo_url = {}\n", b(self.fix_logo_url)));
        out.push_str(&format!("fix_first_spawn_kit = {}\n", b(self.fix_first_spawn_kit)));
        out.push_str(&format!("fix_large_map_jitter = {}\n", b(self.fix_large_map_jitter)));
        out.push_str(&format!("anisotropy = {}\n", self.anisotropy.clamp(0, 16)));
        out.push_str(&format!(
            "aniso_lod_bias = {:.2}\n",
            self.aniso_lod_bias.clamp(-1.0, 0.0)
        ));
        out.push_str(&format!("msaa_atoc = {}\n", b(self.msaa_atoc)));
        let sm = if self.shadow_map_size <= 0 {
            0
        } else if self.shadow_map_size <= 1024 {
            1024
        } else if self.shadow_map_size <= 2048 {
            2048
        } else {
            4096
        };
        out.push_str(&format!("shadow_map_size = {}\n", sm));
        out.push_str(&format!("shadow_stabilize = {}\n", b(self.shadow_stabilize)));
        out.push_str(&format!("fix_audio_doppler = {}\n", b(self.fix_audio_doppler)));
        out.push_str(&format!("audio_hotplug = {}\n", b(self.audio_hotplug)));
        out.push_str(&format!(
            "audio_render_listener = {}\n",
            b(self.audio_render_listener)
        ));
        let mv = if self.audio_max_voices <= 0 {
            0
        } else {
            self.audio_max_voices.clamp(16, 128)
        };
        out.push_str(&format!("audio_max_voices = {}\n", mv));
        out.push_str(&format!("audio_hrtf = {}\n", self.audio_hrtf.clamp(0, 2)));
        let hid = if self.audio_hrtf_id < 0 {
            -1
        } else {
            self.audio_hrtf_id.clamp(0, 64)
        };
        out.push_str(&format!("audio_hrtf_id = {}\n", hid));
        out.push_str(&format!("audio_eax = {}\n", b(self.audio_eax)));
        out.push_str(&format!("audio_limiter = {}\n\n", b(self.audio_limiter)));

        out.push_str("; Phase 5: Alt-Tab & opt-in ergonomics\n");
        out.push_str(&format!("borderless = {}\n", b(self.borderless)));
        out.push_str(&format!("flash_on_load = {}\n", b(self.flash_on_load)));
        out.push_str(&format!(
            "unfocused_volume = {:.2}\n",
            self.unfocused_volume.clamp(0.0, 1.0)
        ));
        out.push_str(&format!(
            "loading_volume = {:.2}\n",
            self.loading_volume.clamp(0.0, 1.0)
        ));
        out.push_str(&format!(
            "earplugs_key = {}\n",
            self.earplugs_key.clamp(0, 254)
        ));
        out.push_str(&format!(
            "earplugs_volume = {:.2}\n",
            self.earplugs_volume.clamp(0.0, 1.0)
        ));
        out.push_str(&format!("zoom_sens_scale = {}\n", b(self.zoom_sens_scale)));
        out.push_str(&format!(
            "zoom_sens_coeff = {:.2}\n",
            self.zoom_sens_coeff.clamp(0.0, 3.0)
        ));
        out.push_str(&format!(
            "ads_sens_scale = {:.2}\n",
            self.ads_sens_scale.clamp(0.1, 1.0)
        ));

        if !self.extra_lines.is_empty() {
            out.push_str("\n; Custom / preserved keys\n");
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

fn parse_pacer_mode(v: &str, fallback: i32) -> i32 {
    match v.trim().to_ascii_lowercase().as_str() {
        "0" | "fixed" | "default" => 0,
        "1" | "reflex" | "auto" => 1,
        "2" | "latent" | "latent_vsync" | "vsync" => 2,
        _ => fallback,
    }
}

fn parse_audio_hrtf(v: &str, fallback: i32) -> i32 {
    match v.trim().to_ascii_lowercase().as_str() {
        "0" | "auto" | "default" => 0,
        "1" | "on" | "true" | "yes" | "hrtf" | "headphones" => 1,
        "2" | "off" | "false" | "no" | "speakers" | "disabled" => 2,
        _ => fallback,
    }
}

fn parse_virtual_key(v: &str, fallback: i32) -> i32 {
    let l = v.trim().to_ascii_lowercase();
    match l.as_str() {
        "" | "0" | "none" | "off" | "disabled" => return 0,
        "pause" | "break" => return 0x13,
        "scrolllock" | "scroll" => return 0x91,
        "insert" | "ins" => return 0x2D,
        "delete" | "del" => return 0x2E,
        "home" => return 0x24,
        "end" => return 0x23,
        "pageup" | "pgup" => return 0x21,
        "pagedown" | "pgdn" => return 0x22,
        "numpadminus" | "num-" | "subtract" => return 0x6D,
        "numpadplus" | "num+" | "add" => return 0x6B,
        "numpadmul" | "num*" | "multiply" => return 0x6A,
        "numpaddiv" | "num/" | "divide" => return 0x6F,
        _ => {}
    }
    if let Some(rest) = l.strip_prefix('f') {
        if let Ok(n) = rest.parse::<i32>() {
            if (1..=24).contains(&n) {
                return 0x70 + (n - 1);
            }
        }
    }
    if let Some(hex) = l.strip_prefix("0x") {
        if let Ok(n) = i32::from_str_radix(hex, 16) {
            if (0..=254).contains(&n) {
                return n;
            }
        }
    }
    if let Ok(n) = l.parse::<i32>() {
        if (0..=254).contains(&n) {
            return n;
        }
    }
    fallback
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn qol_round_trip_preserves_values_and_extras() {
        let mut cfg = PrQolConfig::bugfixes_only();
        cfg.interp_ms = 280;
        cfg.pacer_mode = 1;
        cfg.render_ahead_limit = 1;
        cfg.fix_dropped_taps = false;
        cfg.fix_axis_quantization = false;
        cfg.net_interp_fix = true;
        cfg.force_lan_rate = true;
        cfg.net_socket_tuning = true;
        cfg.net_qos_priority = true;
        cfg.fix_remote_soldier_interp = true;
        cfg.infantry_interp_mode = 2;
        cfg.infantry_interp_max_ms = 360;
        cfg.fix_remote_turret_interp = true;
        cfg.fix_remote_vehicle_interp = true;
        cfg.fix_remote_projectile_interp = true;
        cfg.remote_weapon_deviation = true;
        cfg.fix_recoil_replay = true;
        cfg.recoil_snap_smooth_ms = 50;
        cfg.pos_snap_smooth_ms = 60;
        cfg.fix_replay_prev_transform = true;
        cfg.fix_soldier_collision_sync = true;
        cfg.fix_interp_time_precision = false;
        cfg.fix_frame_interp_guards = false;
        cfg.fix_joystick_freeze = false;
        cfg.hardware_cursor = 1;
        cfg.fix_global_time_precision = false;
        cfg.anisotropy = 8;
        cfg.aniso_lod_bias = -0.35;
        cfg.msaa_atoc = true;
        cfg.fix_audio_doppler = false;
        cfg.audio_hotplug = false;
        cfg.audio_render_listener = true;
        cfg.audio_max_voices = 96;
        cfg.audio_hrtf = 2;
        cfg.audio_hrtf_id = 1;
        cfg.audio_eax = true;
        cfg.audio_limiter = true;
        cfg.borderless = true;
        cfg.unfocused_volume = 0.25;
        cfg.loading_volume = 0.40;
        cfg.earplugs_key = 0x77;
        cfg.earplugs_volume = 0.20;
        cfg.zoom_sens_scale = true;
        cfg.zoom_sens_coeff = 1.33;
        cfg.ads_sens_scale = 0.75;
        cfg.extra_lines.push("custom_qol=99".to_string());
        let text = cfg.serialize();
        let parsed = PrQolConfig::parse(&text);
        assert_eq!(parsed, cfg);
        // Legacy removed keys should be silently dropped rather than preserved in extra_lines.
        let legacy = PrQolConfig::parse("ultrawide_fov = 1\ncustom_qol = 42\n");
        assert_eq!(legacy.extra_lines, vec!["custom_qol = 42".to_string()]);
        assert!(!legacy.serialize().contains("ultrawide_fov"));
    }

    #[test]
    fn qol_clamps_interp_and_volume() {
        let parsed = PrQolConfig::parse(
            "interp_ms = 10\nextrap_ms = 5000\nunfocused_volume = 2.5\nrecoil_snap_smooth_ms = 5\n",
        );
        assert_eq!(parsed.interp_ms, 50);
        assert_eq!(PrQolConfig::parse("interp_ms = 900\n").interp_ms, 420);
        assert_eq!(PrQolConfig::parse("infantry_interp_mode = adaptive\n").infantry_interp_mode, 2);
        assert_eq!(PrQolConfig::parse("infantry_interp_max_ms = 900\n").infantry_interp_max_ms, 420);
        assert_eq!(PrQolConfig::parse("infantry_interp_max_ms = 50\n").infantry_interp_max_ms, 100);
        assert_eq!(PrQolConfig::parse("pos_snap_smooth_ms = 5\n").pos_snap_smooth_ms, 10);
        assert_eq!(PrQolConfig::parse("pos_snap_smooth_ms = 500\n").pos_snap_smooth_ms, 150);
        assert_eq!(PrQolConfig::parse("pos_snap_smooth_ms = 0\n").pos_snap_smooth_ms, 0);
        assert_eq!(parsed.extrap_ms, 1200);
        assert_eq!(parsed.recoil_snap_smooth_ms, 10);
        assert_eq!(PrQolConfig::parse("recoil_snap_smooth_ms = 500\n").recoil_snap_smooth_ms, 150);
        assert_eq!(PrQolConfig::parse("recoil_snap_smooth_ms = 0\n").recoil_snap_smooth_ms, 0);
        assert!((parsed.unfocused_volume - 1.0).abs() < 1e-6);
        let preserve = PrQolConfig::parse("interp_ms = 0\nextrap_ms = 0\npacer_mode = latent_vsync\nhardware_cursor = on\n");
        assert_eq!(preserve.interp_ms, 0);
        assert_eq!(preserve.extrap_ms, 0);
        assert_eq!(preserve.pacer_mode, 2);
        assert_eq!(preserve.hardware_cursor, 1);
        assert_eq!(PrQolConfig::parse("hardware_cursor = auto\n").hardware_cursor, -1);
        assert_eq!(PrQolConfig::parse("hardware_cursor = off\n").hardware_cursor, 0);
    }

    #[test]
    fn qol_network_options_default_off() {
        assert!(PrQolConfig::recommended().fix_remote_soldier_interp);
        assert_eq!(PrQolConfig::recommended().infantry_interp_mode, 0);
        assert_eq!(PrQolConfig::recommended().infantry_interp_max_ms, 320);
        assert!(PrQolConfig::recommended().fix_remote_turret_interp);
        assert!(PrQolConfig::recommended().fix_recoil_replay);
        assert_eq!(PrQolConfig::recommended().recoil_snap_smooth_ms, 35);
        assert_eq!(PrQolConfig::recommended().pos_snap_smooth_ms, 45);
        assert!(!PrQolConfig::bugfixes_only().fix_remote_soldier_interp);
        assert_eq!(PrQolConfig::bugfixes_only().infantry_interp_mode, 0);
        assert!(!PrQolConfig::bugfixes_only().fix_remote_turret_interp);
        assert!(!PrQolConfig::bugfixes_only().fix_recoil_replay);
        assert_eq!(PrQolConfig::bugfixes_only().recoil_snap_smooth_ms, 0);
        assert_eq!(PrQolConfig::bugfixes_only().pos_snap_smooth_ms, 0);
        for cfg in [PrQolConfig::recommended(), PrQolConfig::bugfixes_only(), PrQolConfig::disabled()] {
            assert!(!cfg.borderless);
            assert!(!cfg.net_interp_fix);
            assert!(!cfg.force_lan_rate);
            assert!(!cfg.net_socket_tuning);
            assert!(!cfg.net_qos_priority);
            assert!(!cfg.fix_remote_vehicle_interp);
            assert!(!cfg.fix_remote_projectile_interp);
            assert!(!cfg.remote_weapon_deviation);
            assert!(!cfg.fix_replay_prev_transform);
            assert!(!cfg.fix_soldier_collision_sync);
            assert_eq!(cfg.anisotropy, 0);
            assert!(!cfg.msaa_atoc);
            assert_eq!(cfg.shadow_map_size, 0);
            assert!(!cfg.shadow_stabilize);
            assert_eq!(cfg.audio_hrtf, 0);
            assert!(!cfg.audio_eax);
        }
    }

    #[test]
    fn qol_strips_utf8_bom_on_first_line() {
        let parsed = PrQolConfig::parse("\u{FEFF}enabled = 0\nraw_input = 0\n");
        assert!(!parsed.enabled);
        assert!(!parsed.raw_input);
        assert!(parsed.extra_lines.is_empty());
    }
}
