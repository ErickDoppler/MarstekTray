# Marstek Tray

Multi-platform monitor for Marstek Venus power stations (C/D/E/A, E mini):
- **Windows:** tray app.
- **Android:** full-screen power meter.
- **Linux** (Raspberry Pi, Ubuntu, Mint): terminal dashboard.

| Android power meter | Windows tray panel |
|---|---|
| ![Android power meter: 249 W total power out in big neon digits, battery 100 % in a segmented bar, telemetry underneath.](docs/android-meter.png) | ![Marstek Tray panel: Venus E 3.0 at 72 %, charging 1.12 kW from the power line while 311 W goes out of the backup socket; full in 1 h 15 min. The tray icon shows 72.](docs/screenshot.png) |
| ![Android details screen, opened by holding the meter for 1 s.](docs/android-details.png) | ![The Android meter mid-glitch: bands of the big number slip sideways.](docs/android-meter-glitch.png) |
| **Linux terminal dashboard** | |
| ![marstop, the Linux terminal dashboard, on a Raspberry Pi: big power-out digits, gradient battery meter, braille history graph.](docs/linux-top.png) | ![marstop in a small 80x24 terminal.](docs/linux-small.png) |

**[Download the latest release](https://github.com/ErickDoppler/MarstekTray/releases/latest)**:
- **Windows:** a single `MarstekTray.exe`, no installer.
- **Android 9 or later:** `MarstekTray.apk` (see [Android](#android)).
- **Linux:** `marstop-linux-arm64` for a Raspberry Pi with a 64-bit OS; on any other Linux, build it with `linux/build.sh` (see [Linux](#linux-terminal)).

It shows the power drawn from the power line, the inverter output and the battery charge. It can connect two ways; pick one under **Connection** in the tray menu:

- **Wi-Fi**: the official **Marstek Device Local API** (Rev 3.1.2), JSON-RPC over UDP on your LAN.
- **Bluetooth**: the station's Bluetooth LE link, no pairing needed. Marstek does not publish this protocol. The app uses the reverse-engineered layout from [tomquist/hmjs](https://github.com/tomquist/hmjs) (`docs/bluetooth-protocol.md`) and sends only read-only queries (`0x03` status, `0x14` battery).

## Device setup (once)
**Wi-Fi**
1. In the Marstek app, connect the device to Wi-Fi or Ethernet.
2. In the app, enable the Local API and note the UDP port (default 30000).
3. Optional: give the device a fixed IP in your router.

**Bluetooth**
1. The PC needs Bluetooth LE (Windows 10 or later) and must be in range of the station.
2. Close the Marstek app on your phone, or move it out of range. The station may accept only one Bluetooth connection at a time.
3. In the tray menu choose **Connection → Bluetooth**. The app scans for 8 seconds and picks the station by itself if it finds exactly one (names `MST_ACCP_…`, `MST_VNSE3_…`).

The app connects once per update and disconnects again, so the phone app can still get in between updates.

Bluetooth support by model:
| Model | Bluetooth name | Data |
|---|---|---|
| Venus C / E (v1/v2) | `MST_ACCP_…` | charge, AC power, energy stored, battery power (from pack voltage × current), temperature |
| Venus E 3.0 | `MST_VNSE3_…` | the same, with battery power reported by the device |
| Venus A / D | `MST_VNSA_…`, `MST_VNSD_…` | as Venus E 3.0; solar not yet shown over Bluetooth |
| Venus E Mini | `MARS_VNSEM_…` | not supported yet, use Wi-Fi |

Over Bluetooth the device reports one AC power value. When it is negative, the app shows it as **Power line in**; when positive, as **Inverter out**. The backup socket and the operating mode are not available over Bluetooth.

## Use
- The tray icon shows the SOC number. The fill colour is green when charging, amber when discharging, blue when idle and red below 15 %. `?` means no data yet; `!` means the device has gone offline.
- Hover over the icon for a summary. Left-click for the full panel.
- The panel shows power drawn from the line, power out (split into house wiring and the backup socket), battery charge/discharge power, energy stored and temperature.
- While charging it estimates **Full in**; while discharging, **Down to 12% in**, with the clock time. The estimate assumes the current battery power holds, and charging slows near full, so "Full in" tends to come out a little early.
- Right-click for the menu: refresh, Connection (Wi-Fi or Bluetooth), Device (find devices / set IP by hand), update interval, flip power direction, start with Windows, and **Copy diagnostics** (decoded values plus raw Bluetooth replies, for bug reports).
- On first start the app searches the network. If exactly one device answers, it is selected automatically.

Settings are stored in `%APPDATA%\MarstekTray\settings.ini`.

## Values (Wi-Fi)
| Panel row | Source |
|---|---|
| Power line in | `ES.GetStatus.ongrid_power` when it is positive (import) |
| Inverter out | the negative part of `ongrid_power` (feeding the house) + `offgrid_power` (backup socket) |
| Battery | `ES.GetStatus.bat_power`; positive means charging |
| SOC | `Bat.GetStatus.soc` (falls back to `ES.GetStatus.bat_soc`, then `ES.GetMode.bat_soc`) |
| Energy stored | SOC × `rated_capacity` |

The sign conventions come from the ha-marstek-local-api project. If the panel shows "charging" while the battery is actually discharging, turn on **Flip power direction**.

The default poll interval is 60 s. The HA project reports that some devices become unstable when polled faster.

## Android

The `android/` folder holds the same monitor for Android 9 and later. The screenshots are at the top of this page.

To install, download `MarstekTray.apk` from the release on the phone and open it. Android asks you to allow installing apps from that source once.

The status-bar notification plays the tray icon's role: its icon shows the charge %.

Power use is kept low:
- No service runs between updates.
- Android's JobScheduler wakes the app every 15 min (the minimum; 30 min, 1 h, 2 h or off are options). Android batches that wake-up with other apps' work and skips it while the phone's battery is low.
- Each update is one short connect-read-disconnect. Over Bluetooth the app connects straight to the saved address, with no scanning.
- Live updates happen only while the app is on screen: every 10 s on a charger, every 60 s on battery.
- No libraries: about 85 KB.

The app opens on a full-screen landscape **power meter**:
- **Big number:** total power out (house wiring plus backup socket).
- **Battery bar:** a segmented bar with "full in" / "down to 12% in".
- **Telemetry:** temperature, line in, energy stored, firmware and link.

To open the **details screen** (the full panel, setup and Settings), hold the screen or either volume key for 1 second. A ring fills while you hold. Short taps do nothing. To go back to the meter, press Back or the **POWER DISPLAY** button. On first start the app opens the details screen so you can pick the station.

The meter also starts **live mode**: a foreground service that reads the station and keeps the screen on, also while the details screen is open. It reads every 10 s while the phone is on a charger and every 60 s on battery. If a read fails, the last numbers stay on screen; only after three failed reads in a row does the big number show "----" and the status turn to signal lost. Live mode is meant for a phone used as a permanent display on a charger. The meter redraws the full picture only when a new reading arrives. In between, only small animations run: a battery-bar sweep every 5 s, and the big number's glitch every 20 s. That keeps it at about 3 % of one CPU core on a Galaxy Note 3. Stop it with **Stop live mode** in its notification, or under Settings → Live mode.

Permissions: Bluetooth (Android 12+: "Nearby devices"), notifications (Android 13+). On Android 9–11, Location is needed only to scan for the station the first time; later updates connect directly.

Build the APK:
```powershell
cd android
$env:JAVA_HOME = "C:\workenv\jdk"
C:\workenv\gradle\bin\gradle.bat assembleRelease
```
Output: `android\app\build\outputs\apk\release\app-release.apk`. It is signed with the local debug key; a real release key is still to be set up.

## Linux (terminal)

`linux/` holds **marstop**, a btop-style terminal dashboard. It is tested on a Raspberry Pi 3 with Raspberry Pi OS (Debian 13) and should work on Ubuntu, Mint and other distributions with BlueZ:
- **Power out:** big block digits.
- **Battery:** a gradient meter with "full in" / "down to 12% in", plus energy stored and temperature.
- **History:** a braille graph with power out going up and line in mirrored down. It is kept in `~/.cache/marstop/` across restarts.

![marstop in a 120x34 terminal: 347 W power out in big digits, battery 100 % in a gradient meter, history graph below.](docs/linux-top.png)

It needs no libraries: Bluetooth goes through BlueZ, spoken directly over the system D-Bus, and Wi-Fi uses plain UDP.

### Install

**Raspberry Pi with a 64-bit OS:** download `marstop-linux-arm64` from the [latest release](https://github.com/ErickDoppler/MarstekTray/releases/latest). It is statically linked, so it runs on any 64-bit ARM Linux.
```sh
chmod +x marstop-linux-arm64
mkdir -p ~/.local/bin && mv marstop-linux-arm64 ~/.local/bin/marstop
marstop
```

**Any other Linux** (Ubuntu, Mint, 32-bit Raspberry Pi OS…): build it. It takes a minute on a PC and about 2 minutes on a Raspberry Pi 3.
```sh
git clone https://github.com/ErickDoppler/MarstekTray.git
cd MarstekTray
linux/build.sh --deps --install
marstop
```
What `build.sh` does:
- `--deps` installs the compiler, `g++`, with apt, dnf, pacman or zypper, using sudo. Leave it out if you already have one.
- `--install` copies the program to `~/.local/bin`; no sudo is needed. Use `--system` for `/usr/local/bin` instead.
- `--clean` rebuilds from scratch.
- Without options, it only builds `linux/build/marstop`.
- When you run it again, it recompiles only the files that changed.

If the shell says `marstop: command not found` right after the first install, log out and in once: most distributions put `~/.local/bin` on the PATH only when it exists at login. Until then, run `~/.local/bin/marstop`.

If you prefer CMake: `cmake -S linux -B build && cmake --build build`.

### Bluetooth

Bluetooth must be on:
- Run `bluetoothctl power on`. `build.sh` reminds you when it is off.
- If that fails with `org.bluez.Error.Failed`, the radio is blocked. Run `sudo rfkill unblock bluetooth`, then power it on again.

On first start marstop searches for the station and picks it if it finds exactly one. As with the other apps, close the Marstek app on your phone: the station accepts one Bluetooth connection at a time.

On a Raspberry Pi 4 or 400 connected by 2.4 GHz Wi-Fi, Bluetooth LE connections can fail right after connecting, because Wi-Fi and Bluetooth share one radio chip. Use Ethernet or 5 GHz Wi-Fi, a USB Bluetooth dongle, or the Wi-Fi connection mode. A Pi 3 on 2.4 GHz worked in testing.

### Use

| Key | Action |
|---|---|
| `q` | quit |
| `r` | refresh now |
| `s` | search for stations |
| `c` | switch between Bluetooth and Wi-Fi |
| `i` | type the station's IP |
| `+` / `-` | change the reading interval |
| `f` | flip the power direction |
| `d` | write diagnostics to `~/marstop-diagnostics.txt` |

It adapts to the terminal size, down to 60x18:

![marstop in an 80x24 terminal: the same panels, smaller.](docs/linux-small.png)

To run it on a Pi from another computer: `ssh -t pi@<pi-address> marstop`. The `-t` matters, because marstop needs a terminal.

For scripts:
- `marstop --once` prints one line.
- `marstop --json` prints one JSON object.
- `marstop --scan` lists stations.
- `marstop --help` shows all options.

Settings are in `~/.config/marstop/config`. Colours are 24-bit when `COLORTERM` is `truecolor`, otherwise 256 colours. Windows Terminal, GNOME Terminal and the Mint terminal all support 24-bit colour: add `export COLORTERM=truecolor` to `~/.bashrc` on the Pi if colours look flat over SSH.

## Build (Windows)
```powershell
.\build.ps1
```
Uses w64devkit g++, CMake and Ninja from `C:\workenv`. Output: `build\MarstekTray.exe` (static, no DLLs).

The app icon `res/app.ico` is drawn in code by `tools/makeicon.cpp`. To regenerate it:
```powershell
g++ -O2 -std=c++17 tools/makeicon.cpp -o makeicon.exe
.\makeicon.exe res\app.ico preview.png
```
