# onn 4K Pro Silo DV FEL

**Dolby Vision profile 7 FEL, DTS and TrueHD passthrough in the Silo Android TV client on the onn 4K Pro (2026),
with a self-hosted Silo server running in the [DUMB](https://github.com/I-am-PUID-0/DUMB) Docker image.**

Two parts that work together:

| Part | Where it runs | What it does |
|---|---|---|
| **`onn_silo_fel`** (Magisk + Zygisk module) | On the box, inside `org.siloserver.silo` only | Makes Silo's built-in ExoPlayer feed the Dolby Vision enhancement layer to the box, so UHD Blu-ray FEL remuxes play with base layer and enhancement layer composed. |
| **`server/`** (ffmpeg wrapper, Silo planner patch, watcher) | On the server that runs Silo | Stops the server from stripping the enhancement layer, from converting DTS/TrueHD to AAC, and from producing green flashes and audio stalls at HLS segment boundaries. Keeps itself applied across `docker restart`. |

> Personal project, no support. Tested on one box (onn 4K Pro, 2nd gen "jarvis2", Android 14, Magisk) with the Silo
> Android TV client **1.2.0 (build 33)** and Silo server commit `cf67b46d5d50` as pinned by DUMB.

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
| **App** | Silo Android TV client (`org.siloserver.silo`) |
| **Server** | Your own Silo server in the DUMB container (the server patches target that setup), a Linux host with Docker and systemd, and root on it |

## Why a server side is needed

Out of the box the server sends Silo a stream the box cannot use for FEL:

- For DV7 files that need HLS (usually because of the audio), Silo's ffmpeg command removes NAL type 63 (the
  enhancement layer) with `filter_units=remove_types=63`, so there is nothing left for the module to compose.
- DTS and TrueHD are converted to AAC for HLS.
- Segment starts of the HLS remux produce a wrong timestamp on the first video sample, which shows up as a green flash.
- Silo's throttler pauses ffmpeg by writing `p` / `u` to its stdin, which stock ffmpeg ignores, so ffmpeg runs unthrottled
  and floods the RAM-backed `/tmp`.
- ffmpeg writes TrueHD one access unit per MP4 sample, but ExoPlayer's passthrough sink expects 16 per buffer, which
  makes the video freeze after about a second.

## Client: install the module

1. **Root and Zygisk.** Magisk app → Settings → turn on **Zygisk**, reboot.
2. **Kernel module.** Install `onn_dvfel` (see above). Without it, FEL files fall back to the 8.1 conversion.
3. **This module.** Build it (see below) or download `onn-silo-fel-<version>.zip`, then in the Magisk app: Modules →
   *Install from storage* → pick the zip → reboot.
   ```sh
   adb push onn-silo-fel-<version>.zip /data/local/tmp/
   adb shell su -c "magisk --install-module /data/local/tmp/onn-silo-fel-<version>.zip"
   adb reboot
   ```
4. **Quarantine Silo's client-side DV transforms.** The Silo client asks the server to convert DV7 to 8.1 or HDR10, which
   also removes the enhancement layer. Silo has a per-device "quarantine" for transforms that failed. Marking both
   transforms as quarantined until the year 2100 makes it request the original stream instead. With the app stopped:
   ```sh
   adb shell am force-stop org.siloserver.silo
   FP=$(adb shell getprop ro.build.fingerprint | tr -d '\r')
   adb shell su -c "cat > /data/data/org.siloserver.silo/shared_prefs/silo_dv_transform_quarantine.xml" <<EOF
   <?xml version='1.0' encoding='utf-8' standalone='yes' ?>
   <map>
   <long name="client_dv7_to_dv81:$FP" value="4102444800000" />
   <long name="client_dv7_to_hdr10:$FP" value="4102444800000" />
   </map>
   EOF
   ```
   Then restore the file's owner and mode to match the other files in that folder (`ls -l shared_prefs`) and start the app.
   This is how the file looks on my box; I wrote it by hand once and have not tried the commands above from scratch.
   If the app rewrites the file, check the key names against what it wrote.

### Check it is working

```sh
adb logcat -c            # then play a FEL title for ~10 s
adb logcat -d | grep SiloFEL | grep -E "probe:|FEL on|not profile|configure"
```

A working FEL playback logs `probe: profile 7 ...` and `FEL on: 3840x2160 ...`. A line saying `not profile 7: passthrough`
for a title that is FEL means the stream reaching the app has already been changed (check the server side).

## Server: install

You need to build a patched Silo (a few lines in the planner), and install the wrapper and the watcher.

1. **Get the Silo source at the commit DUMB pins** (`commit_sha` in DUMB's `silo` config, currently
   `cf67b46d5d5074e56d2cd0e98d6f4ef1f009a737`) from `Silo-Server/silo-server`. DUMB builds Silo from source, so the
   Go toolchain and the source (`/root/silo-src`) are already inside the container.
2. **Apply the planner patch** and build the same way DUMB does (`CGO_ENABLED=1`, `-trimpath`):
   ```sh
   python3 server/patches/apply-silo-planner-patch.py /root/silo-src/internal/playback/plan_v3.go
   cd /root/silo-src && CGO_ENABLED=1 go build -trimpath -o /tmp/silo-patched3 ./cmd/silo
   ```
   The patch adds `dts` and `truehd` to the audio codecs Silo copies into HLS instead of converting.
3. **Install** on the Docker host, as root (copy the binary out of the container first, or build it on the host):
   ```sh
   cd server && ./install.sh /path/to/silo-patched3 DUMB /path/on/host/mounted/as/data
   ```
   This copies the binary, the wrapper and the helper scripts to `/data/silo-patch/`, records the SHA-256 of the stock
   `/opt/silo/silo`, and starts the `silo-patch-watch` systemd service.

### What the server side does

- **`ffwrap.py`** replaces `/usr/bin/ffmpeg` (the real one is kept as `/usr/bin/ffmpeg.real`) and only acts on HLS fMP4 runs:
  - turns Silo's `hevc_mp4toannexb,filter_units=remove_types=63` into plain `hevc_mp4toannexb`, so the enhancement layer stays;
  - fixes the first video sample timestamp in each segment's `trun` (the green flash);
  - translates the throttler's `p` / `u` on stdin into `SIGSTOP` / `SIGCONT` on ffmpeg;
  - replaces `-strict unofficial` with `-strict experimental`, which ffmpeg needs to copy TrueHD into MP4;
  - runs each segment through `thdmerge.py` when the file has a TrueHD track.
- **`thdmerge.py`** regroups TrueHD access units into chunks of exactly 16 (what ExoPlayer's passthrough sink expects), carries
  the remainder to the next segment, and marks every chunk as a sync sample (without that, audio never restarted after
  a seek and the video waited for it forever). The audio bytes are never changed.
  `thdmerge.py test <srcdir> <outdir>` checks a set of segments (bytes preserved, video unchanged, timestamps continuous).
- **`silo-patch-watch`** (systemd, on the host) keeps the patched Silo running across `docker restart` without touching
  `/opt/silo/silo`, which DUMB integrity-checks. Every 10 s it checks the container; once the stock Silo is up for 60 s, DUMB's
  startup receipt says `healthy` and the stock binary still matches the recorded hash, it saves the stock Silo's
  environment, stops it, and starts the patched binary with the same environment. It refuses to patch if DUMB changed
  Silo (hash mismatch), pauses if it swapped five times in ten minutes, and does nothing if `.../silo-patch/DISABLE` exists.
  It also re-installs the wrapper and launcher if the container was recreated.

Follow it with `journalctl -fu silo-patch-watch`. Restart DUMB and give it about three minutes; the stock Silo runs briefly
before the swap.

**Switch off:** `touch <data>/silo-patch/DISABLE`. **Remove:** `systemctl disable --now silo-patch-watch`, then `docker restart DUMB`.

### Important: do not swap Silo by hand while DUMB is starting it

DUMB records a startup receipt in `/config/silo-updates`. If a second Silo is already holding port 8070 when DUMB starts
its own, DUMB's copy exits and DUMB writes `recovery_required`, and it then refuses to start Silo until the receipt is
cleared. That is why the watcher waits for `healthy`. If you hit it with an unchanged Silo commit, back up and remove the
receipt, then restart DUMB.

## What it does with each format

| Source | Result |
|---|---|
| **P7 FEL** | Full FEL: the enhancement layer is decoded by libdvfelplay on its own decoder and composed with the base layer and the original P7 metadata on the GPU. |
| **P7 MEL** | Converted to 8.1 (MEL carries no useful picture data). |
| **P7 FEL, kernel module missing** | Falls back to the 8.1 conversion (base layer only). |
| **P8.1** | Played on the Dolby Vision HEVC decoder. |
| **P5, HDR10, SDR** | Untouched. |
| **DTS / DTS-HD MA audio** | Copied by the server (core DTS goes out as passthrough). |
| **TrueHD (Atmos) audio** | Copied by the server and regrouped for ExoPlayer; the audio HAL receives `AUDIO_FORMAT_DOLBY_TRUEHD`. |

## Tested

Silo Android TV 1.2.0 (build 33), onn 4K Pro, server in DUMB:

- A FEL test clip and UHD Blu-ray remuxes: FEL on, 2160p, with skipping and seeking.
- A DV P7 FEL remux with TrueHD Atmos 7.1: FEL plus TrueHD in the same playback, including seeks.
- DTS-HD MA copy.
- `docker restart DUMB`: the patched server comes back by itself and FEL works.

## Known issues

- A short stutter every few minutes on some titles, plus a ~2 s stall right after starting. The video decoders and the
  module look healthy in the logs; the audio HAL also logs `cannot pause channel` on pause. I believe it is a hardware
  or decoder margin, not something in these patches, but I have not proven it.
- After seeking or skipping there is usually one short buffering.
- The server patch is written against one Silo commit. If DUMB moves Silo to a different commit, rebuild the patched
  binary (the watcher will refuse to swap until you update `orig.sha256`).
- Not tested: long plays across hours, Dolby Vision TVs in display-led mode, P5.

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
