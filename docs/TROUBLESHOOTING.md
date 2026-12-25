# Troubleshooting & Issue Reporting Guide

## 1. Exporting a Support Bundle (Fastest Way to Get Help)

Logging is enabled by default (`log=1`, `crash_dumps=1`). Each launch automatically rotates previous logs to `*.prev.log` so your latest session is always clean and self-contained.

To collect everything needed for a bug report in one click:

1. Open **PR Opti Manager** → **Diagnostics** tab.
2. Click **Export Support Bundle (.zip)**.
3. Attach `pr-opti-support-bundle.zip` to your GitHub Issue or Discord report.

*(Headless CLI equivalent: `pr-opti-manager diag --out pr-opti-support-bundle.zip`)*

The bundle automatically collects (from both your PR:BF2 folder and the `%LOCALAPPDATA%\PROpti\logs\` fallback if installed under `Program Files`):
- `pr_opti.log` / `pr_opti.prev.log` (CPU/renderer/load-time hooks, hardware & overlay census, `Memory.dll` check)
- `pr_qol.log` / `pr_qol.prev.log` (QoL hooks, OpenAL Soft / graphics / input telemetry)
- `d3d9_loader.log` / `d3d9_loader.prev.log` (DLL loader chain, GPU adapter & driver version, `LoadLibrary` errors)
- `pr_opti_crash.log` and `pr_opti_crash.dmp` (if the game crashed with an unhandled exception)
- `pr_opti.ini`, `pr_qol.ini`, `.pr_opti_state.json`, and full SHA-256 verification of installed DLLs

---

## 2. Common Issues & Quick Fixes

### Game does not seem to load PR Opti / PR QoL (no `.log` files appear)
1. **Check `d3d9_loader.log`** in your PR:BF2 folder (or `%LOCALAPPDATA%\PROpti\logs\`).
2. **Windows Defender / Antivirus quarantine:** Unsigned game performance DLLs that hook D3D9/WndProc can trigger false positives. Check **Windows Security → Protection History** and add an exclusion for your PR:BF2 folder if `pr_opti.dll`, `pr_qol.dll`, or `d3d9.dll` was quarantined.
3. **Linux / Wine / Proton:** Wine defaults `d3d9` to `builtin` (DXVK), ignoring local `d3d9.dll` unless overridden. Use PR Opti Manager's **Diagnostics & Linux** tab to patch `user.reg`, or set launch options:
   ```bash
   WINEDLLOVERRIDES="d3d9=n,b" %command%
   ```
4. **UAC / `Program Files (x86)`:** If PR:BF2 is installed under `C:\Program Files (x86)\...`, non-elevated runs write logs to `%LOCALAPPDATA%\PROpti\logs\`. PR Opti Manager automatically checks this fallback folder. To install or edit `.ini` files in `Program Files`, run **PR Opti Manager as Administrator**.

### "Access denied" when installing or saving settings in PR Opti Manager
Your PR:BF2 folder is inside a Windows-protected directory (such as `C:\Program Files (x86)\Project Reality\Project Reality BF2`). Close `PRBF2.exe` / `PRLauncher.exe`, right-click `pr-opti-manager-windows-x64.exe`, and choose **Run as administrator**.

### PRLauncher file check / PR update restored stock `Memory.dll` or `BF2OpenAL.dll`
- **Stock `Memory.dll` detected:** `pr_opti.dll` automatically detects stock retail `Memory.dll` at startup, disables Tier 2 multithreading (`mt_cull`, `mt_enqueue`, `mt_overlap`, `mt_overgrowth`) to prevent crashes, and logs a warning in `pr_opti.log`. Re-open **PR Opti Manager** and click **Repair / Reinstall** on PR Opti.
- **PR:BF2 binary updated (`PRBF2.exe` / `RendDX9.dll` hash mismatch):** Both `pr_opti.dll` and `pr_qol.dll` automatically stand down cleanly on unverified game binaries to avoid half-patched crashes. Check PR Opti Manager for an updated release. (Advanced testers can set `allow_unverified=1` in `pr_opti.ini` / `pr_qol.ini`.)

### ReShade, DXVK, or Third-Party Overlays (RTSS / Discord / Steam / NVIDIA / AMD)
- **Existing `d3d9.dll` (ReShade / DXVK / dgVoodoo2):** PR Opti Manager automatically renames your pre-existing `d3d9.dll` to `d3d9_chain.dll` and chains through it. Check `d3d9_loader.log` to confirm `chained sibling d3d9_chain.dll`.
- **Overlays:** If you experience crashes on launch or Alt-Tab, temporarily disable RivaTuner (RTSS), MSI Afterburner, Discord, or NVIDIA/AMD overlays to check for D3D9 hook conflicts (loaded overlays are automatically listed under `overlays_or_ext=[...]` in `pr_opti.log`).

### Isolating a Crash or Visual/Input Issue (Fast Bisect)
You can quickly narrow down which component or feature is involved without uninstalling:
1. **Disable one DLL at a time:**
   - In PR Opti Manager → **Opti** tab → **Disable All** (or launch with `PR_OPTI_DISABLE=1`) to test PR QoL alone.
   - In PR Opti Manager → **QoL** tab → **Disable All** (or launch with `PR_QOL_DISABLE=1`) to test PR Opti alone.
2. **Test safe presets:**
   - **PR Opti:** Switch to **Safe (Single-Thread)** (disables Tier 2 worker threads) or **Load-Time Only** (disables in-game hooks).
   - **PR QoL:** Switch to **Bugfixes Only** (disables Raw Input, frame pacer, graphics/audio overrides).
3. Export a Support Bundle after reproducing the issue and mention which preset worked.

---

## 3. For Maintainers: Resolving Crash Offsets with Release Symbols

Every GitHub Release builds and archives `pr-opti-symbols-vX.Y.Z.zip` containing unstripped DWARF `.debug` files and linker `.map` files matching the exact shipping DLLs.

Given a crash line in `pr_opti_crash.log` such as:
```text
Exception:  0xC0000005 (ACCESS_VIOLATION) at 0x6B43A4B0 [pr_opti.dll+0x0003A4B0]
```

Resolve the RVA (`ImageBase + RVA`, where MinGW DLL default `ImageBase` is printed in `pr_opti.dll.map` or `i686-w64-mingw32-objdump -p pr_opti.dll.debug | grep ImageBase`):
```bash
# Example if ImageBase is 0x6B400000 and RVA is 0x0003A4B0:
i686-w64-mingw32-addr2line -e pr_opti.dll.debug -f -C -i 0x6B43A4B0
```
