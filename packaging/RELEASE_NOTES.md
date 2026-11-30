Stream video to **DJI Goggles 2** and **DJI Goggles Integra** over a USB cable. It works on stock goggles firmware through the goggles' **DJI Virtual Flight** mode.

### New: Goggles Stream app

A standalone app for macOS and Windows that mirrors a display to the goggles. OBS isn't needed: pick a screen, press **Start Streaming**, and follow the status line.

| Download | For |
|---|---|
| `GogglesStream-*-macos-universal.zip` | macOS 12.3+ (Apple Silicon and Intel). Drag the app to Applications. |
| `GogglesStream-*-windows-x64.zip` | Windows 10/11 64-bit. A single `GogglesStream.exe` that needs no installation. |

### OBS plugin

Sends OBS's program output to the goggles.

| Download | For |
|---|---|
| `obs-dji-goggles-*-macos-universal.zip` | macOS: run `Install.command` (right-click → Open). |
| `obs-dji-goggles-*-windows-x64.zip` | Windows: run `install.bat`. |

### Quick start

1. **Windows only:** install **DJI Assistant 2 (Consumer Drones Series)** once. It provides the USB driver.
2. Connect the goggles with a **USB-A to USB-C** data cable. USB-C to USB-C won't work.
3. On the goggles, open **More → DJI Virtual Flight**.
4. Start streaming from the app, or in OBS choose **Tools → DJI Goggles: Start / Stop**.

### Notes

- **Goggles 3 / N3 are not supported.** DJI removed this USB video input on those goggles.
- The binaries are unsigned. macOS asks you to confirm the first launch (right-click → Open), and Windows SmartScreen may warn. `SHA256SUMS.txt` lists checksums.
- On macOS, the app needs **Screen Recording** permission. It asks the first time you start streaming.
- **Not yet tested on real goggles.** The protocol, transport and encoder are tested against packets from DJI's software and against simulated goggles. Please open an issue with your results.
