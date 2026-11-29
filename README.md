# OpenSiriRemote

以 ESP32-S3 將第一代 Siri Remote 的按鍵與觸控板轉成 iPadOS 原生 BLE HID，並轉發遙控器自身的電量與充電狀態。遙控器保留原廠韌體，iPad 不需安裝 App。

## 已驗證環境

- Siri Remote A1962（第一代、白圈 Menu 鍵）。其他型號未驗證。
- ESP32-S3 N16R8 / WROOM-S3，Flash 16 MB，建置時 PSRAM disabled。
- Arduino ESP32 core 3.3.12、NimBLE-Arduino 2.5.1。
- 充電圖示實測：iPadOS 27.0.1，2026-11-29 使用者確認。

## 功能

- 游標、輕點、實體點擊與拖曳；雙指捲動、右側約 1% 邊緣捲動。
- Menu / TV 的既有多擊操作與 D-pad 模式、音量及播放控制；Siri 鍵停用。
- BLE 自動重連、遙控器電量百分比、iPad 電池小工具原生充電圖示。
- 標準 Mouse / Keyboard / Consumer Control HID；不冒充 Apple 配件身份。

Menu 單擊為 Home；TV 單擊切換 Mouse / D-pad，TV 雙擊為 App Switcher。App 對方向鍵與快捷鍵支援不一，不能視為 tvOS 遙控器的完整替代。

## 建置與使用

1. 安裝 Arduino CLI 與上述版本的 ESP32 core、NimBLE-Arduino。
2. 複製 `firmware/RemoteBridge/local_config.example.h` 為同目錄的 `local_config.h`，填入自己的 Siri Remote BLE MAC（小寫）。此私人檔案不進 Git。
3. 使用下列設定編譯；以 `arduino-cli board list` 確認自己的 ESP32 連接埠後再上傳。

```sh
arduino-cli compile --fqbn 'esp32:esp32:esp32s3:USBMode=hwcdc,CDCOnBoot=cdc,FlashSize=16M,PSRAM=disabled,DebugLevel=verbose' firmware/RemoteBridge
arduino-cli upload --fqbn 'esp32:esp32:esp32s3:USBMode=hwcdc,CDCOnBoot=cdc,FlashSize=16M,PSRAM=disabled,DebugLevel=verbose' -p '<ESP32_PORT>' firmware/RemoteBridge
arduino-cli monitor -p '<ESP32_PORT>' --config baudrate=115200
```

此專案只連線至指定的遙控器，不會任意配對周圍 HID 裝置。首次讓遙控器可被探索後，在 iPad 藍牙設定連接 `OpenSiriRemote`。已配對使用者正常更新不需清除配對資料。

## 充電狀態與限制

v0.5.1 以實測的 `180F/2A1A` 狀態轉成標準 `2BED`。Apple 文件列出 iPadOS 26.0 起支援 BAS 1.1；本專案僅在上述版本與硬體完成實測。未知狀態不猜測，滿電接電狀態 `0xBB` 尚未實測，回報未知。百分比可能已達 100% 而遙控器仍回報充電。

不提供替代通知或自訂 UI。低電量系統通知未驗證。詳見 [充電研究與驗收](docs/CHARGING.md)、[維護與回退](docs/DEVELOPMENT.md)。

## 參考

- [SiriRemote-Linux](https://github.com/Yanndroid/SiriRemote-Linux)：遙控器 GATT 與封包研究。
- [NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino/tree/2.5.1)：BLE 函式庫（獨立安裝，未隨本專案散布）。
- [Apple Accessory Design Guidelines](https://developer.apple.com/accessories/Accessory-Design-Guidelines.pdf)：BLE Battery Service。
- [Bluetooth SIG BAS 1.1](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/BAS_v1.1/out/en/index-en.html)。
