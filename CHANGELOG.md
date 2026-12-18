# 修改紀錄

## 0.6.9 — 2026-12-18

- 藍牙改用 NimBLE。修正：重連時加密逾時或中斷，舊版會自動刪除配對金鑰，手機明明在範圍內卻永遠連不上；現在金鑰會保留，下次自動連回。
- 手機上限 4 → 5；可用記憶體約 30 KB → 60 KB。
- 只模擬鍵盤，不再模擬滑鼠；藍牙名稱改為 BlueNest-XXXX。
- Switched to NimBLE. Fix: a timed-out or dropped reconnect used to delete the phone's bond, leaving it unable to reconnect; bonds are now kept.
- Phone limit 4 → 5; free RAM about 30 KB → 60 KB. Keyboard-only HID; Bluetooth name is now BlueNest-XXXX.
