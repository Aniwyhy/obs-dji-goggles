# DJI Goggles USB Output for OBS

An OBS Studio plugin that streams OBS's program output to **DJI Goggles 2** or
**DJI Goggles Integra** over a USB cable. It works on stock goggles firmware,
with no root or mod. It uses the goggles' built-in **DJI Virtual Flight** mode,
which accepts H.264 video from a computer over USB.

It also includes `goggles-send`, a small command-line tool that sends any
H.264 stream (for example from `ffmpeg`) to the goggles without OBS.

> **Goggles 3 / Goggles N3: not supported.** DJI removed the Virtual Flight
> USB video input from the Goggles 3 generation. On those goggles, PC video
> input needs a goggles-side mod (for example tinkerglass with its PC Display
> mod plus the `eyepiece-pc` host). This plugin targets the stock route only.

## Status

The protocol code is verified byte for byte against packets captured from
DJI's own software. The full transport is tested against a simulated
Goggles 2: handshake, Virtual Flight detection, reconnects and the frame-size
limit. The plugin loads and runs in a simulated OBS host. **It has not yet
been run against real goggles or inside a real OBS.** Please report what
happens on your hardware.

## Requirements

| | |
|---|---|
| Goggles | DJI Goggles 2 (`E3T ZV900`, firmware 01.11–01.14) or Goggles Integra (`E3T ZV901`, 01.09) |
| Cable | **USB-A (computer) to USB-C (goggles) data cable.** With a USB-C to USB-C cable the goggles act as the USB host, and the computer never sees them. |
| OBS | OBS Studio 30 or newer (built against the 33.0 headers) |
| OS | macOS 12+ (Apple Silicon or Intel), or Linux with libusb-1.0 |
| Build | A C compiler (`xcode-select --install` on macOS). Xcode, Homebrew and an OBS source build are **not** needed. |

## Build and install

```bash
./build.sh
```

This configures, builds, runs the tests, and installs the plugin into
`~/Library/Application Support/obs-studio/plugins/dji-goggles.plugin` on macOS,
or `~/.config/obs-studio/plugins/dji-goggles/` on Linux. If `cmake` isn't
installed, the script fetches a private copy into `.venv` using pip. The build
downloads three pinned, hash-checked archives: libusb 1.0.29 (linked
statically), and the OBS 33.0.3 and SIMDe 0.8.2 headers.

Linux also needs the libusb development package (`libusb-1.0-0-dev` or
`libusb1-devel`) and a udev rule so OBS can open the goggles:

```bash
sudo cp linux/60-dji-goggles.rules /etc/udev/rules.d/ && sudo udevadm control --reload && sudo udevadm trigger
```

## Use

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
**Allow**.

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

`goggles-send` reads raw H.264 (Annex-B) on stdin. Use `goggles-send --probe`
to check whether the goggles are visible on USB. Example: mirror a macOS
screen with ffmpeg.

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
| Stays on `waiting for goggles on USB` | Use a USB-A to USB-C **data** cable, not C to C. Run `build/goggles-send --probe`. On Linux, install the udev rule. |
| Warning about USB full speed (12 Mbit/s) | The cable or port is limited to USB 1.1. Try another cable or port. |
| Stays on `waiting for Virtual Flight` | Open **More → DJI Virtual Flight** on the goggles. |
| `unrecognised goggles identity` | Not a Goggles 2 or Integra. Goggles 3/N3 don't support this route. |
| Black screen while `streaming` | Make sure OBS runs at 60 fps or more. Lower the bitrate. Check the log for dropped keyframes. |

## How it works

```
OBS video ─▶ x264 (CBR, VBV ≤ 50 KB, no B-frames, 1 s GOP)
          ─▶ dji_goggles_output: strip AUD/filler NALs, SPS/PPS on keyframes
          ─▶ goggles.c worker: drop backlog / oversize frames, resync on keyframe
          ─▶ DUML v1 packets ─▶ libusb bulk OUT 0x04 (iface 4, 2ca3:0020)
                          ◀── replies on bulk IN 0x85
```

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
| `src/goggles.c` | libusb transport, threads, frame queue, reconnects |
| `src/h264.c` | NAL parsing and filtering |
| `src/plugin.c` | OBS output, encoder setup, Tools menu, hotkey, config |
| `tools/goggles-send.c` | CLI sender |
| `tests/` | Golden-packet protocol tests, plus a transport test against simulated goggles |

## Credits

The USB protocol was reverse engineered by the
[g2-bridge](https://github.com/Ammaar-Alam/g2-bridge) project and its forks.
Its test fixtures supply the golden packets used in `tests/test_protocol.c`.
This plugin is an independent C implementation. It is unofficial and not
affiliated with DJI.

## License

GPL-2.0-or-later, the same as OBS Studio, which this plugin links against.
