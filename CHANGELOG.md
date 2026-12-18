# 修改紀錄

## 0.6.9 — 2026-12-18

第一個公開版本。

- ESP32 藍牙在家偵測，透過 MQTT Discovery 自動出現在 Home Assistant。
- 最多 5 支手機，每支有獨立的追蹤器、名稱與解除配對按鈕。
- 離家延遲 1～3600 秒，可在 HA 或設定頁調整。
- 使用 NimBLE 藍牙堆疊；重連中斷或逾時時配對會保留，下次自動連回。
- 以 HID 鍵盤身分連線，讓 iPhone 在背景維持連線；不會送出任何按鍵。
- 繁體中文設定頁，可在家中區網開啟：Wi-Fi／MQTT、手機配對與解除、重新啟動、完整重置。
- HA 診斷資訊：Wi-Fi SSID、IP、上次啟動、晶片型號、MAC 與設定頁連結。

First public release.

- Bluetooth presence on ESP32, discovered automatically by Home Assistant over MQTT.
- Up to 5 phones, each with its own tracker, name and unpair button.
- Away delay of 1–3600 s, adjustable in HA or the web page.
- NimBLE stack: pairings are kept when a reconnect drops or times out.
- Connects as a BLE HID keyboard so iPhones keep the link alive; no keys are ever sent.
- Traditional Chinese web page on the home LAN for Wi-Fi/MQTT, pairing, unpairing, restart and full reset.
- HA diagnostics: Wi-Fi SSID, IP, last boot, chip model, MAC and a link to the web page.
