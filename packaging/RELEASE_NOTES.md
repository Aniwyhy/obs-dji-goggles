Stream OBS's output to **DJI Goggles 2** and **DJI Goggles Integra** over a USB cable. It works on stock goggles firmware through the goggles' **DJI Virtual Flight** mode.

### Downloads

| Platform | File |
|---|---|
| macOS 12+ (Apple Silicon and Intel) | `obs-dji-goggles-*-macos-universal.zip` |
| Windows 10/11 64-bit | `obs-dji-goggles-*-windows-x64.zip` |

Each zip contains the OBS plugin, an installer script, the `goggles-send` command-line tool, and `INSTALL.txt`.

### Quick start

1. **Windows only:** install **DJI Assistant 2 (Consumer Drones Series)** once. It provides the USB driver.
2. Run the installer: `Install.command` on macOS (right-click → Open), `install.bat` on Windows. Then restart OBS.
3. Set OBS to 1920×1080 at 60 FPS.
4. Connect the goggles with a **USB-A to USB-C** data cable. USB-C to USB-C won't work.
5. On the goggles, open **More → DJI Virtual Flight**.
6. In OBS, choose **Tools → DJI Goggles: Start / Stop**.

### Notes

- **Goggles 3 / N3 are not supported.** DJI removed this USB video input on those goggles.
- The binaries are unsigned. macOS asks you to confirm opening the installer, and Windows SmartScreen may warn. `SHA256SUMS.txt` lists checksums.
- **First release.** The protocol and transport are tested against packets from DJI's software and against simulated goggles, but not yet on real goggles. Please open an issue with your results and the `[dji-goggles]` lines from the OBS log.
