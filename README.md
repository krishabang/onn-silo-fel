# onn 4K Pro Silo DV FEL

**Dolby Vision profile 7 FEL in the Silo Android TV client on the onn 4K Pro (2026), against an unmodified Silo server.**

**Recommend you use this instead: https://github.com/signde/silo-android**

Two parts, both on the box:

| Part | What it does |
|---|---|
| **`onn_silo_fel`** (Magisk + Zygisk module) | Inside `org.siloserver.silo` only. Makes Silo's built-in ExoPlayer feed the Dolby Vision enhancement layer to the box's decoder, so UHD Blu-ray FEL remuxes play with base layer and enhancement layer composed. |
| **`client/`** (small patch to the Silo client + build script) | Stops the Silo app from deleting the enhancement layer itself, and keeps it asking the server for the original file, so the server direct-plays the untouched MKV (no HLS remux, no server patches). |

> Personal project, no support. Tested on one box (onn 4K Pro, 2nd gen "jarvis2", Android 14, Magisk) with a Silo client built
> from `Silo-Server/silo-android` tag `v1.2.0-beta.34` (app reports 1.2.0 build 34) against a stock Silo server in DUMB. The earlier
> server-side approach (ffmpeg wrapper, patched Silo, watcher) is no longer needed and has been removed.

## Credit

This is built on [kushmint](https://github.com/kushmint)'s work, and would not exist without it:

- the Zygisk module is derived from kushmint's [ONN4k-SynclerPatchModule](https://github.com/kushmint/ONN4k-SynclerPatchModule)
  and [ONN4k-NuvioPatchModule](https://github.com/kushmint/ONN4k-NuvioPatchModule) (this repository started as a clone of the latter;
  the original history is kept);
- the box needs kushmint's `onn_dvfel` kernel module from [ONN4k-Dolby-Vision-FEL](https://github.com/kushmint/ONN4k-Dolby-Vision-FEL);
- `lib/libdvfelplay.so` is the release build from [ONN4k-FEL-Players](https://github.com/kushmint/ONN4k-FEL-Players);
- lossless audio output uses kushmint's [ONN4k-Lossless-Audio](https://github.com/kushmint/ONN4k-Lossless-Audio).

`jni/zygisk.hpp` is the Magisk Zygisk API header by John Wu, under its own permissive license.
Licensed **GPL-2.0-or-later** (see [LICENSE](LICENSE)), since it drives libdvfelplay.

## What you need

| | |
|---|---|
| **Box** | onn 4K Pro, 2nd generation (`jarvis2`), rooted with Magisk, **Zygisk on** |
| **Kernel module** | `onn_dvfel` from [ONN4k-Dolby-Vision-FEL](https://github.com/kushmint/ONN4k-Dolby-Vision-FEL) |
| **Lossless audio (optional)** | [ONN4k-Lossless-Audio](https://github.com/kushmint/ONN4k-Lossless-Audio), for DTS-HD / TrueHD passthrough to the receiver |
| **Silo server** | Any stock Silo server. Nothing is installed on it. |
| **On your computer** | JDK 21, Android SDK platform 36, git, adb (only to build and install the patched client) |

## Why the client has to change

For a Dolby Vision profile 7 file the Silo server only sends the untouched original if the client claims it will convert it
itself (`client_dv7_to_dv81` or `client_dv7_to_hdr10`). The Android client never makes the other claim the server would
accept (`client_managed_dynamic_range_v1`). Otherwise the server remuxes to HLS, and that remux strips the enhancement layer.
With the conversion claim, the server does send the original, but the app then deletes NAL 63 (the enhancement layer) and
rewrites the RPU before the decoder sees the data.

The patch (`client/onn-silo-fel-client.patch`, about 10 lines in two files) keeps the claim and removes the rewrite:

- `SiloPlayerFactory.kt`: the transform mode is always `DISABLED`, so the bytes pass through untouched.
- `DolbyVisionTransformQuarantine.kt`: a failure never withdraws the claim, so the app keeps asking for the original.

The Silo client is AGPL-3.0-or-later with a platform exception; the patch is a modification of it under that license, and the built APK is not redistributed from this repository.

The result is the same as direct-playing the MKV from Plex: the module sees a P7 stream with its enhancement layer.

## Install

1. **Root and Zygisk.** Magisk app: Settings, turn on **Zygisk**, reboot.
2. **Kernel module.** Install `onn_dvfel` (see above). Without it, FEL files fall back to the 8.1 conversion.
3. **This module.** Build it (see below) or download `onn-silo-fel-<version>.zip`, then in Magisk: Modules, *Install from storage*, reboot.
   ```sh
   adb push onn-silo-fel-<version>.zip /data/local/tmp/
   adb shell su -c "magisk --install-module /data/local/tmp/onn-silo-fel-<version>.zip"
   adb reboot
   ```
4. **The patched Silo client.** Needs JDK 21 and Android SDK platform 36 (on macOS: `brew install openjdk@21`,
   `brew install --cask android-commandlinetools`, then `sdkmanager "platforms;android-36" "build-tools;36.0.0" "platform-tools"`).
   ```sh
   bash client/build.sh            # clones Silo-Server/silo-android, applies the patch, builds -> client/dist/silo-tv-fel-<commit>.apk
   bash client/install.sh          # uninstalls the stock app if needed, then installs the patched one
   ```
   The patched build keeps the app ID `org.siloserver.silo` but is signed with a debug key, so the stock app has to be
   uninstalled first (the app's local login and downloads are lost; the server account is not) and a stock update will not
   install over it. After a Silo client update, run `bash client/build.sh` again. If the patch no longer applies, the script says so.

### Check it is working

```sh
adb logcat -c            # then play a FEL title for ~10 s
adb logcat -d | grep SiloFEL | grep -E "probe:|FEL on|not profile|configure"
```

A working FEL playback logs `probe: profile 7 el_type 2 has_el 1` and `FEL on: 3840x2160 ...`. On the server the plan for
the file should read `decision_reason: client_dv7_to_dv81`, `delivery: original_http`, `play_method: direct`.

## What it does with each format

| Source | Result |
|---|---|
| **P7 FEL** | Full FEL: the enhancement layer is decoded by libdvfelplay on its own decoder and composed with the base layer and the original P7 metadata on the GPU. |
| **P7 MEL** | Converted to 8.1 (MEL carries no useful picture data). |
| **P7 FEL, kernel module missing** | Falls back to the 8.1 conversion (base layer only). |
| **P8.1** | Played on the Dolby Vision HEVC decoder. |
| **P5, HDR10, SDR** | Untouched. |
| **DTS, DTS-HD, TrueHD audio** | Direct play of the original track; ExoPlayer passes it through to the receiver (see the Lossless-Audio module). |

## Tested

Silo Android TV client built from `Silo-Server/silo-android` tag `v1.2.0-beta.34` (reports 1.2.0 build 34) plus the patch in `client/`, onn 4K Pro, stock Silo server in DUMB:

- P7 FEL UHD Blu-ray remuxes, including one with TrueHD: the server plans `original_http` / direct, `FEL on: 3840x2160`, and seeking works.
- TrueHD and DTS are passed through to the receiver (with the Lossless-Audio module installed).
- P7 MEL title: plays as profile 8 (converted to 8.1).
- P8.1 title: plays normally.
- HDR10 and SDR titles: play normally.
- Stock Silo server with all earlier server patches removed.

These were informal playback checks on one box, not a systematic test run. Not tested: P5, long plays across hours,
Dolby Vision TVs in display-led mode.

## Known issues

- When you seek, the frozen frame can show a green tint for a moment; playback then resumes normally without it. It is cosmetic.
- The client is a local build. After each Silo client update you have to rebuild; a stock update cannot be installed over it.
- A cleaner long-term fix would be an opt-in claim in the Silo client for devices that decode the enhancement layer
  themselves, which would need the Silo developers.
- The module was written for one box and one app version of the player internals; a different Media3 version could change what it hooks.

## Building the module from source

Needs Android NDK r28c (`NDK=/path/to/android-ndk-r28c`, default `~/android-ndk/android-ndk-r28c`). Linux, macOS and
Windows (Git Bash).

```sh
./build.sh   # -> dist/onn-silo-fel-<version>.zip
```

The version comes from `module/module.prop`. The zip holds `zygisk/armeabi-v7a.so`, `zygisk/arm64-v8a.so` (no-op, the
box's apps run 32-bit), `libdvfelplay.so` and `module.prop`.

## License

GPL-2.0-or-later, see [LICENSE](LICENSE).
