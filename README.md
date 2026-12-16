# BlueNest

ESP32 藍牙在家偵測，給 Home Assistant 用。

[English](README.en.md)

用一塊 **ESP32**（已在 ESP32-PICO-D4 上實測）以藍牙判斷手機是否在家，透過 MQTT Discovery 自動在 Home Assistant 建立每支手機的 `device_tracker`。

## 功能

- 最多 **4 支手機**，每支各自命名、各自在家／離家。
- 手機藍牙完成加密驗證即判定在家；斷線超過「離家延遲」才判定離家（1～3600 秒，預設 120，可在 HA 或設定頁調整）。
- Home Assistant 會出現：
  - 每支手機的在家狀態與「解除配對」按鈕
  - 「新增手機」、「重新啟動」按鈕、離家延遲設定
  - 診斷：Wi-Fi SSID、IP 位址、上次啟動、橋接器連線狀態
  - 裝置資訊含型號、韌體版本、MAC，以及可直接開啟設定頁的「造訪」連結
- 繁體中文設定頁，連上家中 Wi-Fi 後可用裝置 IP 開啟：改 Wi-Fi／MQTT、改手機名稱、離家延遲、新增／解除配對、重新啟動、完整重置。
- 不讀取、不轉送手機通知，也沒有音訊功能。

## 刷韌體

### 方法一：網頁一鍵刷（建議）

用電腦版 Chrome 或 Edge 開啟 **[網頁刷機頁](https://sunnylinisme.github.io/bluenest-esp32/)**，USB 接上 ESP32，按「連接並安裝」。

- **新機**：安裝時選擇清除裝置。
- **已在使用、要保留配對**：選擇不清除。

### 方法二：手動下載刷

到 [Releases](../../releases) 下載：

| 檔案 | 用途 | 寫入位址 |
|---|---|---|
| `bluenest-x.y.z.factory.bin` | 新機完整安裝（含 bootloader 與分區表） | `0x0` |
| `bluenest-x.y.z.app.bin` | 已在使用的裝置更新，保留配對與設定 | `0x10000` |

```text
pip install esptool
# 新機
esptool --chip esp32 -p COM3 -b 115200 write-flash 0x0 bluenest-x.y.z.factory.bin
# 更新（保留配對）
esptool --chip esp32 -p COM3 -b 115200 write-flash 0x10000 bluenest-x.y.z.app.bin
```

部分板子在 460800 baud 下會連線失敗，建議用 115200。

## 第一次設定

1. 刷完後，用手機或電腦連上 Wi-Fi `BlueNest-Setup-xxxxxx`，開啟 `http://192.168.4.1`。
2. 填入家中 Wi-Fi（2.4 GHz）與 Home Assistant 使用的 MQTT 伺服器，按「儲存並連線」。
3. 按「新增手機配對」（或 HA 裡的「新增手機」），在 iPhone「設定 → 藍牙」選取裝置，輸入配對碼 `123456`。一次配對一支。
4. 配對完成後，HA 會自動出現該手機。之後手機會自動重新連線，不用再配對。

長按設定按鈕（GPIO39）3 秒也能開啟設定 Wi-Fi。

## 注意事項與限制

- **最多 4 支**：ESP32 只有約 520 KB RAM，Wi-Fi 與藍牙同時運作時剩餘記憶體有限。4 支同時連線時實測可用記憶體約 20～33 KB。
- **藍牙 HID**：裝置以 HID（鍵盤／滑鼠）身分連線，iPhone 才會在背景維持連線；韌體不會送出任何按鍵或移動。iPhone 若開啟「輔助使用 → 觸控 → 輔助觸控」，重連時可能短暫出現小白點，沒開的不會。
- **Android**：未測試。
- **完整重置**：會清除 Wi-Fi／MQTT 設定、所有手機配對與名單，並移除 HA 中本裝置的項目。此功能尚未實機驗證。
- **區網設定頁沒有密碼**：同一個區網內的人都能開啟設定頁修改設定，詳見 [SECURITY.md](SECURITY.md)。
- **按鈕腳位**：設定按鈕預設 GPIO39（低電位為按下，例如 M5Stack ATOM Lite）。按鈕不在 GPIO39 的板子仍可用 HA 與設定頁操作；要用實體按鈕需修改 `CONFIG_PRESENCE_SETUP_GPIO` 後自行建置。
- **Flash**：需要 4 MB 以上。

## 自行建置

需要 ESP-IDF 6.0.2。

```text
idf.py -D SDKCONFIG=sdkconfig.bluenest -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.bluenest" set-target esp32
idf.py -D SDKCONFIG=sdkconfig.bluenest -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.bluenest" build
```

測試：

```text
python tools/run_host_tests.py
python -m pytest -q tools/tests
```

## 來源與授權

本專案改寫自 [1bobby-git/HA-iOS-ANCS](https://github.com/1bobby-git/HA-iOS-ANCS)（MIT License），移除了通知轉送，改為多手機在家偵測。依 MIT 授權保留原作者版權聲明，見 [LICENSE](LICENSE)。
