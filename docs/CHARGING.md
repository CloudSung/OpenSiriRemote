# 充電狀態：證據與驗收

## 資料路徑

Siri Remote 原廠 BLE `180F / 2A1A` → ESP32 原始值 → 同一 Battery Service 的 `2BED` → iPadOS 原生電池小工具。`2A19` 百分比路徑保留；不修改 HID report map 或 PnP 身份。

2026-11-29 實機順序確認：未接 Lightning `AF` → 接線 `AB` → 拔線 `AF`。讀取與通知皆有效。切換期間曾短暫 AB/AF 交替，原因未確認，不將暫態解釋為其他功能。

| 原始值 | Power State | 2BED 封包（hex） | 處理依據 |
|---|---|---|---|
| AB | 0023 | 00 23 00 | 本機接線對照＋外部充電狀態研究 |
| AF | 0041 | 00 41 00 | 本機拔線對照＋外部放電狀態研究 |
| 其他／無效／失聯 | 0005 | 00 05 00 | 電池存在、接線未知、充電未知 |

Flags=0，不帶可選 Identifier、Battery Level、Additional Status。Power State 為小端序 uint16：bit 0 電池存在，bits 1–2 有線供電，bits 5–6 充放電狀態。無線供電為 No；充電類型與電量等級不推測。`BB` 未驗證，不宣稱滿電接電圖示已通過。

回呼透過 atomic 交給主迴圈。Power State 變動／主機重連時通知；電量變動仍由原有 `2A19` 通知。失聯或無效讀取取消已知充電狀態。此實作未宣稱取得 Bluetooth 認證。

## iPad 實機驗收

環境：A1962、ESP32-S3、iPadOS 27.0.1。測試韌體 banner 為 `v0.5.0-charge-bas1`，正式整理為 v0.5.1。

- 記錄確認 iPad 讀取 `2BED` 並訂閱通知。
- 接線充電圖示出現、電量百分比及既有操作：使用者確認「有了。都正常」。
- 拔線圖示消失、ESP32 斷電重接後操作／電量／插拔圖示：使用者確認「都正常」。
- 不需清除配對；沒有冒充 Apple 裝置或增加替代 UI。
- 未測：其他 iPadOS／遙控器型號、滿電 BB 狀態、低電量通知。

## 規格來源

- [Apple 官方配件規範](https://developer.apple.com/accessories/Accessory-Design-Guidelines.pdf)，2026-10-30，第 242 頁 §33：自 iPadOS 26.0 支援 BAS 1.1，電量和 Power State 分開通知。
- [Bluetooth BAS 1.1 §3.2](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/BAS_v1.1/out/en/index-en.html)：Battery Level Status 行為。
- [GATT Specification Supplement §3.31](https://btprodspecificationrefs.blob.core.windows.net/gatt-specification-supplement/GATT_Specification_Supplement.pdf)，2026-09-09：欄位與位元編碼。
- [SiriRemote-Linux](https://github.com/Yanndroid/SiriRemote-Linux)：AB/AF/BB 外部觀察。本專案只將 AB/AF 升級為本機插拔已驗證。
