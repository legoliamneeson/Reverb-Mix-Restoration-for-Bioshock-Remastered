# Reverb & Mix Restoration for BioShock Remastered (Surround & Atmos Fork)

A fork of [VictorFadel06/Reverb-Mix-Restoration-for-Bioshock-Remastered](https://github.com/VictorFadel06/Reverb-Mix-Restoration-for-Bioshock-Remastered) (`dsound.dll` proxy for BioShock Remastered, Steam and GOG, `Build\Final\BioshockHD.exe`).

All original reverb, occlusion, and mix restoration work is credited to **VictorFadel06**. This fork adds surround-sound fixes for **Quad, 5.1, 7.1, and Dolby Atmos** setups where player gunshots and 2D sounds bleed into the rear speakers.

## v1.7.0 — Atmos Reverb Restoration, Zero-Latency Steam Audio & Stream Hardening

- **Full Zone Freeverb Reverb in Dolby Atmos (`SpatialAtmos=1`):** Restores authentic Rapture zone Freeverb wet reverb on all 3D Atmos objects (previously attenuated by ~19 dB when routed through dynamic objects) with zero dry doubling.
- **Zero-Latency Steam Audio 4.8.1 (`OutputMode=SteamHRTF`):** Direct 256-frame block fast path (0 ms added FIFO delay), thread-safe voice reset on slot reuse, NaN/Inf auto-recovery, AVX2 SIMD, smoothstep near-field blend (`12..50` UU), spherical head-turn smoothing, 64 voice slots, calibrated MIT KEMAR diffuse-field air-shelf (`SteamHRTFAirShelf=1`), and linked master stereo limiter + C1-continuous soft clip (eliminating the `tanh(0.95)` cliff pop).
- **Hardened Windows Spatial Audio (`spatial_atmos.c`):** MMCSS `Pro Audio` scheduling + SSE FTZ/DAZ, automatic stream recovery on `AUDCLNT_E_DEVICE_INVALIDATED` / `SPTLAUDCLNT_E_RESOURCES_INVALIDATED` with instant FMOD unmuting, `IsActive()` checks, thread-safe `pending_reset`, 30 ms FMOD-aligned priming, 2nd-order Butterworth 350 Hz HPF overhead ambience, linked 8-ch bed & 4-ch overhead limiters, unit-sphere Home Theater positioning + below-floor elevation clamp, and optional `DynamicGainDb`/`BedGainDb`/`TurnSmoothingMs` controls.

[Mix settings and routing](Mix-notes.md) cover smoother turns, height ambience, center recovery and the 72-voice pool. To build the 32-bit proxy, run `build_clang.bat` from an x86 Visual Studio developer prompt with Clang and the Windows SDK installed.

## What's New in This Fork (v1.3)

### Windows Spatial Audio / Dolby Atmos 3D Objects for Soundbars (`SpatialAtmos=1`)
- **True 3D `(x, y, z)` Dynamic Atmos Objects (with Vertical Height!):** Uses Windows' `ISpatialAudioClient` / `ISpatialAudioObjectRenderStream` API to route up to 16 simultaneous 3D mono game sounds as real dynamic spatial audio objects (including vertical height for up-firing Dolby Atmos soundbar/home theater drivers) while routing 2D sounds, music, UI, and overflow channels onto the **7.1 static bed**.
- **Safe Auto-Fallback:** If Dolby Atmos for Home Theater / Windows Spatial Sound isn't active on your default output device (`GetMaxDynamicObjectCount == 0`), it automatically falls back to normal FMOD 7.1 output with zero disruption.
- **Note:** Set `SpatialAtmos=1` in `BioshockRemasteredAudioFix.ini` when using a Dolby Atmos soundbar/AVR (with *Dolby Atmos for Home Theater* enabled in Windows Sound Settings).

### Per-Source 3D Spherical HRTF for Headphones (`HRTF=1`)
- **True 3D Azimuth + Vertical Elevation:** Uses a pre-allocated 32-slot FMOD `ChannelGroup` DSP pool so every 3D mono source gets independent binaural HRTF processing before feeding into BioShock's per-zone Freeverb reverb.
- **Woodworth-Schlosberg ITD + Brown-Duda Head-Shadow ILD + KEMAR Pinna Elevation:** Computes fractional-sample interaural time delay, angle-dependent head shadowing, rear pinna rolloff, and vertical elevation spectral notches (~5.5 kHz below to ~11.2 kHz above) with smooth per-sample slewing.
- **Zero External Dependencies:** Runs natively inside `dsound.dll` with zero DSP leaks, while preserving FMOD's 3D distance attenuation, Doppler, and BioShock's wall-occlusion curves.
- **Off by default (`HRTF=0`)** so 5.1/7.1/Dolby Atmos soundbar & speaker setups keep discrete surround output untouched; headphone users simply set `HRTF=1` in `BioshockRemasteredAudioFix.ini`.

### Surround & Dolby Atmos Rear-Bleed Fixes (v1.1+)

In multi-channel surround modes (`Quad`, `Surround`, `5.1`, `7.1` / Atmos), BioShock Remastered spawns player weapon sounds at `dist = 0.0` (the exact camera/listener origin) and routes 2D / low-pan-level mono channels into rear speakers (`BL`/`BR`). This fork adds:

- **2D Front-Only Routing (`System::playSound` hook):** Forces 2D sounds strictly to Front Left / Front Right (`BL/BR/SL/SR = 0.0`) in surround modes.
- **Near-Player 3D Front-Snap (`System::set3DListenerAttributes` + `Channel::set3DAttributes` hooks):** Detects 3D sounds spawned right on top of the player (`dist < 45` units, such as your own gunshots, wrench, and plasmids) and snaps their effective 3D position slightly in front of the listener while zeroing rear/side mix—leaving distant 3D world sounds (Splicers behind you, etc.) untouched.
- **Zeroed Rear/Side Bleed on `set3DPanLevel < 1.0`:** Updates `mix407()` in surround modes to keep Back Left, Back Right, Side Left, and Side Right at `0.0`.
- **Configurable INI Options:** Adds `SurroundFrontFix=1|0` under `[Audio]` and `[Debug] LogFile=1|0` in `BioshockRemasteredAudioFix.ini`.
- **Clang + VS 2022 BuildTools Support:** Adds `build_clang.bat` alongside the original MinGW `build.bat`.

## Upstream Features Included

All changes are made in memory at runtime; no game file is modified.

- Forwards every DirectSound export to the real `dsound.dll` in the Windows system folder.
- Hooks FMOD Ex 4.44 (`fmodex.dll`) exports to inject a Freeverb DSP (matching the original 2007 BioShock FMOD 4.07 algorithm and zone presets) into the empty zone reverb channel groups.
- Patches `BioshockHD.exe` in memory by byte signature so the room-to-room sound path table is read in the right order (`zone_luts.h`) and sounds with no acoustic path to the listener do not bleed through walls.
- Verified compatible with the 2026 Steam update of `BioshockHD.exe`.

## Installation

1. Copy `dsound.dll` into your BioShock Remastered executable folder:
   - Steam default: `...\steamapps\common\BioShock Remastered\Build\Final\`
2. Launch the game. `BioshockRemasteredAudioFix.ini` will be created automatically on first run:
   ```ini
   [Audio]
   HardwareMode=1
   SurroundFrontFix=1
   HRTF=0
   SpatialAtmos=0
   ```
   *(Set `SpatialAtmos=1` for Dolby Atmos soundbars/AVRs with Windows Spatial Sound enabled; set `HRTF=1` for headphones; leave both `0` for standard 5.1/7.1 surround with `SurroundFrontFix=1`.)*
3. *(Optional)* To generate a diagnostic log (`BioshockRemasteredAudioFix.log`), add:
   ```ini
   [Debug]
   LogFile=1
   ```
4. To uninstall, simply delete `dsound.dll` (and optionally `BioshockRemasteredAudioFix.ini`).

## Building

### Option A: Clang + Visual Studio 2022 BuildTools (x86)
From an **x86 Native Tools Command Prompt** (`vcvars32.bat`):
```bat
build_clang.bat
```

### Option B: MinGW 32-bit
```bat
build.bat
```
