# Virtual Overlay Installer

This directory contains WiX v4 MSI installer definition files.

## Prerequisites

- [WiX Toolset v4](https://wixtoolset.org/releases/) or later
- .NET SDK 6.0 or later (for WiX v4)
- Built Release output (`build/Release/virtual-overlay.exe`, the four Vosk DLLs,
  and their license/notice files, deployed automatically by CMake)

## Files

| File | Description |
|------|-------------|
| `Package.wxs` | Release MSI definition. Build this file for all release installers. |
| `Product.wxs` | ⚠️ Deprecated and not used for releases. Do not build this file. |
| `UI.wxs` | ⚠️ Deprecated and not used for releases. Do not build this file. |
| `License.rtf` | License agreement (create before build) |
| `banner.bmp` | 493x58 banner image for dialog headers |
| `dialog.bmp` | 493x312 background image for welcome dialog |

## Building the MSI

Build `Package.wxs` only. It is the only installer definition used for releases.

⚠️ `Product.wxs` and `UI.wxs` are deprecated and not used for releases. Do not build these.

### Recommended: use build.ps1 (from project root)

```powershell
.\build.ps1 -SkipSign       # build EXE + MSI, no signing
.\build.ps1                  # build EXE + MSI + sign both (requires Certum SimplySign)
.\build.ps1 -SkipSign -UiAccess   # build EXE + MSI unsigned, but uiAccess-ready
```

If you sign the artifacts yourself, use `-SkipSign -UiAccess`. The EXE must be
signed **before** the MSI is packaged, because the MSI embeds a copy of the EXE
as it is on disk at package time. Do **not** rerun `build.ps1` afterwards — that
would relink the EXE and strip the signature.

```powershell
.\build.ps1 -SkipSign -UiAccess                      # 1. build EXE (uiAccess) + MSI, unsigned
signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 /a build\Release\virtual-overlay.exe   # 2. sign the EXE
cd installer                                        # 3. repackage the now-signed EXE
wix build Package.wxs -arch x64 -ext WixToolset.UI.wixext -ext WixToolset.Util.wixext -o VirtualOverlay.msi
cd ..
signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 /a installer\VirtualOverlay.msi        # 4. sign the MSI
```

An unsigned `-UiAccess` build will not launch from `build\`; install the signed
MSI to run it.

### Manual (from the installer/ directory)

```powershell
wix build Package.wxs -arch x64 -ext WixToolset.UI.wixext -ext WixToolset.Util.wixext -o VirtualOverlay.msi
```

⚠️ The `-ext WixToolset.Util.wixext` flag is required. The build will fail without it.
`-arch x64` is required as well: without it WiX defaults to an x86 package, so the
64-bit EXE is installed into `Program Files (x86)` instead of `Program Files`.

Expected install location: `%ProgramFiles%\VirtualOverlay\` (per-machine; prompts for admin).

The MSI installs `libvosk.dll`, `libgcc_s_seh-1.dll`, `libstdc++-6.dll`, and
`libwinpthread-1.dll` alongside the EXE, with their license/notice files. These
are required for Presenter speech recognition; speech models remain a separate
per-user download via `scripts/Get-VoskModel.ps1`.

The installed `THIRD_PARTY_NOTICES.md`, `LICENSE.*.txt`, and `SOURCES.vosk.txt`
cover Vosk, its embedded dependencies, and the companion runtime DLLs. Publish
`SOURCES.vosk.txt` beside the MSI download as well; the release workflow does
this automatically so recipients can access corresponding GNU runtime source
without installing the application.
For local builds, `build.ps1` copies this sidecar to `installer\SOURCES.vosk.txt`.

The install is per-machine because signed builds are marked `uiAccess="true"` (see `VO_UIACCESS` in `CMakeLists.txt`), which Windows only honors for signed EXEs in Program Files. A signed `build\Release\virtual-overlay.exe` therefore will not launch from `build\`; install the MSI to run it. `-SkipSign` builds are not marked uiAccess and run from anywhere.

Earlier versions installed per-user to `%LocalAppData%\VirtualOverlay\`. MSI major upgrades cannot cross install scopes, so uninstall a per-user version before installing this one.

Autostart is registered during install by writing the installing user's `Run` key. No manual registration is required.

## Required Assets (Before Building)

Create the following files in the `installer/` directory:

### License.rtf

Create an RTF file with your license text. Minimal example:

```rtf
{\rtf1\ansi
Virtual Overlay - MIT License\par
\par
Copyright (c) 2026 Virtual Overlay Project\par
\par
Permission is hereby granted, free of charge...
}
```

### banner.bmp (493x58 pixels)

Top banner for installer dialogs. Use your project branding.

### dialog.bmp (493x312 pixels)

Side panel image for welcome/completion dialogs.

## Testing the Installer

1. **Install**: Double-click the MSI file
2. **Verify**:
   - Application appears in Start Menu
   - Desktop shortcut created (if enabled)
   - Tray icon appears when launched
3. **Uninstall**: Control Panel → Programs → Virtual Overlay → Uninstall
4. **Verify cleanup**:
   - Application removed from Start Menu
   - Auto-start registry key removed
   - Installation folder deleted

## GUIDs

| Purpose | GUID | Notes |
|---------|------|-------|
| UpgradeCode | F8E3B5A1-7C2D-4E9F-B6A8-3D1C5E7F9A2B | Never change - identifies product family |
| MainExecutable | EA0F230B-AD57-44D8-9E3A-F05D8A0AD277 | Component GUID (Package.wxs, Program Files) |
| AutoStart | 5404BA2C-0AF9-4B52-B45F-755D6DA263E6 | Component GUID (Package.wxs, HKCU Run key) |
| ConfigDir | c3d4e5f6-a7b8-4c9d-0e1f-2a3b4c5d6e7f | Component GUID |
| ApplicationShortcut | b2c3d4e5-f6a7-4b8c-9d0e-1f2a3b4c5d6e | Component GUID |
| CleanupAutoStart | d4e5f6a7-b8c9-4d0e-1f2a-3b4c5d6e7f8a | Component GUID |

## Version Updates

When releasing a new version:

1. Update `Version` in `Package.wxs` (and the deprecated `Product.wxs` to match)
2. Keep `UpgradeCode` the same (enables upgrades)
3. Rebuild MSI
4. Major upgrades automatically uninstall previous versions
