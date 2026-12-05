# Marstek Tray

Windows tray monitor for Marstek Venus power stations (C/D/E/A, E mini).

It shows the power drawn from the power line, the inverter output and the battery charge. Data comes from the **Marstek Device Local API** (Rev 3.1.2), which is JSON-RPC over **UDP on the LAN**. The API does not use Bluetooth.

## Device setup (once)
1. In the Marstek app, connect the device to Wi-Fi or Ethernet.
2. In the app, enable the Local API and note the UDP port (default 30000).
3. Optional: give the device a fixed IP in your router.

## Use
- The tray icon shows the SOC number. The fill colour is green when charging, amber when discharging, blue when idle and red below 15 %. `?` means no data yet; `!` means the device has gone offline.
- Hover over the icon for a summary. Left-click for the full panel.
- Right-click for the menu: refresh, Device (find devices on the network / set IP by hand), update interval, flip power direction, start with Windows.
- On first start the app searches the network. If exactly one device answers, it is selected automatically.

Settings are stored in `%APPDATA%\MarstekTray\settings.ini`.

## Values
| Panel row | Source |
|---|---|
| Power line in | `ES.GetStatus.ongrid_power` when it is positive (import) |
| Inverter out | the negative part of `ongrid_power` (feeding the house) + `offgrid_power` (backup socket) |
| Battery | `ES.GetStatus.bat_power`; positive means charging |
| SOC | `Bat.GetStatus.soc` (falls back to `ES.GetStatus.bat_soc`, then `ES.GetMode.bat_soc`) |
| Energy stored | SOC × `rated_capacity` |

The sign conventions come from the ha-marstek-local-api project. If the panel shows "charging" while the battery is actually discharging, turn on **Flip power direction**.

The default poll interval is 60 s. The HA project reports that some devices become unstable when polled faster.

## Build
```powershell
.\build.ps1
```
Uses w64devkit g++, CMake and Ninja from `C:\workenv`. Output: `build\MarstekTray.exe` (static, no DLLs).

The app icon `res/app.ico` is drawn in code by `tools/makeicon.cpp`. To regenerate it:
```powershell
g++ -O2 -std=c++17 tools/makeicon.cpp -o makeicon.exe
.\makeicon.exe res\app.ico preview.png
```
