use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=Cargo.toml");
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed=assets/icon/pr-opti-manager.ico");

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if target_os != "windows" {
        return;
    }

    let version = env::var("CARGO_PKG_VERSION").unwrap_or_else(|_| "0.4.6-beta.1".to_string());
    let core_version = version.split('-').next().unwrap_or(&version);
    let parts: Vec<u32> = core_version
        .split('.')
        .take(3)
        .map(|p| p.parse::<u32>().unwrap_or(0))
        .collect();
    let maj = parts.first().copied().unwrap_or(0);
    let min = parts.get(1).copied().unwrap_or(0);
    let pat = parts.get(2).copied().unwrap_or(0);

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR not set"));
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR not set"));
    let ico_path = manifest_dir
        .join("assets")
        .join("icon")
        .join("pr-opti-manager.ico");
    let ico_line = if ico_path.exists() {
        format!(
            "1 ICON \"{}\"\n",
            ico_path.display().to_string().replace('\\', "/")
        )
    } else {
        String::new()
    };
    let rc_path = out_dir.join("manager_ver.rc");
    let manifest_path = out_dir.join("pr-opti-manager.exe.manifest");
    let res_path = out_dir.join("manager_ver.o");

    let manifest_xml = format!(
        r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity
    version="{maj}.{min}.{pat}.0"
    processorArchitecture="*"
    name="PROpti.Manager"
    type="win32"
  />
  <description>PR Opti Manager - Installer &amp; Configurator for PR:BF2</description>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}}"/>
      <supportedOS Id="{{1f676c76-80e1-4239-95bb-83d0f6d0da78}}"/>
      <supportedOS Id="{{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}}"/>
      <supportedOS Id="{{35138b9a-5d96-4fbd-8e2d-a2440225f93a}}"/>
    </application>
  </compatibility>
  <dependency>
    <dependentAssembly>
      <assemblyIdentity
        type="win32"
        name="Microsoft.Windows.Common-Controls"
        version="6.0.0.0"
        processorArchitecture="*"
        publicKeyToken="6595b64144ccf1df"
        language="*"
      />
    </dependentAssembly>
  </dependency>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
      <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>
    </windowsSettings>
  </application>
</assembly>
"#,
        maj = maj,
        min = min,
        pat = pat
    );
    let manifest_line = match fs::write(&manifest_path, manifest_xml) {
        Ok(()) => format!(
            "1 24 \"{}\"\n",
            manifest_path.display().to_string().replace('\\', "/")
        ),
        Err(e) => {
            println!("cargo:warning=failed writing Windows manifest: {}", e);
            String::new()
        }
    };

    let rc_content = format!(
        r#"{ico_line}{manifest_line}#include <winver.h>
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
        ico_line = ico_line,
        manifest_line = manifest_line,
        maj = maj,
        min = min,
        pat = pat,
        version = version
    );

    if let Err(e) = fs::write(&rc_path, rc_content) {
        println!("cargo:warning=failed writing Windows resource script: {}", e);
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
        println!("cargo:warning=windres not found; Windows exe will lack embedded icon and version info");
    } else if target_env == "msvc" {
        let msvc_res = out_dir.join("manager_ver.res");
        let rc_tool = find_msvc_rc_exe();
        if let Ok(status) = Command::new(&rc_tool)
            .arg("/fo")
            .arg(&msvc_res)
            .arg(&rc_path)
            .status()
        {
            if status.success() {
                println!("cargo:rustc-link-arg={}", msvc_res.display());
                return;
            }
        }
        println!(
            "cargo:warning=rc.exe ({}) failed or not found; Windows exe will lack embedded icon and version info",
            rc_tool.display()
        );
    }
}

fn find_msvc_rc_exe() -> PathBuf {
    if Command::new("rc.exe")
        .arg("/?")
        .output()
        .is_ok()
    {
        return PathBuf::from("rc.exe");
    }
    let pf86 = env::var("ProgramFiles(x86)").unwrap_or_else(|_| r"C:\Program Files (x86)".to_string());
    let kits_bin = PathBuf::from(pf86).join(r"Windows Kits\10\bin");
    if let Ok(entries) = fs::read_dir(&kits_bin) {
        let mut versions: Vec<PathBuf> = entries
            .flatten()
            .map(|e| e.path())
            .filter(|p| p.is_dir())
            .collect();
        // Prefer newest SDK version first
        versions.sort();
        versions.reverse();
        for ver_dir in versions {
            for arch in ["x64", "x86"] {
                let candidate = ver_dir.join(arch).join("rc.exe");
                if candidate.is_file() {
                    return candidate;
                }
            }
        }
    }
    PathBuf::from("rc.exe")
}
