use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=Cargo.toml");
    println!("cargo:rerun-if-changed=build.rs");

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if target_os != "windows" {
        return;
    }

    let version = env::var("CARGO_PKG_VERSION").unwrap_or_else(|_| "0.2.2".to_string());
    let parts: Vec<u32> = version
        .split('.')
        .take(3)
        .map(|p| p.parse::<u32>().unwrap_or(0))
        .collect();
    let maj = parts.first().copied().unwrap_or(0);
    let min = parts.get(1).copied().unwrap_or(0);
    let pat = parts.get(2).copied().unwrap_or(0);

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR not set"));
    let rc_path = out_dir.join("manager_ver.rc");
    let res_path = out_dir.join("manager_ver.o");

    let rc_content = format!(
        r#"#include <winver.h>
VS_VERSION_INFO VERSIONINFO
FILEVERSION {maj},{min},{pat},0
PRODUCTVERSION {maj},{min},{pat},0
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_APP
FILESUBTYPE 0x0L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "PR Opti Project\0"
      VALUE "FileDescription", "PR Opti Manager - Installer & Configurator for PR:BF2\0"
      VALUE "FileVersion", "{version}\0"
      VALUE "InternalName", "pr-opti-manager\0"
      VALUE "LegalCopyright", "MIT License\0"
      VALUE "OriginalFilename", "pr-opti-manager-windows-x64.exe\0"
      VALUE "ProductName", "PR:BF2 Performance & QoL Suite\0"
      VALUE "ProductVersion", "{version}\0"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x0409, 1200
  END
END
"#,
        maj = maj,
        min = min,
        pat = pat,
        version = version
    );

    if fs::write(&rc_path, rc_content).is_err() {
        return;
    }

    let target_env = env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default();
    if target_env == "gnu" {
        for tool in ["x86_64-w64-mingw32-windres", "windres"] {
            if let Ok(status) = Command::new(tool)
                .arg(&rc_path)
                .arg("-O")
                .arg("coff")
                .arg("-o")
                .arg(&res_path)
                .status()
            {
                if status.success() {
                    println!("cargo:rustc-link-arg={}", res_path.display());
                    return;
                }
            }
        }
    } else if target_env == "msvc" {
        let msvc_res = out_dir.join("manager_ver.res");
        if let Ok(status) = Command::new("rc.exe")
            .arg("/fo")
            .arg(&msvc_res)
            .arg(&rc_path)
            .status()
        {
            if status.success() {
                println!("cargo:rustc-link-arg={}", msvc_res.display());
            }
        }
    }
}
