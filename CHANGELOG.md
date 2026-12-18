# 修改紀錄

## 0.6.9 — 2026-12-18

**更新後所有手機都要重新配對一次**（iPhone 先在藍牙設定「忘記」舊裝置，再於設定頁新增配對）。
**All phones must be paired again after updating** (forget the old device in iPhone Bluetooth settings first).

- 藍牙改用 NimBLE。修正：重連時加密逾時或中斷，舊版會自動刪除配對金鑰，手機明明在範圍內卻永遠連不上；現在金鑰會保留，下次自動連回。
- 手機上限 4 → 5；可用記憶體約 30 KB → 60 KB。
- 只模擬鍵盤，不再模擬滑鼠；藍牙名稱改為 BlueNest-XXXX。
- Switched to NimBLE. Fix: a timed-out or dropped reconnect used to delete the phone's bond, leaving it unable to reconnect; bonds are now kept.
- Phone limit 4 → 5; free RAM about 30 KB → 60 KB. Keyboard-only HID; Bluetooth name is now BlueNest-XXXX.

## 0.6.7 — 2026-12-17

- 修正：解除手機配對後，裝置可能每秒重送全部 Home Assistant 設定（約 20 則 MQTT 訊息／秒），且不會自己停止，可能造成 HA 短暫顯示「不可用」。
- Fix: after unpairing a phone, the device could resend all Home Assistant discovery every second (~20 MQTT messages/s) indefinitely, which may cause brief "unavailable" states in HA.

## 0.6.6 — 2026-12-16

第一個公開版本。

- 移除通知接收與轉送，改為多手機藍牙在家偵測，每支手機在 HA 有獨立的 device_tracker 與「解除配對」按鈕。
- 最多 4 支手機；藍牙同時連線數 4、Wi-Fi 常駐接收緩衝 6 格，以保留記憶體。
- 離家延遲 1～3600 秒，可由 HA Number 或設定頁調整。
- 設定頁在家中 Wi-Fi 也能以裝置 IP 開啟，可改 Wi-Fi／MQTT、手機名稱、離家延遲、新增／解除配對、重新啟動與完整重置。
- HA 裝置名稱改為「BlueNest xxxxxx」，型號顯示 eFuse 偵測到的晶片封裝，設定 Wi-Fi 改名為 BlueNest-Setup-xxxxxx。
- HA 新增 Wi-Fi SSID、IP 位址、上次啟動診斷項目；裝置資訊顯示型號（晶片型號由 eFuse 偵測）、精簡版本號、MAC 與「造訪」連結。
