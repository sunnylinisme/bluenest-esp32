# 修改紀錄

## 0.7.5 — 2026-12-23

- 新增每支手機的「藍牙訊號強度」與 ESP32 的「Wi-Fi 訊號強度」，HA 與設定頁都看得到。
- 手機藍牙短暫斷線又連回時，HA 不再重算「幾分鐘前」；手機實體因此不再提供 `connected` 屬性。
- Added a Bluetooth signal sensor for each phone and a Wi-Fi signal sensor for the ESP32, in HA and on the web page.
- A brief Bluetooth drop no longer resets the "x minutes ago" time in HA; the phone entity therefore no longer has a `connected` attribute.

## 0.7.2 — 2026-12-22

- 修正 HA「上次啟動」每隔幾分鐘就多一筆活動紀錄；現在只有真的重開機才會更新。
- Fixed the "last boot" sensor logging a new HA activity entry every few minutes; it now changes only on a real reboot.

## 0.7.1 — 2026-12-18

第一個公開版本。

- ESP32 藍牙在家偵測，透過 MQTT Discovery 自動出現在 Home Assistant。
- 最多 5 支手機，每支有獨立的追蹤器、名稱與解除配對按鈕。
- 離家延遲 1～3600 秒，可在 HA 或設定頁調整。
- 支援 iPhone 與 Android；配對不用輸入號碼。
- 使用 NimBLE 藍牙堆疊，多支手機可同時連回；重連中斷或逾時時配對會保留，下次自動連回。
- 以 HID 鍵盤身分連線，讓 iPhone 在背景維持連線；不會送出任何按鍵。
- 繁體中文設定頁，可在家中區網開啟：Wi-Fi／MQTT、手機配對與解除、重新啟動、完整重置。
- 無線更新：HA 韌體更新一鍵安裝，或在設定頁上傳；新版開機失敗會自動退回。
- HA 診斷資訊：Wi-Fi SSID、IP、上次啟動、晶片型號、MAC 與設定頁連結。

First public release.

- Bluetooth presence on ESP32, discovered automatically by Home Assistant over MQTT.
- Up to 5 phones, each with its own tracker, name and unpair button.
- Away delay of 1–3600 s, adjustable in HA or the web page.
- Works with iPhone and Android; pairing needs no passkey.
- NimBLE stack; several phones can reconnect at once, and pairings are kept when a reconnect drops or times out.
- Connects as a BLE HID keyboard so iPhones keep the link alive; no keys are ever sent.
- Traditional Chinese web page on the home LAN for Wi-Fi/MQTT, pairing, unpairing, restart and full reset.
- Wireless updates from Home Assistant or the web page, with automatic rollback.
- HA diagnostics: Wi-Fi SSID, IP, last boot, chip model, MAC and a link to the web page.
