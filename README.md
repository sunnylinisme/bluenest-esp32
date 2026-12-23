# BlueNest

ESP32 藍牙在家偵測，給 Home Assistant 用。

[English](README.en.md)

用一塊 **ESP32**（已在 ESP32-PICO-D4 上實測）以藍牙判斷手機是否在家，透過 MQTT Discovery 自動在 Home Assistant 建立每支手機的 `device_tracker`。

## 功能

- 最多 **5 支手機**，每支各自命名、各自在家／離家。
- 手機藍牙完成加密驗證即判定在家；斷線超過「離家延遲」才判定離家（1～3600 秒，預設 120，可在 HA 或設定頁調整）。
- Home Assistant 會出現：
  - 每支手機的在家狀態與「解除配對」按鈕
  - 「新增手機」、「重新啟動」按鈕、離家延遲設定
  - 診斷：Wi-Fi SSID、IP 位址、Wi-Fi 訊號強度、每支手機的藍牙訊號強度、上次啟動、橋接器連線狀態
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
| `bluenest-x.y.z.app.bin` | 在設定頁「更新韌體」上傳用 | — |

```text
pip install esptool
# 新機（會清除設定與配對）
esptool --chip esp32 -p COM3 -b 115200 write-flash 0x0 bluenest-x.y.z.factory.bin
```

### 更新韌體（不用接 USB）

裝好之後，更新都可以無線完成，設定與配對會保留：

- **Home Assistant**：BlueNest 每 6 小時檢查一次 GitHub。有新版時，HA 的「韌體」會顯示可更新，按「安裝」即可。
- **設定頁**：管理區的「更新韌體」，上傳 `bluenest-x.y.z.app.bin`。

更新後若新版開機失敗，會自動退回原本的版本。BlueNest 需要能連上網際網路，HA 才會看到新版。

部分板子在 460800 baud 下會連線失敗，建議用 115200。

## 第一次設定

1. 刷完後，用手機或電腦連上 Wi-Fi `BlueNest-Setup-xxxxxx`，開啟 `http://192.168.4.1`。
2. 填入家中 Wi-Fi（2.4 GHz）與 Home Assistant 使用的 MQTT 伺服器，按「儲存並連線」。
3. 按「新增手機配對」（或 HA 裡的「新增手機」），在手機的藍牙設定選取 `BlueNest-XXXX`，按「配對」即可，不用輸入號碼。一次配對一支。
4. 配對完成後，HA 會自動出現該手機。之後手機會自動重新連線，不用再配對。

長按設定按鈕（GPIO39）3 秒也能開啟設定 Wi-Fi。

## 注意事項與限制

- **最多 5 支**：使用 NimBLE 藍牙堆疊，4 支同時連線時實測可用記憶體約 60 KB。iPhone 會以 15 ms 間隔連線，支數越多越佔天線時間，因此上限保守設為 5（已實測 4 支）。
- **配對不會因斷線遺失**：重連逾時或在訊號邊緣中斷時，配對金鑰會保留，下次自動連回；只有手動「解除配對」才會刪除。
- **藍牙 HID**：裝置以 HID 鍵盤身分連線，iPhone 才會在背景維持連線並自動回連；韌體不會送出任何按鍵。
- **Android**：已實測可配對（Galaxy A55）。部分 Android 連上藍牙鍵盤後會隱藏螢幕鍵盤，可到「設定 → 一般管理／系統 → 實體鍵盤」開啟「顯示螢幕鍵盤」。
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

## 授權

MIT License，見 [LICENSE](LICENSE)。部分程式碼來自 [HA-iOS-ANCS](https://github.com/1bobby-git/HA-iOS-ANCS)。
