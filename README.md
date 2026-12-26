# BloodCast

**Ultra-lightweight wireless second monitor for Hyprland & iPhone/iPad — built in [Blood](https://github.com/anomalyco/blood) with DMABUF Zero-Copy GPU encoding and WebRTC.**

BloodCast turns your iPhone, iPad, or any browser into a real, low-latency **virtual second display** on Linux (Hyprland) with **zero mobile app installation** (opens as a full-screen iOS PWA from Safari), **0.7% single-core CPU usage**, and an **831 KB** single native binary.

---

## Why BloodCast? (Real Benchmarks vs Sunshine)

Measured live on **Arch Linux / Omarchy (Hyprland 0.57)** with **Intel Arrow Lake-S iGPU** (`/dev/dri/renderD129`) streaming to an **iPhone 13 Pro Max**:

| Metric | **BloodCast (DMABUF Zero-Copy)** | **Sunshine** |
|---|---|---|
| **Binary / Footprint** | **831 KB** single native binary (zero Qt/GTK/Electron) | ~25.4 MB + Qt6 + GTK3 + background daemon |
| **Idle (disconnected)** | **0.0% CPU**, ~4 MB RAM, virtual monitor auto-removed | Persistent daemon + web server + Avahi |
| **Active Streaming (2778×1284 / 1920×888)** | **0.7% of 1 core** (**~0.03% total CPU**), **86 MB RAM** | Higher daemon overhead + separate Moonlight app |
| **Capture Time** | **0.00 ms** (true GPU-to-GPU DMABUF zero-copy) | DMABUF / KMS |
| **Encode Time (Intel VA-API)** | **3.92 ms** (keeps NVIDIA dGPU completely asleep) | Similar on VA-API |
| **Static Screen Bandwidth** | **0.10 Mbps** (VBR) | Depends on RC mode |
| **iPhone Client** | **Zero App Store / Zero sideloading** (Safari PWA) | Requires Moonlight app |
| **Hyprland Virtual Display** | **Auto-created, live-resized, auto-removed** from phone | Manual setup |

---

## Architecture

BloodCast splits responsibilities cleanly between **Blood** (control plane, memory-safe HTTP/API, Hyprland IPC, config & state) and a minimal **C FFI GPU media engine** linked directly into the same single binary:

```
┌─────────────────────────────────────────────────────────────────────────┐
│                       BloodCast (Single 831 KB Binary)                  │
├───────────────────────────────────┬─────────────────────────────────────┤
│         Blood Control Plane       │       C FFI Media & Input Engine    │
│                                   │                                     │
│ • HTTP/1.1 Server (std.sys.Net)   │ • Wayland ext-image-copy-capture-v1 │
│ • Embedded iOS PWA Frontend       │ • zwp_linux_dmabuf_v1 + libgbm      │
│ • PIN Auth & Session Tokens       │ • Intel VA-API VPP (BGRX→NV12 GPU)  │
│ • Hyprland Unix Socket IPC        │ • libavcodec (VA-API / NVENC / x264)│
│   (create/move/resize/remove)     │ • libdatachannel WebRTC (H.264/HEVC)│
│ • Auto-Bitrate & Config JSON      │ • PipeWire/Pulse → Opus Audio       │
│                                   │ • /dev/uinput Touch/Trackpad/Keys   │
└───────────────────────────────────┴─────────────────────────────────────┘
                                    │
                       LAN WebRTC (RTP + DataChannel)
                                    ▼
              ┌───────────────────────────────────────────┐
              │       iPhone / iPad Safari (PWA)          │
              │ • Hardware VideoToolbox H.264/HEVC decode │
              │ • Full-screen OLED (Add to Home Screen)   │
              │ • 30 / 60 / 120 FPS (ProMotion)           │
              │ • Touch, Trackpad, Keyboard & Live Drawer │
              └───────────────────────────────────────────┘
```

### Zero-Copy GPU Pipeline (`h264_vaapi ZC`)
1. **Wayland Capture (`ext-image-copy-capture-v1` + `zwp_linux_dmabuf_v1`):** Allocates double-buffered `DRM_FORMAT_MOD_LINEAR` GBM buffers directly in Intel iGPU VRAM. Hyprland copies the virtual monitor directly into VRAM with cursor painting enabled (`PAINT_CURSORS`).
2. **Hardware Color Conversion (`VAEntrypointVideoProc`):** Intel VA-API VPP imports the DMABUF via `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` and converts `BGRX → NV12 (BT.709)` directly on the GPU — **zero CPU `memcpy`, zero `sws_scale`**.
3. **Hardware Encoding (`h264_vaapi` / `hevc_vaapi`):** Main Profile Level 5.1, `max_b_frames = 0`, `AV_CODEC_FLAG_LOW_DELAY`, `async_depth = 1`, VBR with 1s VBV buffer, `maxFragmentSize = 1180` (zero Wi-Fi UDP fragmentation). Automatically falls back to SHM if `nvenc` or `x264` is selected.
4. **Decoupled Threads:** A dedicated Wayland capture thread wakes the encoder thread immediately via `pthread_cond_signal` on every compositor frame — eliminating polling latency.

---

## Features

- **Native Hyprland Virtual Monitor:** Automatically runs `output create headless IPHONE-EXT` and configures resolution, refresh rate, position (`left`, `right`, `above`, `below`), and HiDPI scale live via Hyprland's IPC socket (`eval hl.monitor(...)` for Hyprland 0.57+ Lua configs, with `keyword monitor` fallback). Automatically removes the virtual output on disconnect.
- **Mirror Mode:** Can also capture and stream any existing physical monitor.
- **Auto-Bitrate (Sunshine/Moonlight-style):** Automatically scales target bitrate from resolution, FPS, and codec (e.g., `1920×888@60 H.264 → 15 Mbps`, `HEVC → 11 Mbps`, `2778×1284@120 → 50 Mbps`), with instant manual slider override.
- **30 / 60 / 120 FPS (ProMotion):** Supports up to 120 Hz virtual outputs and Level 5.1 H.264/HEVC encoding.
- **Multi-GPU Aware:** Automatically detects Intel iGPU (`/sys/class/drm/renderD*/device/vendor == 0x8086`) and sets `LIBVA_DRIVER_NAME=iHD`, keeping discrete NVIDIA GPUs asleep. NVIDIA NVENC and CPU `libx264` remain selectable from the phone UI.
- **Touch, Trackpad & Keyboard Input:** Low-latency unordered WebRTC DataChannel injecting absolute touch, relative trackpad, 2-finger scroll, 2-finger right-click, iOS keyboard, and quick modifier keys (`Esc`, `Super`, `Tab`, `Enter`) via `/dev/uinput`.
- **Optional Desktop Audio:** PipeWire/PulseAudio → Opus 48 kHz stereo (disabled by default to eliminate Safari A/V lip-sync buffering; toggleable live).
- **Live Telemetry HUD:** Optional overlay showing active encoder, `ZC` (Zero-Copy) status, real FPS, Mbps, and encode time in milliseconds.

---

## Requirements (Arch Linux / Omarchy)

- **Blood toolchain** (`blood` v0.0.23+)
- **Hyprland** (Wayland compositor with `ext-image-copy-capture-v1`)
- System libraries:
  ```bash
  sudo pacman -S libdatachannel ffmpeg wayland wayland-protocols mesa libdrm libva intel-media-driver opus libpulse
  ```
- User in the `input` group for `/dev/uinput` touch/mouse injection.

---

## Build & Run

```bash
# Typecheck, run tests, and build single native binary
blood check
blood test
blood build blood_cast.main -o ./blood-cast

# Launch server
./blood-cast --port 8080 --pin 4829
```

### CLI Options
```text
--port <PORT>      HTTP port to listen on (default: 8080)
--pin <PIN>        Pairing PIN (default: 4829)
--no-auth          Disable PIN requirement on LAN
--encoder <MODE>   auto | vaapi | nvenc | x264
--help             Show help
```

### Firewall (if using `ufw`)
```bash
sudo ufw allow 8080/tcp
sudo ufw allow from 192.168.1.0/24 proto udp
```

---

## iPhone / iPad Setup (Full-Screen PWA & 120 Hz ProMotion)

1. Connect your iPhone to the same Wi-Fi network as your PC.
2. Open **Safari** and navigate to the LAN URL printed by BloodCast (e.g., `http://192.168.1.24:8080`).
3. Tap **Share → Add to Home Screen** to install BloodCast as a full-screen edge-to-edge PWA (no Safari address bar, no App Store, no 7-day sideload expiration).
4. Enter your PIN and tap **Avvia Secondo Schermo**.
5. **Unlock 120 Hz ProMotion in Safari (optional):** On iPhone, go to **Settings → Apps → Safari → Advanced → Feature Flags** and turn **OFF** `Prefer Page Rendering Updates near 60fps`.

---

## Project Structure

```text
blood-cast/
├── package.blood          # Blood package manifest & C FFI link configuration
├── main.blood             # CLI, LAN IP discovery, startup banner
├── config.blood           # StreamConfig, Auto-Bitrate calculator, JSON persistence
├── hyprland.blood         # Direct Hyprland Unix socket IPC (headless display lifecycle)
├── http_server.blood      # Pure Blood HTTP/1.1 server & REST signaling API
├── web_ui.blood           # Embedded Blood-themed iOS PWA (HTML/CSS/JS + SVG icon)
├── ffi_bridge.blood       # Blood `extern service CastEngine` bindings
├── blood_cast_tests.blood # Unit & native FFI tests
└── csrc/
    ├── bc_engine.h        # C FFI public header
    ├── bc_engine.c        # Wayland DMABUF capture, VA-API VPP, FFmpeg, libdatachannel, uinput
    └── proto/             # Generated Wayland protocol C bindings
```

---

## License

MIT
