# 修改紀錄

## 0.6.6 — 2026-12-16

第一個公開版本，專案命名為 BlueNest，改寫自 HA-iOS-ANCS 0.4.1。

- 移除通知接收與轉送，改為多手機藍牙在家偵測，每支手機在 HA 有獨立的 device_tracker 與「解除配對」按鈕。
- 最多 4 支手機；藍牙同時連線數 4、Wi-Fi 常駐接收緩衝 6 格，以保留記憶體。
- 離家延遲 1～3600 秒，可由 HA Number 或設定頁調整。
- 設定頁在家中 Wi-Fi 也能以裝置 IP 開啟，可改 Wi-Fi／MQTT、手機名稱、離家延遲、新增／解除配對、重新啟動與完整重置。
- HA 裝置名稱改為「BlueNest xxxxxx」，型號顯示 eFuse 偵測到的晶片封裝，設定 Wi-Fi 改名為 BlueNest-Setup-xxxxxx。
- HA 新增 Wi-Fi SSID、IP 位址、上次啟動診斷項目；裝置資訊顯示型號（晶片型號由 eFuse 偵測）、精簡版本號、MAC 與「造訪」連結。
