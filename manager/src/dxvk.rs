use std::collections::BTreeMap;
use std::io::Read;
use std::path::Path;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use flate2::read::GzDecoder;

use crate::constants::{
    APP_NAME, APP_VERSION, DLL_D3D9, DLL_D3D9_CHAIN, DLL_D3D9_DXVK, DLL_PR_OPTI, DLL_PR_QOL,
    DXVK_CONF_FILE_NAME, DXVK_MANAGED_MARKER, DXVK_VERSION, STATE_FILE_NAME,
    UPDATE_CACHE_FILE_NAME,
};
use crate::detect::{find_file_ci, inspect_game_dir, is_prbf2_running, is_propti_d3d9_loader_file};
use crate::hash::{sha256_bytes, sha256_file};
use crate::installer::{load_state_result, resolve_target_path, save_state, InstalledState};
use crate::manifest::CompatibleTarget;
use crate::platform::{probe_dir_writable, read_text_lossy, remove_file_safe, rename_safe, write_atomic};

const MAX_TARBALL_DOWNLOAD_BYTES: u64 = 32 * 1024 * 1024;
const MAX_TAR_DECOMPRESSED_BYTES: u64 = 64 * 1024 * 1024;
const IMAGE_FILE_MACHINE_I386: u16 = 0x014C;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct VulkanAdapterInfo {
    pub name: String,
    pub api_major: u32,
    pub api_minor: u32,
    pub api_patch: u32,
    pub is_integrated: bool,
    pub is_discrete: bool,
    pub is_cpu: bool,
    pub has_gpl: bool,
    pub has_maintenance5: bool,
}

impl VulkanAdapterInfo {
    pub fn api_version_string(&self) -> String {
        format!("{}.{}.{}", self.api_major, self.api_minor, self.api_patch)
    }

    pub fn supports_vulkan_1_3(&self) -> bool {
        self.api_major > 1 || (self.api_major == 1 && self.api_minor >= 3)
    }
}

#[allow(dead_code)]
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum VulkanSupportStatus {
    /// Vulkan 1.3+, VK_KHR_maintenance5, and VK_EXT_graphics_pipeline_library supported (recommended).
    Eligible { adapter: VulkanAdapterInfo },
    /// Vulkan 1.3+ and VK_KHR_maintenance5 supported, but without GPL (minor first-load shader stutter).
    EligibleNoGpl { adapter: VulkanAdapterInfo },
    /// Vulkan 1.3+ supported, but missing VK_KHR_maintenance5 required by DXVK 2.7.1.
    MissingMaintenance5 { best: VulkanAdapterInfo },
    /// Vulkan driver found, but best GPU is below Vulkan 1.3.
    UnsupportedVersion { best: VulkanAdapterInfo },
    /// No Vulkan 1.3 loader or no Vulkan-capable physical device found.
    NoVulkanDriver { reason: String },
    /// Running on Linux where Wine/Proton already provides DXVK.
    LinuxNativeWine,
}

#[derive(Debug, Clone)]
pub struct VulkanPreflight {
    pub status: VulkanSupportStatus,
    pub adapters: Vec<VulkanAdapterInfo>,
}

impl VulkanPreflight {
    pub fn is_eligible(&self) -> bool {
        matches!(
            self.status,
            VulkanSupportStatus::Eligible { .. } | VulkanSupportStatus::EligibleNoGpl { .. }
        )
    }

    #[allow(dead_code)]
    pub fn is_recommended_for_igpu(&self) -> bool {
        match &self.status {
            VulkanSupportStatus::Eligible { adapter }
            | VulkanSupportStatus::EligibleNoGpl { adapter } => adapter.is_integrated,
            _ => false,
        }
    }

    pub fn summary_line(&self) -> String {
        match &self.status {
            VulkanSupportStatus::Eligible { adapter } => format!(
                "Vulkan {} + GPL supported ({})",
                adapter.api_version_string(),
                adapter.name
            ),
            VulkanSupportStatus::EligibleNoGpl { adapter } => format!(
                "Vulkan {} supported without GPL ({} — minor first-load shader stutter expected)",
                adapter.api_version_string(),
                adapter.name
            ),
            VulkanSupportStatus::MissingMaintenance5 { best } => format!(
                "Vulkan {} found on {}, but missing VK_KHR_maintenance5 (required by DXVK {}; update GPU driver)",
                best.api_version_string(),
                best.name,
                DXVK_VERSION
            ),
            VulkanSupportStatus::UnsupportedVersion { best } => format!(
                "Vulkan {} found on {}, but DXVK {} requires Vulkan 1.3+",
                best.api_version_string(),
                best.name,
                DXVK_VERSION
            ),
            VulkanSupportStatus::NoVulkanDriver { reason } => {
                format!("Vulkan unavailable: {}", reason)
            }
            VulkanSupportStatus::LinuxNativeWine => {
                "Linux/Wine host — Wine/Proton already provides DXVK natively".to_string()
            }
        }
    }
}

#[allow(dead_code)]
fn select_vulkan_status(adapters: &[VulkanAdapterInfo]) -> VulkanSupportStatus {
    let best = adapters
        .iter()
        .filter(|a| !a.is_cpu)
        .max_by_key(|a| {
            (
                a.supports_vulkan_1_3(),
                a.has_maintenance5,
                a.has_gpl,
                a.is_discrete,
                a.api_major,
                a.api_minor,
                a.api_patch,
            )
        });
    match best {
        None => VulkanSupportStatus::NoVulkanDriver {
            reason: if adapters.iter().any(|a| a.is_cpu) {
                "Only CPU software Vulkan device found (hardware GPU required for DXVK)".to_string()
            } else {
                "No Vulkan-capable GPU was reported by the driver".to_string()
            },
        },
        Some(adapter)
            if adapter.supports_vulkan_1_3() && adapter.has_maintenance5 && adapter.has_gpl =>
        {
            VulkanSupportStatus::Eligible {
                adapter: adapter.clone(),
            }
        }
        Some(adapter) if adapter.supports_vulkan_1_3() && adapter.has_maintenance5 => {
            VulkanSupportStatus::EligibleNoGpl {
                adapter: adapter.clone(),
            }
        }
        Some(best) if best.supports_vulkan_1_3() => VulkanSupportStatus::MissingMaintenance5 {
            best: best.clone(),
        },
        Some(best) => VulkanSupportStatus::UnsupportedVersion { best: best.clone() },
    }
}

pub fn probe_vulkan_support() -> VulkanPreflight {
    #[cfg(windows)]
    {
        windows_vulkan::probe_vulkan_support_windows()
    }
    #[cfg(not(windows))]
    {
        VulkanPreflight {
            status: VulkanSupportStatus::LinuxNativeWine,
            adapters: Vec::new(),
        }
    }
}

#[cfg(windows)]
mod windows_vulkan {
    use super::*;
    use std::ffi::{c_char, c_void, CStr};
    use std::ptr;

    type Hmodule = *mut c_void;
    type Farproc = *const c_void;
    type VkInstance = *mut c_void;
    type VkPhysicalDevice = *mut c_void;
    type VkResult = i32;

    const VK_SUCCESS: VkResult = 0;
    const VK_INCOMPLETE: VkResult = 5;
    const VK_STRUCTURE_TYPE_APPLICATION_INFO: u32 = 0;
    const VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO: u32 = 1;
    const VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: u32 = 1;
    const VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: u32 = 2;
    const VK_PHYSICAL_DEVICE_TYPE_CPU: u32 = 4;
    const LOAD_LIBRARY_SEARCH_SYSTEM32: u32 = 0x0000_0800;

    const fn vk_make_api_version(variant: u32, major: u32, minor: u32, patch: u32) -> u32 {
        (variant << 29) | (major << 22) | (minor << 12) | patch
    }

    const fn vk_api_version_major(v: u32) -> u32 {
        (v >> 22) & 0x7F
    }

    const fn vk_api_version_minor(v: u32) -> u32 {
        (v >> 12) & 0x3FF
    }

    const fn vk_api_version_patch(v: u32) -> u32 {
        v & 0xFFF
    }

    const VK_API_VERSION_1_3: u32 = vk_make_api_version(0, 1, 3, 0);

    #[repr(C)]
    struct VkApplicationInfo {
        s_type: u32,
        p_next: *const c_void,
        p_application_name: *const c_char,
        application_version: u32,
        p_engine_name: *const c_char,
        engine_version: u32,
        api_version: u32,
    }

    #[repr(C)]
    struct VkInstanceCreateInfo {
        s_type: u32,
        p_next: *const c_void,
        flags: u32,
        p_application_info: *const VkApplicationInfo,
        enabled_layer_count: u32,
        pp_enabled_layer_names: *const *const c_char,
        enabled_extension_count: u32,
        pp_enabled_extension_names: *const *const c_char,
    }

    #[repr(C, align(8))]
    struct VkPhysicalDevicePropertiesRaw {
        api_version: u32,
        driver_version: u32,
        vendor_id: u32,
        device_id: u32,
        device_type: u32,
        device_name: [u8; 256],
        pipeline_cache_uuid: [u8; 16],
        _limits_and_sparse: [u8; 1024],
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct VkExtensionProperties {
        extension_name: [u8; 256],
        spec_version: u32,
    }

    type PfnVkGetInstanceProcAddr =
        unsafe extern "system" fn(VkInstance, *const c_char) -> *const c_void;
    type PfnVkEnumerateInstanceVersion = unsafe extern "system" fn(*mut u32) -> VkResult;
    type PfnVkCreateInstance = unsafe extern "system" fn(
        *const VkInstanceCreateInfo,
        *const c_void,
        *mut VkInstance,
    ) -> VkResult;
    type PfnVkDestroyInstance = unsafe extern "system" fn(VkInstance, *const c_void);
    type PfnVkEnumeratePhysicalDevices =
        unsafe extern "system" fn(VkInstance, *mut u32, *mut VkPhysicalDevice) -> VkResult;
    type PfnVkGetPhysicalDeviceProperties =
        unsafe extern "system" fn(VkPhysicalDevice, *mut VkPhysicalDevicePropertiesRaw);
    type PfnVkEnumerateDeviceExtensionProperties = unsafe extern "system" fn(
        VkPhysicalDevice,
        *const c_char,
        *mut u32,
        *mut VkExtensionProperties,
    ) -> VkResult;

    #[link(name = "kernel32")]
    extern "system" {
        fn LoadLibraryExW(lpLibFileName: *const u16, hFile: *mut c_void, dwFlags: u32) -> Hmodule;
        fn LoadLibraryW(lpLibFileName: *const u16) -> Hmodule;
        fn GetProcAddress(hModule: Hmodule, lpProcName: *const c_char) -> Farproc;
        fn FreeLibrary(hLibModule: Hmodule) -> i32;
    }

    struct LibGuard(Hmodule);
    impl Drop for LibGuard {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe {
                    let _ = FreeLibrary(self.0);
                }
            }
        }
    }

    struct InstanceGuard {
        instance: VkInstance,
        destroy: Option<PfnVkDestroyInstance>,
    }
    impl Drop for InstanceGuard {
        fn drop(&mut self) {
            if !self.instance.is_null() {
                if let Some(destroy_fn) = self.destroy {
                    unsafe {
                        destroy_fn(self.instance, ptr::null());
                    }
                }
            }
        }
    }

    fn c_buf_to_string(buf: &[u8]) -> String {
        let len = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
        String::from_utf8_lossy(&buf[..len]).trim().to_string()
    }

    fn no_driver(reason: impl Into<String>) -> VulkanPreflight {
        VulkanPreflight {
            status: VulkanSupportStatus::NoVulkanDriver {
                reason: reason.into(),
            },
            adapters: Vec::new(),
        }
    }

    pub fn probe_vulkan_support_windows() -> VulkanPreflight {
        unsafe {
            let dll_name: Vec<u16> = "vulkan-1.dll\0".encode_utf16().collect();
            let mut hmod = LoadLibraryExW(
                dll_name.as_ptr(),
                ptr::null_mut(),
                LOAD_LIBRARY_SEARCH_SYSTEM32,
            );
            if hmod.is_null() {
                hmod = LoadLibraryW(dll_name.as_ptr());
            }
            if hmod.is_null() {
                return no_driver("vulkan-1.dll not found (install/update your GPU driver)");
            }
            let _lib_guard = LibGuard(hmod);

            let raw_get_proc =
                GetProcAddress(hmod, b"vkGetInstanceProcAddr\0".as_ptr() as *const c_char);
            if raw_get_proc.is_null() {
                return no_driver("vulkan-1.dll does not export vkGetInstanceProcAddr");
            }
            let get_proc: PfnVkGetInstanceProcAddr = std::mem::transmute(raw_get_proc);

            // Check loader/instance version >= 1.3
            let raw_enum_ver = get_proc(
                ptr::null_mut(),
                b"vkEnumerateInstanceVersion\0".as_ptr() as *const c_char,
            );
            if raw_enum_ver.is_null() {
                return no_driver("Vulkan loader is 1.0 (requires Vulkan 1.3+ GPU driver)");
            }
            let enum_ver: PfnVkEnumerateInstanceVersion = std::mem::transmute(raw_enum_ver);
            let mut loader_ver: u32 = 0;
            if enum_ver(&mut loader_ver) != VK_SUCCESS {
                return no_driver("vkEnumerateInstanceVersion failed");
            }
            if loader_ver < VK_API_VERSION_1_3 {
                return no_driver(format!(
                    "Vulkan loader is {}.{}.{} (DXVK 2.7 requires Vulkan 1.3+)",
                    vk_api_version_major(loader_ver),
                    vk_api_version_minor(loader_ver),
                    vk_api_version_patch(loader_ver)
                ));
            }

            let raw_create = get_proc(
                ptr::null_mut(),
                b"vkCreateInstance\0".as_ptr() as *const c_char,
            );
            if raw_create.is_null() {
                return no_driver("Vulkan loader is missing vkCreateInstance");
            }
            let create_instance: PfnVkCreateInstance = std::mem::transmute(raw_create);

            let app_info = VkApplicationInfo {
                s_type: VK_STRUCTURE_TYPE_APPLICATION_INFO,
                p_next: ptr::null(),
                p_application_name: b"PR Opti Manager\0".as_ptr() as *const c_char,
                application_version: 1,
                p_engine_name: b"PR Opti Manager\0".as_ptr() as *const c_char,
                engine_version: 1,
                api_version: VK_API_VERSION_1_3,
            };
            let create_info = VkInstanceCreateInfo {
                s_type: VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                p_next: ptr::null(),
                flags: 0,
                p_application_info: &app_info,
                enabled_layer_count: 0,
                pp_enabled_layer_names: ptr::null(),
                enabled_extension_count: 0,
                pp_enabled_extension_names: ptr::null(),
            };

            let mut instance: VkInstance = ptr::null_mut();
            let res = create_instance(&create_info, ptr::null(), &mut instance);
            if res != VK_SUCCESS || instance.is_null() {
                return no_driver(format!(
                    "vkCreateInstance failed (VkResult={})",
                    res
                ));
            }

            let raw_destroy = get_proc(
                instance,
                b"vkDestroyInstance\0".as_ptr() as *const c_char,
            );
            let destroy_fn: Option<PfnVkDestroyInstance> = if raw_destroy.is_null() {
                None
            } else {
                Some(std::mem::transmute(raw_destroy))
            };
            let _inst_guard = InstanceGuard {
                instance,
                destroy: destroy_fn,
            };

            let raw_enum_devs = get_proc(
                instance,
                b"vkEnumeratePhysicalDevices\0".as_ptr() as *const c_char,
            );
            let raw_get_props = get_proc(
                instance,
                b"vkGetPhysicalDeviceProperties\0".as_ptr() as *const c_char,
            );
            let raw_enum_exts = get_proc(
                instance,
                b"vkEnumerateDeviceExtensionProperties\0".as_ptr() as *const c_char,
            );
            if raw_enum_devs.is_null() || raw_get_props.is_null() || raw_enum_exts.is_null() {
                return no_driver("Vulkan loader missing physical device enumeration entry points");
            }
            let enum_devs: PfnVkEnumeratePhysicalDevices = std::mem::transmute(raw_enum_devs);
            let get_props: PfnVkGetPhysicalDeviceProperties = std::mem::transmute(raw_get_props);
            let enum_exts: PfnVkEnumerateDeviceExtensionProperties =
                std::mem::transmute(raw_enum_exts);

            let mut dev_count: u32 = 0;
            let count_res = enum_devs(instance, &mut dev_count, ptr::null_mut());
            if (count_res != VK_SUCCESS && count_res != VK_INCOMPLETE) || dev_count == 0 {
                return no_driver("No Vulkan physical devices found");
            }
            dev_count = dev_count.min(64);

            let mut devs = vec![ptr::null_mut(); dev_count as usize];
            let list_res = enum_devs(instance, &mut dev_count, devs.as_mut_ptr());
            if list_res != VK_SUCCESS && list_res != VK_INCOMPLETE {
                return no_driver(format!(
                    "vkEnumeratePhysicalDevices failed (VkResult={})",
                    list_res
                ));
            }
            devs.truncate(dev_count as usize);

            let mut adapters = Vec::with_capacity(devs.len());
            for dev in devs {
                if dev.is_null() {
                    continue;
                }
                let mut props: VkPhysicalDevicePropertiesRaw = std::mem::zeroed();
                get_props(dev, &mut props);

                let name = c_buf_to_string(&props.device_name);
                let api_major = vk_api_version_major(props.api_version);
                let api_minor = vk_api_version_minor(props.api_version);
                let api_patch = vk_api_version_patch(props.api_version);
                let is_integrated = props.device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
                let is_discrete = props.device_type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
                let is_cpu = props.device_type == VK_PHYSICAL_DEVICE_TYPE_CPU;

                let mut has_gpl = false;
                let mut has_maintenance5 = false;
                let mut ext_count: u32 = 0;
                if enum_exts(dev, ptr::null(), &mut ext_count, ptr::null_mut()) == VK_SUCCESS
                    && ext_count > 0
                {
                    ext_count = ext_count.min(8192);
                    let mut exts = vec![
                        VkExtensionProperties {
                            extension_name: [0u8; 256],
                            spec_version: 0,
                        };
                        ext_count as usize
                    ];
                    let ext_res = enum_exts(dev, ptr::null(), &mut ext_count, exts.as_mut_ptr());
                    if ext_res == VK_SUCCESS || ext_res == VK_INCOMPLETE {
                        exts.truncate(ext_count as usize);
                        for ext in &exts {
                            if let Ok(cstr) = CStr::from_bytes_until_nul(&ext.extension_name) {
                                match cstr.to_bytes() {
                                    b"VK_EXT_graphics_pipeline_library" => has_gpl = true,
                                    b"VK_KHR_maintenance5" => has_maintenance5 = true,
                                    _ => {}
                                }
                                if has_gpl && has_maintenance5 {
                                    break;
                                }
                            }
                        }
                    }
                }

                adapters.push(VulkanAdapterInfo {
                    name: if name.is_empty() {
                        "Unknown Vulkan GPU".to_string()
                    } else {
                        name
                    },
                    api_major,
                    api_minor,
                    api_patch,
                    is_integrated,
                    is_discrete,
                    is_cpu,
                    has_gpl,
                    has_maintenance5,
                });
            }

            let status = select_vulkan_status(&adapters);
            VulkanPreflight { status, adapters }
        }
    }
}

/// Validate that `bytes` is a 32-bit x86 Windows PE binary (`MZ` + `PE\0\0` + `Machine == 0x014C`).
fn validate_x86_pe_dll(bytes: &[u8]) -> Result<(), String> {
    if bytes.len() < 0x40 || &bytes[0..2] != b"MZ" {
        return Err("Extracted d3d9.dll does not have a valid MZ/PE header".to_string());
    }
    let e_lfanew = u32::from_le_bytes([bytes[0x3C], bytes[0x3D], bytes[0x3E], bytes[0x3F]]) as usize;
    let pe_end = e_lfanew
        .checked_add(6)
        .ok_or_else(|| "Invalid PE header offset in extracted d3d9.dll".to_string())?;
    if pe_end > bytes.len() || &bytes[e_lfanew..e_lfanew + 4] != b"PE\0\0" {
        return Err("Extracted d3d9.dll does not have a valid PE signature".to_string());
    }
    let machine = u16::from_le_bytes([bytes[e_lfanew + 4], bytes[e_lfanew + 5]]);
    if machine != IMAGE_FILE_MACHINE_I386 {
        return Err(format!(
            "Extracted d3d9.dll is not 32-bit x86 (PE Machine=0x{:04X}, expected 0x{:04X})",
            machine, IMAGE_FILE_MACHINE_I386
        ));
    }
    Ok(())
}

fn parse_tar_str(field: &[u8]) -> String {
    let end = field.iter().position(|&b| b == 0).unwrap_or(field.len());
    String::from_utf8_lossy(&field[..end]).to_string()
}

fn parse_tar_size(field: &[u8]) -> Result<u64, String> {
    if field.is_empty() {
        return Ok(0);
    }
    // GNU base-256 size encoding (high bit set on first byte)
    if (field[0] & 0x80) != 0 {
        let mut val: u64 = (field[0] & 0x7F) as u64;
        for &b in &field[1..] {
            val = val
                .checked_shl(8)
                .ok_or_else(|| "Tar entry size overflow".to_string())?
                | (b as u64);
        }
        return Ok(val);
    }
    let end = field.iter().position(|&b| b == 0).unwrap_or(field.len());
    let s = std::str::from_utf8(&field[..end])
        .map_err(|_| "Invalid UTF-8 in tar size field".to_string())?
        .trim();
    if s.is_empty() {
        return Ok(0);
    }
    u64::from_str_radix(s, 8).map_err(|e| format!("Invalid octal tar size '{}': {}", s, e))
}

/// Pure-Rust extractor for `x32/d3d9.dll` from an official DXVK `.tar.gz` release archive.
pub fn extract_dxvk_d3d9_from_tar_gz(tar_gz_bytes: &[u8]) -> Result<Vec<u8>, String> {
    let decoder = GzDecoder::new(tar_gz_bytes);
    let mut tar_bytes = Vec::new();
    decoder
        .take(MAX_TAR_DECOMPRESSED_BYTES.saturating_add(1))
        .read_to_end(&mut tar_bytes)
        .map_err(|e| format!("Failed decompressing DXVK .tar.gz archive: {}", e))?;
    if tar_bytes.len() as u64 > MAX_TAR_DECOMPRESSED_BYTES {
        return Err(format!(
            "DXVK tar archive exceeds {} MiB decompressed limit",
            MAX_TAR_DECOMPRESSED_BYTES / (1024 * 1024)
        ));
    }

    let mut offset: usize = 0;
    let mut consecutive_zero_blocks = 0u8;

    while offset + 512 <= tar_bytes.len() {
        let header = &tar_bytes[offset..offset + 512];
        if header.iter().all(|&b| b == 0) {
            consecutive_zero_blocks += 1;
            offset += 512;
            if consecutive_zero_blocks >= 2 {
                break;
            }
            continue;
        }
        consecutive_zero_blocks = 0;

        let name = parse_tar_str(&header[0..100]);
        let prefix = parse_tar_str(&header[345..500]);
        let full_path = if prefix.is_empty() {
            name
        } else {
            format!("{}/{}", prefix.trim_end_matches('/'), name)
        };
        let size_u64 = parse_tar_size(&header[124..136])?;
        let size = usize::try_from(size_u64)
            .map_err(|_| "Tar entry data size exceeds platform pointer width".to_string())?;
        let typeflag = header[156];
        let is_regular = typeflag == b'0' || typeflag == 0;

        let data_start = offset + 512;
        let data_end = data_start
            .checked_add(size)
            .ok_or_else(|| "Tar entry data size overflow".to_string())?;
        if data_end > tar_bytes.len() {
            return Err("Truncated DXVK tar archive".to_string());
        }

        let normalized = full_path
            .replace('\\', "/")
            .trim_start_matches("./")
            .trim_start_matches('/')
            .to_ascii_lowercase();

        if is_regular && (normalized == "x32/d3d9.dll" || normalized.ends_with("/x32/d3d9.dll")) {
            let dll = tar_bytes[data_start..data_end].to_vec();
            validate_x86_pe_dll(&dll)?;
            return Ok(dll);
        }

        let padded_size = size
            .checked_add(511)
            .ok_or_else(|| "Tar entry padded size overflow".to_string())?
            & !511;
        offset = data_start
            .checked_add(padded_size)
            .ok_or_else(|| "Tar offset overflow".to_string())?;
    }

    Err("Could not find x32/d3d9.dll inside DXVK .tar.gz archive".to_string())
}

/// Download an official DXVK `.tar.gz` release, optionally verify its SHA-256, extract `x32/d3d9.dll`,
/// and return `(dll_bytes, dll_sha256)`.
pub fn download_dxvk_d3d9(
    url: &str,
    expected_tarball_sha256: Option<&str>,
) -> Result<(Vec<u8>, String), String> {
    let trimmed_url = url.trim();
    if !trimmed_url.to_ascii_lowercase().starts_with("https://") {
        return Err(format!(
            "Refusing non-HTTPS DXVK download URL: {}",
            trimmed_url
        ));
    }

    let agent = ureq::AgentBuilder::new()
        .timeout_connect(Duration::from_secs(10))
        .timeout_read(Duration::from_secs(30))
        .user_agent(&format!("{}/{}", APP_NAME, APP_VERSION))
        .build();

    let resp = agent
        .get(trimmed_url)
        .call()
        .map_err(|e| format!("Failed downloading DXVK from {}: {}", trimmed_url, e))?;

    let mut tarball = Vec::new();
    resp.into_reader()
        .take(MAX_TARBALL_DOWNLOAD_BYTES.saturating_add(1))
        .read_to_end(&mut tarball)
        .map_err(|e| format!("Failed reading DXVK download stream: {}", e))?;
    if tarball.len() as u64 > MAX_TARBALL_DOWNLOAD_BYTES {
        return Err(format!(
            "DXVK download exceeds {} MiB limit",
            MAX_TARBALL_DOWNLOAD_BYTES / (1024 * 1024)
        ));
    }

    if let Some(exp) = expected_tarball_sha256.map(str::trim).filter(|s| !s.is_empty()) {
        let actual = sha256_bytes(&tarball);
        if !actual.eq_ignore_ascii_case(exp) {
            return Err(format!(
                "DXVK tarball SHA-256 mismatch! expected {}, got {}",
                exp, actual
            ));
        }
    }

    let dll_bytes = extract_dxvk_d3d9_from_tar_gz(&tarball)?;
    let dll_sha256 = sha256_bytes(&dll_bytes);
    Ok((dll_bytes, dll_sha256))
}

/// Render the PR Opti Manager-managed `dxvk.conf` tuned for PR:BF2 (D3D9 -> Vulkan).
pub fn render_managed_dxvk_conf() -> String {
    format!(
        "{marker}\n\
         # Opt-in DXVK configuration for Project Reality: BF2 (D3D9 -> Vulkan).\n\
         # Remove the first line above if you want PR Opti Manager to preserve your own custom dxvk.conf.\n\
         \n\
         # PRBF2.exe creates its window before Direct3DCreate9; late SetProcessDPIAware()\n\
         # causes Hi-DPI clipping/mismatch. Use Windows HIGHDPIAWARE compat flag for native Hi-DPI.\n\
         d3d9.dpiAware = False\n\
         d3d9.countLosableResources = False\n\
         # Only triggers in exclusive fullscreen; False causes an infinite 100ms Reset() hang loop.\n\
         d3d9.deviceLossOnFocusLoss = True\n",
        marker = DXVK_MANAGED_MARKER,
    )
}

/// Returns `true` if `path` exists and begins with `DXVK_MANAGED_MARKER`.
pub fn is_managed_dxvk_conf(path: &Path) -> bool {
    let Ok(text) = read_text_lossy(path) else {
        return false;
    };
    let trimmed = text.strip_prefix('\u{FEFF}').unwrap_or(&text);
    trimmed
        .lines()
        .next()
        .is_some_and(|line| line.trim_end() == DXVK_MANAGED_MARKER)
}

/// Update `dxvk.conf` in-place when `d3d9_dxvk.dll` is installed and `dxvk.conf` is manager-owned.
/// Returns `Ok(true)` if `dxvk.conf` was updated, `Ok(false)` if untouched or already up to date.
pub fn sync_managed_dxvk_conf(game_dir: &Path) -> Result<bool, String> {
    if find_file_ci(game_dir, DLL_D3D9_DXVK).is_none() {
        return Ok(false);
    }
    let Some(conf_path) = find_file_ci(game_dir, DXVK_CONF_FILE_NAME) else {
        return Ok(false);
    };
    if !is_managed_dxvk_conf(&conf_path) {
        return Ok(false);
    }
    let desired = render_managed_dxvk_conf();
    if let Ok(existing) = read_text_lossy(&conf_path) {
        if existing.strip_prefix('\u{FEFF}').unwrap_or(&existing) == desired {
            return Ok(false);
        }
    }
    write_atomic(&conf_path, desired.as_bytes())?;
    Ok(true)
}

/// Install `d3d9_dxvk.dll` (and managed `dxvk.conf` if absent/managed) into `game_dir`.
pub fn install_dxvk_bytes(
    game_dir: &Path,
    dll_bytes: &[u8],
    dll_sha256: &str,
    version: &str,
    manifest_targets: &[CompatibleTarget],
    allow_unverified_game: bool,
) -> Result<Vec<String>, String> {
    let check = inspect_game_dir(game_dir, manifest_targets);
    if !check.valid_dir {
        return Err(format!(
            "{} does not contain PRBF2.exe and RendDX9.dll",
            game_dir.display()
        ));
    }
    if !check.is_compatible() && !allow_unverified_game {
        return Err(
            "Unverified PRBF2.exe / RendDX9.dll binary version. Enable 'Allow unverified PR binary' in Diagnostics if you know this build is compatible."
                .to_string(),
        );
    }
    if is_prbf2_running(game_dir) {
        return Err(
            "PRBF2.exe appears to be running. Close the game before installing DXVK.".to_string(),
        );
    }
    if let Some(msg) = probe_dir_writable(game_dir).message() {
        return Err(msg.to_string());
    }
    validate_x86_pe_dll(dll_bytes)?;

    let mut log = Vec::new();
    let target_dll = resolve_target_path(game_dir, DLL_D3D9_DXVK);
    write_atomic(&target_dll, dll_bytes)?;
    log.push(format!(
        "Installed {} (DXVK v{}, {} bytes)",
        DLL_D3D9_DXVK,
        version,
        dll_bytes.len()
    ));

    let conf_path = resolve_target_path(game_dir, DXVK_CONF_FILE_NAME);
    if !conf_path.is_file() {
        write_atomic(&conf_path, render_managed_dxvk_conf().as_bytes())?;
        log.push(format!("Created managed {}", DXVK_CONF_FILE_NAME));
    } else if is_managed_dxvk_conf(&conf_path) {
        write_atomic(&conf_path, render_managed_dxvk_conf().as_bytes())?;
        log.push(format!("Updated managed {}", DXVK_CONF_FILE_NAME));
    } else {
        log.push(format!(
            "Preserved existing custom {} (not managed by {})",
            DXVK_CONF_FILE_NAME, APP_NAME
        ));
    }

    let prev_state = match load_state_result(game_dir) {
        Ok(st) => st,
        Err(w) => {
            log.push(format!("Warning: {} (creating fresh state for DXVK)", w));
            None
        }
    };
    let now_unix = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);

    let new_state = match prev_state {
        Some(mut st) => {
            st.dxvk_version = Some(version.to_string());
            st.installed_hashes
                .insert(DLL_D3D9_DXVK.to_string(), dll_sha256.to_string());
            st
        }
        None => {
            let mut installed_hashes = BTreeMap::new();
            installed_hashes.insert(DLL_D3D9_DXVK.to_string(), dll_sha256.to_string());
            InstalledState {
                schema_version: 2,
                version: version.to_string(),
                channel: None,
                opti_version: None,
                qol_version: None,
                openal_version: None,
                dxvk_version: Some(version.to_string()),
                opti_config_version: 0,
                qol_config_version: 0,
                installed_at_unix: now_unix,
                source_desc: format!("DXVK v{}", version),
                installed_hashes,
                memory_backup_sha256: None,
                openal_backup_sha256: None,
                chained_existing_d3d9: false,
                chained_d3d9_sha256: None,
            }
        }
    };
    save_state(game_dir, &new_state)?;

    if !check.d3d9_is_propti_loader {
        log.push(format!(
            "Note: PR Opti / PR QoL d3d9.dll loader is not installed yet — install PR Opti or PR QoL so {} is loaded by PRBF2.exe.",
            DLL_D3D9_DXVK
        ));
    }
    if check.d3d9_chain_is_reshade {
        log.push(
            "Warning: D3D9 ReShade detected in d3d9_chain.dll. ReShade D3D9 cannot chain through DXVK; disable D3D9 ReShade or use Vulkan ReShade if you experience startup issues."
                .to_string(),
        );
    }

    log.push(format!("DXVK v{} installation complete", version));
    Ok(log)
}

/// Uninstall `d3d9_dxvk.dll` and remove `dxvk.conf` only if it is manager-owned.
pub fn uninstall_dxvk(game_dir: &Path) -> Result<Vec<String>, String> {
    if !game_dir.is_dir() {
        return Err(format!("Directory does not exist: {}", game_dir.display()));
    }
    if is_prbf2_running(game_dir) {
        return Err(
            "PRBF2.exe appears to be running. Close the game before uninstalling DXVK.".to_string(),
        );
    }
    if let Some(msg) = probe_dir_writable(game_dir).message() {
        return Err(msg.to_string());
    }

    let mut log = Vec::new();
    if let Some(dll_path) = find_file_ci(game_dir, DLL_D3D9_DXVK) {
        remove_file_safe(&dll_path)?;
        log.push(format!("Removed {}", DLL_D3D9_DXVK));
    }

    if let Some(conf_path) = find_file_ci(game_dir, DXVK_CONF_FILE_NAME) {
        if is_managed_dxvk_conf(&conf_path) {
            remove_file_safe(&conf_path)?;
            log.push(format!("Removed managed {}", DXVK_CONF_FILE_NAME));
        } else {
            log.push(format!(
                "Preserved custom {} (not managed by {})",
                DXVK_CONF_FILE_NAME, APP_NAME
            ));
        }
    }

    let mut state = match load_state_result(game_dir) {
        Ok(st) => st,
        Err(w) => {
            log.push(format!("Warning: {}", w));
            None
        }
    };

    let opti_still_present = find_file_ci(game_dir, DLL_PR_OPTI).is_some()
        || state
            .as_ref()
            .and_then(|s| s.effective_opti_version())
            .is_some();
    let qol_still_present = find_file_ci(game_dir, DLL_PR_QOL).is_some()
        || state
            .as_ref()
            .and_then(|s| s.effective_qol_version())
            .is_some();
    let any_d3d9_remaining = opti_still_present || qol_still_present;

    if !any_d3d9_remaining {
        let mut removed_d3d9 = false;
        if let Some(d3d9_path) = find_file_ci(game_dir, DLL_D3D9) {
            let should_remove = match &state {
                Some(st) => {
                    let cur = sha256_file(&d3d9_path).ok();
                    st.installed_hashes
                        .get(DLL_D3D9)
                        .zip(cur.as_deref())
                        .is_some_and(|(exp, c)| exp.eq_ignore_ascii_case(c))
                        || is_propti_d3d9_loader_file(&d3d9_path)
                }
                None => is_propti_d3d9_loader_file(&d3d9_path),
            };
            if should_remove {
                remove_file_safe(&d3d9_path)?;
                removed_d3d9 = true;
                log.push(format!("Removed {}", DLL_D3D9));
            }
        }
        let mut restored_chain = false;
        if state.as_ref().is_some_and(|s| s.chained_existing_d3d9) {
            if let Some(chain_path) = find_file_ci(game_dir, DLL_D3D9_CHAIN) {
                let target = game_dir.join(DLL_D3D9);
                if !target.exists() {
                    rename_safe(&chain_path, &target)?;
                    restored_chain = true;
                    log.push(format!("Restored {} -> {}", DLL_D3D9_CHAIN, DLL_D3D9));
                }
            } else {
                restored_chain = true;
            }
        }
        if let Some(st) = state.as_mut() {
            if removed_d3d9 || find_file_ci(game_dir, DLL_D3D9).is_none() {
                st.installed_hashes.remove(DLL_D3D9);
            }
            if restored_chain {
                st.chained_existing_d3d9 = false;
                st.chained_d3d9_sha256 = None;
            }
        }
    }

    if let Some(st) = state.as_mut() {
        st.dxvk_version = None;
        st.installed_hashes.remove(DLL_D3D9_DXVK);
        let openal_still_managed = st.effective_openal_version().is_some();
        let any_remaining = any_d3d9_remaining
            || st.effective_opti_version().is_some()
            || st.effective_qol_version().is_some()
            || openal_still_managed;
        if !any_remaining {
            let state_path = game_dir.join(STATE_FILE_NAME);
            if state_path.is_file() {
                remove_file_safe(&state_path)?;
            }
            let cache_path = game_dir.join(UPDATE_CACHE_FILE_NAME);
            if cache_path.is_file() {
                let _ = remove_file_safe(&cache_path);
            }
        } else {
            st.version = st
                .opti_version
                .clone()
                .or_else(|| st.qol_version.clone())
                .or_else(|| st.openal_version.clone())
                .unwrap_or_default();
            save_state(game_dir, st)?;
        }
    }

    log.push("DXVK uninstall complete".to_string());
    Ok(log)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::installer::{inspect_install, load_state, ComponentHealth};
    use flate2::write::GzEncoder;
    use flate2::Compression;
    use std::fs;
    use std::io::Write;
    use std::path::PathBuf;

    fn make_temp_dir(label: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_dxvk_test_{}_{}", label, nanos));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn make_minimal_pe(machine: u16, extra: &[u8]) -> Vec<u8> {
        let mut buf = vec![0u8; 0x80];
        buf[0..2].copy_from_slice(b"MZ");
        let pe_off: u32 = 0x40;
        buf[0x3C..0x40].copy_from_slice(&pe_off.to_le_bytes());
        buf[0x40..0x44].copy_from_slice(b"PE\0\0");
        buf[0x44..0x46].copy_from_slice(&machine.to_le_bytes());
        buf.extend_from_slice(extra);
        buf
    }

    fn append_tar_entry(tar: &mut Vec<u8>, path: &str, data: &[u8]) {
        let mut header = [0u8; 512];
        let name_bytes = path.as_bytes();
        header[..name_bytes.len()].copy_from_slice(name_bytes);
        header[100..108].copy_from_slice(b"0000644\0");
        header[108..116].copy_from_slice(b"0000000\0");
        header[116..124].copy_from_slice(b"0000000\0");
        let size_oct = format!("{:011o}\0", data.len());
        header[124..136].copy_from_slice(size_oct.as_bytes());
        header[136..148].copy_from_slice(b"00000000000\0");
        header[148..156].copy_from_slice(b"        ");
        header[156] = b'0';
        header[257..263].copy_from_slice(b"ustar\0");
        header[263..265].copy_from_slice(b"00");
        let csum: u32 = header.iter().map(|&b| b as u32).sum();
        let csum_str = format!("{:06o}\0 ", csum);
        header[148..156].copy_from_slice(csum_str.as_bytes());

        tar.extend_from_slice(&header);
        tar.extend_from_slice(data);
        let rem = data.len() % 512;
        if rem != 0 {
            tar.resize(tar.len() + (512 - rem), 0);
        }
    }

    #[test]
    fn extracts_x32_d3d9_from_tar_gz_and_ignores_x64() {
        let x64_dll = make_minimal_pe(0x8664, b"x64-dxvk-payload");
        let x32_dll = make_minimal_pe(IMAGE_FILE_MACHINE_I386, b"x32-dxvk-payload");

        let mut tar = Vec::new();
        append_tar_entry(&mut tar, "dxvk-2.7.1/x64/d3d9.dll", &x64_dll);
        append_tar_entry(&mut tar, "dxvk-2.7.1/x32/d3d9.dll", &x32_dll);
        tar.extend_from_slice(&[0u8; 1024]);

        let mut gz = GzEncoder::new(Vec::new(), Compression::default());
        gz.write_all(&tar).unwrap();
        let tar_gz = gz.finish().unwrap();

        let extracted = extract_dxvk_d3d9_from_tar_gz(&tar_gz).unwrap();
        assert_eq!(extracted, x32_dll);
    }

    #[test]
    fn rejects_x64_pe_as_x32_d3d9() {
        let bad_dll = make_minimal_pe(0x8664, b"wrong-arch");
        let mut tar = Vec::new();
        append_tar_entry(&mut tar, "dxvk-2.7.1/x32/d3d9.dll", &bad_dll);
        tar.extend_from_slice(&[0u8; 1024]);

        let mut gz = GzEncoder::new(Vec::new(), Compression::default());
        gz.write_all(&tar).unwrap();
        let tar_gz = gz.finish().unwrap();

        let err = extract_dxvk_d3d9_from_tar_gz(&tar_gz).unwrap_err();
        assert!(err.contains("not 32-bit x86"));
    }

    #[test]
    fn render_and_detect_managed_dxvk_conf() {
        let dir = make_temp_dir("dxvk_conf");
        let conf_path = dir.join(DXVK_CONF_FILE_NAME);

        let managed = render_managed_dxvk_conf();
        assert!(managed.starts_with(DXVK_MANAGED_MARKER));
        assert!(managed.contains("d3d9.dpiAware = False"));
        assert!(managed.contains("d3d9.countLosableResources = False"));
        assert!(managed.contains("d3d9.deviceLossOnFocusLoss = True"));
        assert!(!managed.contains("d3d9.maxFrameLatency"));
        assert!(!managed.contains("dxvk.latencySleep"));
        fs::write(&conf_path, &managed).unwrap();
        assert!(is_managed_dxvk_conf(&conf_path));

        fs::write(&conf_path, "d3d9.maxFrameLatency = 2\n").unwrap();
        assert!(!is_managed_dxvk_conf(&conf_path));

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn install_and_uninstall_dxvk_managed_vs_custom_conf() {
        let dir = make_temp_dir("install_uninstall");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();

        let dll = make_minimal_pe(IMAGE_FILE_MACHINE_I386, b"d3d9.maxFrameLatency");
        let hash = sha256_bytes(&dll);

        // 1. Fresh install creates managed dxvk.conf and tracks state
        let log = install_dxvk_bytes(&dir, &dll, &hash, "2.7.1", &[], true).unwrap();
        assert!(dir.join(DLL_D3D9_DXVK).is_file());
        assert!(is_managed_dxvk_conf(&dir.join(DXVK_CONF_FILE_NAME)));
        assert!(log.iter().any(|l| l.contains("Created managed dxvk.conf")));

        let rep = inspect_install(&dir, None);
        assert!(matches!(
            rep.dxvk_health,
            ComponentHealth::UpToDate { ref version } if version == "2.7.1"
        ));

        // Legacy managed dxvk.conf is refreshed on sync
        fs::write(
            dir.join(DXVK_CONF_FILE_NAME),
            format!(
                "{}\nd3d9.maxFrameLatency = 1\ndxvk.latencySleep = True\nd3d9.deviceLossOnFocusLoss = False\n",
                DXVK_MANAGED_MARKER
            ),
        )
        .unwrap();
        assert!(sync_managed_dxvk_conf(&dir).unwrap());
        let synced = fs::read_to_string(dir.join(DXVK_CONF_FILE_NAME)).unwrap();
        assert!(synced.contains("d3d9.deviceLossOnFocusLoss = True"));
        assert!(synced.contains("d3d9.dpiAware = False"));
        assert!(!synced.contains("d3d9.maxFrameLatency"));
        assert!(!synced.contains("dxvk.latencySleep"));

        // Uninstall removes both d3d9_dxvk.dll and managed dxvk.conf, plus empty state
        uninstall_dxvk(&dir).unwrap();
        assert!(!dir.join(DLL_D3D9_DXVK).exists());
        assert!(!dir.join(DXVK_CONF_FILE_NAME).exists());
        assert!(load_state(&dir).is_none());

        // 2. Custom dxvk.conf is preserved on both install and uninstall
        fs::write(dir.join(DXVK_CONF_FILE_NAME), "# my custom dxvk.conf\nd3d9.maxFrameLatency = 3\n")
            .unwrap();
        install_dxvk_bytes(&dir, &dll, &hash, "2.7.1", &[], true).unwrap();
        assert!(!sync_managed_dxvk_conf(&dir).unwrap());
        assert_eq!(
            fs::read_to_string(dir.join(DXVK_CONF_FILE_NAME)).unwrap(),
            "# my custom dxvk.conf\nd3d9.maxFrameLatency = 3\n"
        );
        uninstall_dxvk(&dir).unwrap();
        assert!(!dir.join(DLL_D3D9_DXVK).exists());
        assert!(dir.join(DXVK_CONF_FILE_NAME).is_file());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn select_vulkan_status_requires_1_3_and_maintenance5_and_excludes_cpu() {
        let old_gpu = VulkanAdapterInfo {
            name: "Old GPU".to_string(),
            api_major: 1,
            api_minor: 2,
            api_patch: 198,
            is_integrated: false,
            is_discrete: true,
            is_cpu: false,
            has_gpl: false,
            has_maintenance5: false,
        };
        let cpu_sw = VulkanAdapterInfo {
            name: "llvmpipe".to_string(),
            api_major: 1,
            api_minor: 3,
            api_patch: 290,
            is_integrated: false,
            is_discrete: false,
            is_cpu: true,
            has_gpl: true,
            has_maintenance5: true,
        };
        // CPU software Vulkan driver must NOT override an older hardware GPU.
        assert!(matches!(
            select_vulkan_status(&[old_gpu.clone(), cpu_sw.clone()]),
            VulkanSupportStatus::UnsupportedVersion { .. }
        ));
        assert!(matches!(
            select_vulkan_status(&[cpu_sw]),
            VulkanSupportStatus::NoVulkanDriver { .. }
        ));

        let no_maint5 = VulkanAdapterInfo {
            name: "Old Driver GPU".to_string(),
            api_major: 1,
            api_minor: 3,
            api_patch: 250,
            is_integrated: false,
            is_discrete: true,
            is_cpu: false,
            has_gpl: true,
            has_maintenance5: false,
        };
        let maint5_preflight = VulkanPreflight {
            status: select_vulkan_status(&[old_gpu.clone(), no_maint5]),
            adapters: Vec::new(),
        };
        assert!(matches!(
            maint5_preflight.status,
            VulkanSupportStatus::MissingMaintenance5 { .. }
        ));
        assert!(!maint5_preflight.is_eligible());

        let igpu_no_gpl = VulkanAdapterInfo {
            name: "AMD Radeon 680M".to_string(),
            api_major: 1,
            api_minor: 3,
            api_patch: 270,
            is_integrated: true,
            is_discrete: false,
            is_cpu: false,
            has_gpl: false,
            has_maintenance5: true,
        };
        let no_gpl_preflight = VulkanPreflight {
            status: select_vulkan_status(&[old_gpu.clone(), igpu_no_gpl]),
            adapters: Vec::new(),
        };
        assert!(matches!(
            no_gpl_preflight.status,
            VulkanSupportStatus::EligibleNoGpl { .. }
        ));
        assert!(no_gpl_preflight.is_eligible());

        let igpu_gpl = VulkanAdapterInfo {
            name: "AMD Radeon 780M".to_string(),
            api_major: 1,
            api_minor: 3,
            api_patch: 280,
            is_integrated: true,
            is_discrete: false,
            is_cpu: false,
            has_gpl: true,
            has_maintenance5: true,
        };
        let status = select_vulkan_status(&[old_gpu, igpu_gpl]);
        let preflight = VulkanPreflight {
            status,
            adapters: Vec::new(),
        };
        assert!(preflight.is_eligible());
        assert!(preflight.is_recommended_for_igpu());
    }
}
