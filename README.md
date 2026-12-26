![BloodCast — A wireless second display for Linux](docs/banner.svg)

**Extend your Hyprland desktop onto a phone or tablet.** Move a window to a virtual output, open Safari and use the screen as a touch display or trackpad. Mirror an existing monitor when you want the same view on both devices.

[Quick start](#quick-start) · [Display profiles](#display-profiles) · [Latency guide](#measuring-latency) · [Architecture](#architecture) · [Troubleshooting](#troubleshooting)

## Quick start

BloodCast runs inside a Linux Wayland session. The host needs Hyprland with `ext-image-copy-capture-v1`, a [Blood](https://github.com/anomalyco/blood) toolchain and a C compiler. The tested host uses Omarchy, Hyprland 0.57, Blood 0.0.23, Intel iHD, FFmpeg and libdatachannel 0.24.5. Generated protocol bindings live in [csrc/proto](csrc/proto).

On Arch Linux, install the host dependencies for Intel VA-API.

```sh
sudo pacman -S --needed base-devel libdatachannel ffmpeg wayland wayland-protocols \
    mesa libdrm libva intel-media-driver opus libpulse
```

From the project directory, build and start the host.

```sh
blood check && blood test && blood build blood_cast.main -o ./blood-cast
./blood-cast --port 8080
```

1. Connect the phone to the same trusted Wi-Fi network. Open the LAN URL printed in the terminal.
2. Enter the displayed PIN. Tap the settings icon to pick a display profile, or **Connect display** to start with the saved settings.
3. Move a window onto `IPHONE-EXT`. Open **Controls** to change the screen position, scale, codec, input mode or bitrate. Tap **Apply settings** to reconnect.
4. In Safari, use **Share → Add to Home Screen** for a standalone shortcut. Tap **Disconnect** to stop.

BloodCast supports **English and Italian**. It starts in Italian for Italian browser locales and English otherwise. Use **Language** on the pairing screen or in **Controls** to switch immediately, even during a stream. The preference is saved locally when browser storage is available. The terminal follows the host locale (LC_ALL, LC_MESSAGES, then LANG). The previews below show the English interface in a mobile Chromium viewport.

<p align="center">
  <img src="docs/pairing.png" width="216" alt="PIN entry on the portrait pairing screen">
  &nbsp;&nbsp;
  <img src="docs/controls.png" width="360" alt="Controls with the 60 and 120 Hz profile buttons">
</p>

> [!IMPORTANT]
> The listener binds to all IPv4 interfaces. Pairing and signaling use plain HTTP. Use a trusted private network and keep the service off the public internet. By default the host generates a random six-digit PIN at each start. The browser stores its pairing token locally and will need a new PIN entry when the host restarts.

## Display profiles

| Profile | Output | Scale | H.264 auto target | Best starting point |
|---|---|---|---|---|
| Balanced 60 | 1920 × 888 at 60 Hz | 1× | 12 Mbps | Reading and general use |
| Smooth 120 | 1920 × 888 at 120 Hz | 1× | 24 Mbps | Scrolling and pointer movement |
| 13 Pro Max Native, manual selection | 2778 × 1284 at 60 or 120 Hz | 1.5× suggested | 24 Mbps | Maximum pixel detail |

The two presets select a virtual screen, H.264, automatic bitrate, automatic encoder selection and DMABUF. They preserve the selected input and audio modes. The native output at 1.5× provides 1852 × 856 logical pixels. **Smooth 120** keeps a similar desktop area while processing about 52% fewer pixels per frame. Use **Portrait** for portrait. Mirror mode uses the source monitor's actual dimensions.

- **Touch** maps the visible video to the output's logical rectangle, accounting for negative origins and fractional scaling. Letterbox bars are excluded.
- **Trackpad** uses relative motion. Two fingers scroll, a two-finger tap sends a right click. The input channel is ordered and reliable.
- **Solo Vista** disables input. Interactive modes require write access to `/dev/uinput`.
- **Audio Desktop** sends Opus stereo at 48 kHz from the default PulseAudio monitor. Leave audio off when comparing video timings.
- **HEVC** is opt-in. The browser must advertise H265 in its WebRTC offer. Use H.264 if negotiation fails.

## Measuring latency

Enable **Stats overlay** or leave **Controls** open. Expand **Video and network diagnostics** for the breakdown. The browser samples once per second and reports numeric receiver metrics over the WebRTC DataChannel. Authenticated `GET /api/stats` includes the latest report as `receiver`. It becomes null after four seconds without a report. Unsupported browser counters may be absent.

For a repeatable comparison, scroll the same page for 30 seconds in each preset. Keep orientation, Wi-Fi, audio and codec unchanged. Compare the middle of each run after startup, then try the native resolution separately.

| Signal | Interpretation |
|---|---|
| `width`, `height`, `refresh_hz`, `target` | Actual capture dimensions, reported Wayland refresh and requested frame rate. Geometry becomes available after the first reporting interval. |
| `input_frame_ms`, `input_samples` | Mean time from the first pending uinput report to sending the next subsequently ready frame. Multiple events before a frame share a sample. Null means no samples. This does not establish that the app rendered the input or that the phone displayed the frame. |
| `frames_captured`, `frames_encoded` | Compare counter changes per second to distinguish fresh captures from successful sends. |
| `repeated`, `superseded` | Streaming totals through the last reporting window, excluding startup captures before the first send. Repeats reuse pixels. Superseded frames were replaced by newer captures before processing. |
| `capture_wait_ms`, `capture_ms` | Request to ready includes idle time. Presentation to ready uses the Wayland monotonic timestamp when available. |
| `queue_mean_ms`, `vpp_mean_ms` | Mean wait before conversion and mean conversion cost for fresh frames in the last sender window. |
| `work_p95_ms` | 95th percentile of conversion start through the send call for fresh frames. A window without fresh frames reports zero. |
| `queue_ms`, `vpp_ms`, `encode_ms`, `send_ms` | Latest individual stage samples. Sending includes RTP timestamp setup and the libdatachannel call. |
| `receiver.jitter_ms`, `buffer_target_ms`, `buffer_min_ms` | RTP interarrival jitter and interval averages of target and minimum buffer delay. Unsupported fields are omitted. |
| `receiver.fps`, `buffer_ms`, `decode_ms` | Decoded FPS and mean jitter-buffer and decode times from interval deltas in [WebRTC stats](https://www.w3.org/TR/webrtc-stats/). |
| `receiver.dropped`, `lost`, `nack`, `pli` | Cumulative browser counters. Compare changes within the same connection. |
| `receiver.rtt_ms` | Round trip on the input channel, including scheduling and queueing. |

The frame budget is **16.67 ms at 60 Hz** and **8.33 ms at 120 Hz**. A high sender work time suggests reducing resolution first. Rising receiver losses and buffer delay warrant testing a lower bitrate. A static desktop may produce many repeated frames. Neither sender FPS nor decoded FPS establishes physical ProMotion refresh or touch-to-photon latency.

## Architecture

```mermaid
flowchart LR
  A[Hyprland output] --> B[Wayland capture]
  B -->|GBM triple buffer| C[VA-API VPP]
  C -->|NV12| D[H.264 / HEVC]
  B -->|SHM fallback| D
  D -->|WebRTC RTP| E[Browser]
  E -->|Input| F[uinput]
  E -->|Receiver stats| G[BloodCast host]
  G -->|Lua IPC| A
```

[Blood](main.blood) owns [HTTP and signaling](http_server.blood), [configuration](config.blood), [monitor lifecycle](hyprland.blood) and the [embedded PWA](web_ui.blood). The [FFI bridge](ffi_bridge.blood) links the [C engine](csrc/bc_engine.c) into the same executable.

- The Wayland thread publishes the latest complete frame. The encoder reserves its GBM slot through GPU conversion. VA-API imports the DMABUF surface and converts BGRX to NV12 without a CPU pixel copy.
- A matched output drives frame delivery directly. Faster mirror sources use a monotonic rate limiter. Repeats wait for a fresh frame and cannot advance the output clock. RTP timestamps use the pre-conversion clock to avoid encoding-time variation in the sampling timeline. The encoder uses a one-second GOP, no B-frames, PLI support and a 64-packet NACK history.
- Four HTTP readers accept one request per connection. Headers are limited to 16 KiB, bodies to 256 KiB and reads to five seconds. POST requires Content-Length. Chunked transfers and pipelining are unsupported.
- One peer streams at a time. Monitor changes and offers are serialized. The browser includes its session number when stopping. Automatic removal allows a two-second grace period after disconnect detection. Silent Wi-Fi loss may take longer to detect.

## Host configuration

| Option | Behavior |
|---|---|
| `--port PORT` | HTTP port, default 8080 |
| `--pin PIN` | Override the random PIN with 1–8 digits. |
| `--encoder MODE` | Startup override, one of `auto`, `vaapi`, `nvenc`, `x264` |
| `--no-auth` | Disable pairing for isolated testing only |
| `--help` | Print available arguments |

Settings live in `$XDG_CONFIG_HOME/blood-cast/config.json` or `~/.config/blood-cast/config.json`. The process needs the Wayland and Hyprland environment of the desktop user. The virtual display uses `eval hl.monitor(...)` with a legacy monitor keyword fallback.

## Troubleshooting

| Symptom | Check |
|---|---|
| Page unavailable | Verify the Wi-Fi address, TCP port and client isolation. WebRTC also needs peer-to-peer UDP connectivity. |
| Monitor unavailable | Run `hyprctl -j monitors` inside the desktop session. Check the selected name and use mirror mode for physical displays. |
| No ZC indicator | Check `encoder`, `vaapi_device` and `zero_copy` in stats. Confirm access to the Intel render node and support for DMABUF capture. |
| Touch has no effect | Check the input mode, `/dev/uinput` permissions and `hyprctl devices`. |
| Playback stalls | Try **Request keyframe**, then **Balanced 60**. Watch receiver counters during motion. |

For additional native checks, run `sh tests/media.sh`. These exercise pacing arithmetic, SDP payload selection, receiver reporting and wheel events using a pipe. They do not need a GPU or a real input device.

For browser checks, run the host on port 19847 and execute `node tests/languages.cjs` with Playwright and Chromium installed. Set `BC_TEST_URL` or `CHROMIUM` to override the test URL or browser path. The test mocks API requests and checks both languages, fallback behavior, storage restrictions and unsaved settings.

## License

[MIT](LICENSE). Generated Wayland protocol files retain their respective license notices.
