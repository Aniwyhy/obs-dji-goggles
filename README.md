# DJI Goggles USB streaming: Goggles Stream app + OBS plugin

Stream video from a computer to **DJI Goggles 2** or **DJI Goggles Integra**
over a USB cable. It works on stock goggles firmware, with no root or mod. It
uses the goggles' built-in **DJI Virtual Flight** mode, which accepts H.264
video from a computer over USB.

There are three ways to use it:

| | What it is | Needs |
|---|---|---|
| **Goggles Stream** (app) | A standalone app for macOS and Windows that mirrors a display to the goggles. Pick a screen and press Start. | Nothing else |
| **OBS plugin** | Sends OBS's program output (scenes, overlays, cameras) to the goggles. | OBS Studio 30+ |
| `goggles-send` | A command-line tool that sends any H.264 stream, for example from `ffmpeg`. | A video source |

> **Goggles 3 / Goggles N3: not supported.** DJI removed the Virtual Flight
> USB video input from the Goggles 3 generation. On those goggles, PC video
> input needs a goggles-side mod (for example tinkerglass with its PC Display
> mod plus the `eyepiece-pc` host). This project targets the stock route only.

## Status

The protocol code is verified byte for byte against packets captured from
DJI's own software. The full transport and the app's encoder are tested
against a simulated Goggles 2: handshake, Virtual Flight detection,
reconnects, keyframe recovery and the frame-size limit, including on
worst-case random noise. The plugin loads and runs in a simulated OBS host.
**None of it has been run against real goggles yet.** Please report what
happens on your hardware.

## Requirements

| | |
|---|---|
| Goggles | DJI Goggles 2 (`E3T ZV900`, firmware 01.11–01.14) or Goggles Integra (`E3T ZV901`, 01.09) |
| Cable | **USB-A (computer) to USB-C (goggles) data cable.** With a USB-C to USB-C cable the goggles act as the USB host, and the computer never sees them. |
| OS | App: macOS 12.3+ (Apple Silicon or Intel) or Windows 10/11 64-bit. Plugin: also Linux with libusb-1.0. |
| OBS (plugin only) | OBS Studio 30 or newer (built against the 33.0 headers) |
| Windows driver | **DJI Assistant 2 (Consumer Drones Series)**, installed once. It installs DJI's USB driver, which the app and plugin use. Close Assistant while streaming. |

## Download and install

Get the zips from the
[latest release](https://github.com/Aniwyhy/obs-dji-goggles/releases/latest).

**Goggles Stream app**

| System | File | Install |
|---|---|---|
| macOS (Apple Silicon and Intel) | `GogglesStream-…-macos-universal.zip` | Drag **Goggles Stream.app** to Applications. First launch: right-click → **Open**. Allow **Screen Recording** when asked, then reopen the app. |
| Windows 10/11 x64 | `GogglesStream-…-windows-x64.zip` | Nothing to install. Run `GogglesStream.exe`. |

In the app, pick the display and press **Start Streaming**. The status line
walks you through the rest: it shows when to plug in the goggles, when to
open DJI Virtual Flight, and when it's streaming (with frame rate and
bitrate). The app captures at 1920×1080. Other screen shapes are
letterboxed, and the app's own window is hidden from the stream on macOS.

**OBS plugin**

| System | File | Install |
|---|---|---|
| macOS (Apple Silicon and Intel) | `obs-dji-goggles-…-macos-universal.zip` | Right-click `Install.command` → **Open**. It copies the plugin to `~/Library/Application Support/obs-studio/plugins/` and clears the download quarantine. |
| Windows 10/11 x64 | `obs-dji-goggles-…-windows-x64.zip` | Double-click `install.bat`. It copies `dji-goggles` to `C:\ProgramData\obs-studio\plugins\`. |

Then restart OBS.

The builds are unsigned. macOS asks you to confirm opening the app or
installer, and Windows SmartScreen may warn ("More info → Run anyway"). Each
zip includes instructions (`Read Me First.txt` or `INSTALL.txt`).

## Build from source

**macOS / Linux**

```bash
./build.sh
```

This configures, builds, runs the tests, and installs the plugin into
`~/Library/Application Support/obs-studio/plugins/dji-goggles.plugin` on macOS,
or `~/.config/obs-studio/plugins/dji-goggles/` on Linux. It needs a C compiler
(`xcode-select --install` on macOS). Xcode, Homebrew and an OBS source build
are **not** needed. If `cmake` isn't installed, the script fetches a private
copy into `.venv` using pip. The build downloads three pinned, hash-checked
archives: libusb 1.0.29 (linked statically), and the OBS 33.0.3 and SIMDe
0.8.2 headers. The app also builds x264 from a pinned snapshot
(`cmake/x264.cmake`). For Intel Macs and Windows, `nasm` makes x264 several
times faster; without it, x264 is built in plain C. The app lands in
`build/Goggles Stream.app` (macOS) or `build/GogglesStream.exe` (Windows).
Pass `-DBUILD_APP=OFF` to build only the plugin and CLI.

Linux also needs the libusb development package (`libusb-1.0-0-dev` or
`libusb1-devel`) and a udev rule so OBS can open the goggles:

```bash
sudo cp linux/60-dji-goggles.rules /etc/udev/rules.d/ && sudo udevadm control --reload && sudo udevadm trigger
```

**Windows** (MinGW-w64 through [MSYS2](https://www.msys2.org/), UCRT64 shell):

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
```

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build
```

For the app, also install `make` and `mingw-w64-ucrt-x86_64-nasm`. The
results are a self-contained `build/dji-goggles.dll` and
`build/GogglesStream.exe` that need no MinGW runtime DLLs. It links against `obs.dll` through import libraries generated
from `cmake/obs.def`, so no OBS SDK is needed. The Windows and macOS release
zips are built by [GitHub Actions](.github/workflows/build.yml) whenever a
`v*` tag is pushed.

## Using the OBS plugin

1. In OBS, open **Settings → Video** and set the output to 1920×1080 at
   **60 FPS**. The goggles are known to work at 60–100 fps. Other 16:9 sizes
   get scaled.
2. Power on the goggles and plug them into the computer.
3. On the goggles, open **More → DJI Virtual Flight**.
4. In OBS, choose **Tools → DJI Goggles: Start / Stop**. You can also assign a
   hotkey under Settings → Hotkeys → "DJI Goggles: Start / Stop".

Progress is reported in the OBS log (**Help → Log Files → View Current Log**,
lines tagged `[dji-goggles]`). The output moves through these states:
`waiting for goggles on USB` → `connecting` →
`goggles connected, waiting for Virtual Flight` → `streaming: DJI Goggles 2 (E3T ZV900 …)`.

Once started, the plugin keeps retrying on its own. Unplugging the cable or
leaving and re-entering Virtual Flight just reconnects. It runs its own
encoder, independent of OBS's Stream and Record buttons.

On macOS, if a dialog asks whether to allow the accessory to connect, choose
**Allow**. On Windows, close DJI Assistant 2 while streaming so it doesn't
hold the goggles' USB interface.

### Settings

**Tools → DJI Goggles: Settings…** opens `config.json` in a text editor. The
file is in OBS's `plugin_config/dji-goggles/` folder. Changes apply the next
time you start the output.

| Key | Default | Meaning |
|---|---|---|
| `bitrate_kbps` | `16000` | Video bitrate (CBR). |
| `keyint_sec` | `1` | Keyframe interval. Short, so the picture recovers quickly after a drop. |
| `max_frame_bytes` | `56000` | Frames larger than this are **never** sent. Goggles 2 froze until a power cycle on keyframes of about 65 KB. The encoder's VBV buffer is set to 90% of this value. |
| `encoder` | `"x264"` | `"x264"` (recommended: frame size is capped precisely) or `"apple"` (VideoToolbox hardware, experimental: keyframes can exceed the cap and get dropped). |
| `x264_preset` | `"superfast"` | x264 speed preset. |
| `profile` | `"high"` | H.264 profile. |
| `width`, `height` | `1920`, `1080` | Size sent to the goggles. |
| `autostart` | `false` | Start automatically when OBS launches. |

If the log keeps showing `dropped a … keyframe`, lower `bitrate_kbps`.

## Without OBS: `goggles-send`

`goggles-send` reads raw H.264 (Annex-B) on stdin. It's included in each
release zip (`goggles-send.exe` on Windows). Use `goggles-send --probe` to
check whether the goggles are visible on USB. Example: mirror a macOS screen
with ffmpeg. On Windows, use `-f gdigrab -framerate 60 -i desktop` instead of
the avfoundation input.

```bash
ffmpeg -f avfoundation -capture_cursor 1 -framerate 60 -i "1:none" -vf scale=1920:1080 -c:v libx264 -preset superfast -tune zerolatency -profile:v high -bf 0 -g 60 -b:v 16M -maxrate 16M -bufsize 400k -f h264 - | build/goggles-send
```

Play a file in real time:

```bash
ffmpeg -re -i video.mp4 -vf scale=1920:1080,fps=60 -c:v libx264 -preset superfast -tune zerolatency -bf 0 -g 60 -b:v 16M -maxrate 16M -bufsize 400k -f h264 - | build/goggles-send
```

## Troubleshooting

| Symptom | Fix |
|---|---|
| Stays on `waiting for goggles on USB` | Use a USB-A to USB-C **data** cable, not C to C. Run `goggles-send --probe`. On Windows, install DJI Assistant 2 and close it; the log says `DJI USB driver not found` if it's missing. On Linux, install the udev rule. |
| Windows: `could not claim USB interface 4 through the DJI driver` | Another app has the goggles open. Close DJI Assistant 2, DJI Virtual Flight, and other streaming tools. |
| Warning about USB full speed (12 Mbit/s) | The cable or port is limited to USB 1.1. Try another cable or port. |
| Stays on `waiting for Virtual Flight` | Open **More → DJI Virtual Flight** on the goggles. |
| `unrecognised goggles identity` | Not a Goggles 2 or Integra. Goggles 3/N3 don't support this route. |
| Black screen while `streaming` | Make sure OBS runs at 60 fps or more. Lower the bitrate. Check the log for dropped keyframes. |

## How it works

```
OBS video ─▶ x264 (CBR, VBV ≤ 50 KB, no B-frames, 1 s GOP)
          ─▶ dji_goggles_output: strip AUD/filler NALs, SPS/PPS on keyframes
          ─▶ goggles.c worker: drop backlog / oversize frames, resync on keyframe
          ─▶ DUML v1 packets ─▶ USB bulk OUT 0x04 (iface 4, 2ca3:0020)
                          ◀── replies on bulk IN 0x85
```

USB access goes through libusb on macOS and Linux. On Windows it goes through
DJI's own driver: the plugin loads DJI's `System32\libusb0_device.dll` at
runtime, so nothing from DJI is redistributed. If that DLL is missing, the
plugin falls back to libusb, which works if WinUSB is bound to the goggles'
interface 4 (for example with Zadig). Binding WinUSB replaces DJI's driver
for that interface.

The goggles speak DJI's DUML v1 protocol on USB interface 4. The plugin sends
a heartbeat (`00/00`) every 500 ms and requests device info (`00/ff`). It then
switches the goggles into simulator mode (`0b/1a`, payload `01 01 00 00`).
That request only succeeds while the Virtual Flight screen is open. Each
H.264 access unit is then split into chunks of up to 978 bytes. Each chunk
gets a 32-byte video header and is sent as command `0b/53`, so every packet
stays within the protocol's 1023-byte limit.

| File | Contents |
|---|---|
| `src/duml.c` | Packet format, CRCs, stream parser, video fragmenting |
| `src/session.c` | Handshake and heartbeat state machine (no I/O) |
| `src/goggles.c` | Transport: threads, frame queue, reconnects |
| `src/usb_link.c` | USB backend selection |
| `src/usb_libusb.c` | libusb backend (macOS, Linux, Windows with WinUSB) |
| `src/usb_dji_win.c` | Windows backend for DJI's USB driver |
| `src/h264.c` | NAL parsing and filtering |
| `src/plugin.c` | OBS output, encoder setup, Tools menu, hotkey, config |
| `tools/goggles-send.c` | CLI sender |
| `app/common/stream.c` | App engine: x264 encoding at a steady frame rate, forced keyframes on reconnect |
| `app/common/convert.c` | Screen image scaling and BGRA→NV12 conversion (Windows) |
| `app/mac/main.m` | macOS app: AppKit UI, ScreenCaptureKit capture |
| `app/win/main.c` | Windows app: Win32 UI, DXGI Desktop Duplication capture with cursor |
| `tests/` | Golden-packet protocol tests, plus transport and app-engine tests against simulated goggles, and conversion tests |

## Credits

The USB protocol was reverse engineered by the
[g2-bridge](https://github.com/Ammaar-Alam/g2-bridge) project and its forks.
Its test fixtures supply the golden packets used in `tests/test_protocol.c`.
The layout of DJI's Windows driver library comes from g2-bridge and
[goggles-cast](https://github.com/baldden/goggles-cast).
This plugin is an independent C implementation. It is unofficial and not
affiliated with DJI.

## License

GPL-2.0-or-later, the same as OBS Studio (which the plugin links against) and
x264 (which the app includes).
