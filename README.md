# Marstek Tray

Windows tray monitor and Android power meter for Marstek Venus power stations (C/D/E/A, E mini).

![Marstek Tray panel: Venus E 3.0 at 72 %, charging 1.12 kW from the power line while 311 W goes out of the backup socket; full in 1 h 15 min. The tray icon shows 72.](docs/screenshot.png)

**[Download the latest release](https://github.com/ErickDoppler/MarstekTray/releases/latest)**:
- **Windows:** a single `MarstekTray.exe`, no installer.
- **Android 9 or later:** `MarstekTray.apk` (see [Android](#android)).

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

The `android/` folder holds the same monitor for Android 9 and later.

![Android power meter: 249 W total power out in big neon digits, battery 100 % in a segmented bar, "down to 12% in more than 2 days", telemetry underneath.](docs/android-meter.png)

| Details screen (hold 1 s) | The big number's glitch, once every 20 s |
|---|---|
| ![Android details screen: the same panel as the Windows popup, with live mode on.](docs/android-details.png) | ![The power meter mid-glitch: bands of the big number slip sideways.](docs/android-meter-glitch.png) |

To install, download `MarstekTray.apk` from the release on the phone and open it. Android asks you to allow installing apps from that source once.

The status-bar notification plays the tray icon's role: its icon shows the charge %.

Power use is kept low:
- No service runs between updates.
- Android's JobScheduler wakes the app every 15 min (the minimum; 30 min, 1 h, 2 h or off are options). Android batches that wake-up with other apps' work and skips it while the phone's battery is low.
- Each update is one short connect-read-disconnect. Over Bluetooth the app connects straight to the saved address, with no scanning.
- Live updates every 60 s happen only while the app is on screen.
- No libraries: about 85 KB.

The app opens on a full-screen landscape **power meter**:
- **Big number:** total power out (house wiring plus backup socket).
- **Battery bar:** a segmented bar with "full in" / "down to 12% in".
- **Telemetry:** temperature, line in, energy stored, firmware and link.

To open the **details screen** (the full panel, setup and Settings), hold the screen or either volume key for 1 second. A ring fills while you hold. Short taps do nothing. To go back to the meter, press Back or the **POWER DISPLAY** button. On first start the app opens the details screen so you can pick the station.

The meter also starts **live mode**: a foreground service that reads the station every 60 s and keeps the screen on, also while the details screen is open. Live mode is meant for a phone used as a permanent display on a charger. The meter redraws the full picture only when a new reading arrives. In between, only small animations run: a battery-bar sweep every 5 s, and the big number's glitch every 20 s. That keeps it at about 3 % of one CPU core on a Galaxy Note 3. Stop it with **Stop live mode** in its notification, or under Settings → Live mode.

Permissions: Bluetooth (Android 12+: "Nearby devices"), notifications (Android 13+). On Android 9–11, Location is needed only to scan for the station the first time; later updates connect directly.

Build the APK:
```powershell
cd android
$env:JAVA_HOME = "C:\workenv\jdk"
C:\workenv\gradle\bin\gradle.bat assembleRelease
```
Output: `android\app\build\outputs\apk\release\app-release.apk`. It is signed with the local debug key; a real release key is still to be set up.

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
