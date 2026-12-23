# BlueNest

Bluetooth presence detection for Home Assistant on an ESP32.

[繁體中文](README.md)

Firmware for an **ESP32** (tested on ESP32-PICO-D4) that detects whether phones are home over Bluetooth LE and publishes one Home Assistant `device_tracker` per phone through MQTT Discovery.

## Features

- Up to **5 phones**, each with its own name and home/away state.
- A phone is home once its encrypted BLE link is authenticated; it is away after staying disconnected longer than the away delay (1–3600 s, default 120, adjustable from HA or the web page).
- Home Assistant gets per-phone trackers and unpair buttons, "add phone" and restart buttons, the away delay, and diagnostics (Wi-Fi SSID, IP address, Wi-Fi signal, Bluetooth signal per phone, last boot). The device page shows model, firmware version, MAC and a "Visit" link to the web page.
- Traditional Chinese web page, reachable at the device IP on your LAN: Wi-Fi/MQTT settings, phone names, away delay, pairing/unpairing, restart and full reset.
- Phone notifications are never read or forwarded; there is no audio service.

## Flashing

- **Browser (recommended):** open the [web installer](https://sunnylinisme.github.io/bluenest-esp32/) in desktop Chrome or Edge, connect the ESP32 over USB and click install. Erase on a new device; don't erase to keep existing pairings.
- **Manual:** download from [Releases](../../releases). Write `*.factory.bin` at `0x0` for a new device (115200 baud).
- **Updates (no USB):** Home Assistant shows a firmware update entity; BlueNest checks GitHub every 6 hours and installs with one click. You can also upload `*.app.bin` under "更新韌體" on the device web page. Settings and pairings are kept, and a build that fails to boot rolls back automatically.

## First setup

Join the `BlueNest-Setup-xxxxxx` Wi-Fi, open `http://192.168.4.1`, enter your 2.4 GHz Wi-Fi and MQTT broker, then pair phones one at a time with "新增手機配對" (or the HA "add phone" button); no passkey is needed, just tap "Pair". Holding the setup button (GPIO39) for 3 s also opens the setup Wi-Fi.

## Limits

- 5 phones maximum. Uses the NimBLE stack (about 60 KB free with 4 connected). iPhones connect at a 15 ms interval, so more phones mean more radio time; 4 have been tested.
- Pairings survive dropped reconnects: a timeout at the edge of range keeps the keys, and only an explicit unpair deletes them.
- The device connects as a BLE HID keyboard so iOS keeps the link alive and reconnects on its own; no input is ever sent.
- Android pairing is tested (Galaxy A55). Some Android phones hide the on-screen keyboard while a Bluetooth keyboard is connected; turn on "Show on-screen keyboard" under physical keyboard settings. Full reset is not yet verified on hardware.
- The LAN web page has no password; use it only on a trusted home network. See [SECURITY.md](SECURITY.md).

## Build

ESP-IDF 6.0.2:

```text
idf.py -D SDKCONFIG=sdkconfig.bluenest -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.bluenest" set-target esp32 build
```

## License

MIT License, see [LICENSE](LICENSE). Portions of the code come from [HA-iOS-ANCS](https://github.com/1bobby-git/HA-iOS-ANCS).
