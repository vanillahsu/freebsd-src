# RP1 PIO 驅動設計規格（`raspberrypi,rp1-pio`）

- **目標硬體**：Raspberry Pi 5（BCM2712 + RP1 南橋）上的 PIO（Programmable I/O）方塊（`raspberrypi,rp1-pio`，位址偏移 `0x40178000`）
- **架構特性**：透過 **RP1 韌體 Mailbox IPC** 控管狀態機與程式載入，而非讓主機端 CPU 直接裸寫全部 PIO 暫存器
- **預計檔案**：
  - `src/sys/arm64/broadcom/bcm2712/rp1_mbox.c` / `rp1_firmware.c`（Phase 1 安全骨架已入樹，預設關閉，尚不能通訊）
  - `src/sys/arm64/broadcom/bcm2712/rp1_pio.c` 與公開標頭 `rp1_pio.h`
- **狀態**：Phase 1 安全骨架已加入原始碼樹（[rp1_pio.c](../../../../sys/arm64/broadcom/bcm2712/rp1_pio.c)、[rp1_pio_ioctl.h](../../../../sys/arm64/broadcom/bcm2712/rp1_pio_ioctl.h)，預設 `hw.rp1_pio.enable=0`、`RP1_PIO_HW_VERIFIED=0`）；目前僅 `PIO_IOC_GET_INFO` 可用，其餘操作皆回傳 `EOPNOTSUPP`

---

## 1. 現有程式碼基礎與關鍵差異

依目前倉庫程式碼（`src/sys/arm64/broadcom/bcm2712/`）盤點：

- `rp1.c` 已將 BAR 1（`RP1_PERIPH_BASE = 0x40000000u`）掛載為 `simplebus`，並提供 61 條 MSI-X 中斷。
- `rp1_gpio.c` 的 `rp1_funcs[]` 表中，**GPIO 0–27 的 func 7 已內建 `"pio"`**，可直接透過 `fdt_pinctrl` 把腳位切換給 PIO 使用。
- 目前樹內已加入 `rp1_pio.c`、`rp1_pio_ioctl.h`、`rp1_mbox.c`、`rp1_firmware.c` 與 `rp1_firmware.h` 安全骨架（預設關閉，尚不能通訊；`rp1_pio` 僅 `PIO_IOC_GET_INFO` 回傳成功，其餘 ioctl 回傳 `EOPNOTSUPP`，且 `MODULE_DEPEND` 尚未從 `bcm2835_firmware` 切換到 `rp1_firmware`）；**尚無 `rp1-common.dtsi` 中的 PIO 與 mailbox 節點**。
- **與 VideoCore mailbox（`bcm2835_firmware.h`）不同**：RP1 PIO 透過 **RP1 晶片內部 Cortex-M3 韌體** 與專用的 RP1 mailbox/RPC 通道通訊，而非 BCM2712 的 `bcm2835-mbox`。

---

## 2. RP1 PIO 韌體 Mailbox IPC 架構（對照 Linux `rp1-pio` / `piolib`）

依據 Raspberry Pi 5 Linux 上游實作（`rp1-mailbox`、`rp1-firmware`、`rp1-pio` 與 userland `piolib`）：

1. **分層關係**：
   ```text
   Userland (piolib 類似函式庫 / 自訂工具)
        │  open("/dev/pio0") + ioctl()
        ▼
   FreeBSD Kernel: rp1_pio (/dev/pio*)
        │  kernel API（供 WS2812 / PWM 等 kernel consumer 直接呼叫）
        ▼
   FreeBSD Kernel: rp1_fw / rp1_mbox
        │  結構化 RPC 命令（RP1 firmware mailbox protocol）
        ▼
   RP1 內部 Cortex-M3 Firmware  ◄──►  RP1 PIO 硬體（0x40178000）
   ```
2. **為何必須經過韌體 IPC**：
   - 早期硬體上主機 CPU 僅能透過 PCIe/AHB 看到部分 PIO FIFO 區域，完整的指令記憶體（instruction RAM）與狀態機設定暫存器由 RP1 內部 Cortex-M3 韌體集中管理。
   - 由韌體序列化存取，可避免多個 userland/kernel consumer 同時修改指令記憶體配置、state machine 配置或 GPIO 資源時產生競爭。
3. **韌體版本依賴**：
   - 必須在 `attach` 時先查詢 RP1 韌體版本與支援的 PIO API；若 Raspberry Pi 5 EEPROM / bootloader 過舊導致 mailbox 逾時或無回應，驅動應安全失敗（回傳 `ENXIO` / `ETIMEDOUT`）並輸出明確提示訊息，不可阻塞開機。
4. **已知限制**：
   - 每筆控制/狀態操作（如 `sm_config`、載入指令、非 DMA 的 FIFO 推送）都需要走 `ioctl()` → mailbox RPC → RP1 Cortex-M3 → 回覆的完整往返，因此**控制面延遲顯著高於 RP2040/RP2350 的 bare-metal PIO**。
   - 高頻寬連續資料串流（例如大量 WS2812 LED 或高取樣率波形）若逐 word 走 mailbox，效能與抖動會受限於 IPC 往返與 PCIe FIFO 行為；需視硬體支援評估批次寫入或 DMA 路徑。

> **實作前核對項目**：本倉庫目前已有 `rp1_firmware.h` 佔位介面，但尚無 `rp1-pio.h`；正式將 `rp1_mbox.c` / `rp1_firmware.c` / `rp1_pio.c` 接上通訊前，須以目標版本的 Raspberry Pi `linux` 倉庫核對精確的 RP1 mailbox 暫存器偏移、RPC message ID、struct 欄位佈局與 `ioctl` 編碼，避免與官方韌體 ABI 不一致。

---

## 3. FreeBSD 驅動介面設計

### 3.1 Character Device（`/dev/pio*`）與 `ioctl` 分類

為每個附掛的 PIO instance 建立 `/dev/pio0`（使用 `make_dev()`），提供與 `piolib` 概念對齊、但符合 FreeBSD `ioccom.h` 規範的 `ioctl` 群組：

- **裝置與狀態查詢**：
  - `PIO_IOC_GET_INFO`：回傳 RP1 韌體版本、PIO 數量、state machine（SM）數、指令記憶體大小。
  - `PIO_IOC_SM_CLAIM` / `PIO_IOC_SM_UNCLAIM` / `PIO_IOC_CLAIM_UNUSED`：取得與釋放 SM 所有權（綁定至 `struct cdev` 對應的 file handle，行程意外結束時於 `close` 自動釋放並停用 SM）。
- **指令記憶體管理**：
  - `PIO_IOC_ADD_PROGRAM`：載入 PIO 指令陣列（最多 32 instructions，含 origin 偏好與回傳實際 offset）。
  - `PIO_IOC_REMOVE_PROGRAM`：移除已載入程式並釋放指令空間。
- **State Machine 配置與控制**：
  - `PIO_IOC_SM_INIT` / `PIO_IOC_SM_CONFIG`：設定 clock divider、in/out/set/sideset pin base & count、shift 方向、autopull/autopush 門檻、wrap 位址。
  - `PIO_IOC_SM_SET_ENABLED` / `PIO_IOC_SM_RESTART` / `PIO_IOC_SM_EXEC`：啟停 SM、重設狀態或單步執行指令。
- **資料與 GPIO 介面**：
  - `PIO_IOC_SM_PUT` / `PIO_IOC_SM_GET`：單筆 FIFO 讀寫（支援阻塞與非阻塞逾時）。
  - `PIO_IOC_SM_XFER_BUF`（建議）：批次寫入/讀取緩衝區（減少 userland-kernel 與 IPC 往返次數）。
  - `PIO_IOC_GPIO_INIT` / `PIO_IOC_SM_SET_PINS` / `PIO_IOC_SM_SET_PINDIRS`：初始化 pin 至 `func 7`（`"pio"`）或覆寫方向/電位。
- **權限**：預設裝置權限建議 `0660`（`root:wheel` 或專用群組），因 PIO 可任意驅動 GPIO 0–27，不應開放一般使用者任意寫入。

### 3.2 鎖定（Locking）模型

- **全域 Firmware Mailbox 序列化**：`rp1_mbox` / `rp1_fw` 層以 `sx` lock（`sx_xlock`）或 `mtx`（`MTX_DEF`，若採 sleeping wait）序列化一次性的 RPC 請求-回覆交易，確保不會有多個 SM 請求交錯覆寫 mailbox 緩衝區；逾時須有明確上限（例如 50–100 ms），避免 RP1 韌體無回應時永久卡死。
- **Per-PIO / Per-SM 所有權**：`rp1_pio` 以 `sc->mtx`（`MTX_DEF`）保護 SM claim 狀態表、程式參考計數與 per-fd 追蹤結構。
- **避免鎖順序反轉**：固定鎖順序為 `rp1_pio sc->mtx` → 釋放後或僅在無 `MTX_DEF` 持有時呼叫可 sleep 的 `rp1_fw_call()`（或全採 `sx` lock），禁止持有 `MTX_SPIN` 呼叫 IPC。
- **中斷與喚醒**：若 RP1 mailbox 回覆採 MSI-X 中斷，ISR 僅設定完成旗標並 `wakeup()` 等待中的執行緒；若初期採 polling，須使用短間隔 `DELAY()` + `pause_sbt()` 退避，避免佔滿 CPU。

### 3.3 延遲與效能考量

- **控制面 vs. 資料面分離**：
  - 控制命令（`ADD_PROGRAM`、`SM_CONFIG`）允許 ms 等級延遲，直接走 mailbox RPC。
  - 資料串流（如 WS2812、PWM duty 更新、DShot）應盡量在 `ioctl` 內支援 **批次陣列提交**，降低 syscall 次數；並於規格階段預留 kernel 端直接寫入 TX FIFO 或接上 `rp1_dma` 的介面空間。
- **可觀測性**：提供 `hw.rp1_pio.*` sysctl，回報 firmware version、RPC 成功/逾時次數、平均/最大 RPC 延遲（微秒），協助現場排查 bootloader 版本與延遲問題。

---

## 4. Kernel Consumers 規劃

將 `rp1_pio` 設計為可同時服務 userland（`/dev/pio*`）與 kernel consumer 的內部 provider（透過 `rp1_pio_if` 或導出函式）：

1. **WS2812 / Addressable LED**：
   - 使用單一 SM 與 GPIO（0–27，func 7 `"pio"`），依 800 kHz 時序輸出 GRB bitstream。
   - 嚴格時序敏感：若 RGB 資料量大，需配合批次 FIFO 寫入或後續 DMA 路徑避免 reset pulse 提前觸發導致燈珠閃爍。
2. **PIO PWM（軟體擴充 PWM 通道）**：
   - 當硬體 `rp1_pwm`（4 通道）不足時，可由 SM 產生額外 PWM 輸出，並可選擇性掛接至 FreeBSD `pwmbus(4)`（對齊 `rp1_pwm.c` 的 `pwmbus_if.m` 介面）。
3. **資源衝突防護**：
   - Kernel consumer 與 `/dev/pio*` 共用同一組 SM claim 機制，避免雙方誤搶同一個 state machine 或指令記憶體區域；GPIO pinmux 建議由 `rp1_gpio` 的 `fdt_pinctrl` 在 DTS 中宣告，明確化腳位歸屬。

---

## 5. DTS 節點需求

需於 `rp1-common.dtsi` 或 overlay 補齊兩個節點（並於 `rp1.c` 確認 attach 順序：mailbox / firmware provider 必須先於 `rp1_pio`）：

- `rp1_mailbox` / `rp1_firmware`：描述 mailbox 暫存器範圍、IRQ 與 firmware compatible。
- `rp1_pio`：`compatible = "raspberrypi,rp1-pio"`、`reg = <0x0 0x40178000 0x0 ...>`、`clocks` 與 firmware phandle（`raspberrypi,rp1-firmware`）。
- Pinmux：consumer overlay 於 `rp1_gpio` 下設定 `pins = "gpioX"; function = "pio";`（對應 `rp1_gpio.c` 的 func 7，僅適用於 GPIO 0–27）。

---

## 6. 驗證計畫

1. **Firmware IPC 握手**：開機時確認 `rp1_mbox` / `rp1_fw` 成功取得 RP1 韌體版本；模擬或測試逾時路徑，確認不會 panic 或永久掛起。
2. **Claim / Release 與異常清理**：userland 程式開啟 `/dev/pio0`、claim SM 並載入測試程式後以 `SIGKILL` 終止，確認 `close` 路徑正確停用 SM 並釋放資源，再次 claim 不會回傳 `EBUSY`。
3. **基礎功能驗證**：載入簡單方波/blink PIO 程式至 GPIO（func 7 `"pio"`），以邏輯分析儀量測頻率與 duty cycle。
4. **延遲量測**：透過 sysctl 或 microbenchmark 量測 `SM_PUT` / `SM_EXEC` 的 mailbox RPC 往返延遲（P50 / P99 / max）。
5. **並發壓力測試**：多行程同時操作不同 SM，驗證鎖定與指令記憶體配置無競爭或 corruption。
6. **Kernel Consumer 實測**：以 WS2812 燈條或 PIO PWM 輸出驗證實際時序穩定度。

---

## 7. 待決問題（Open Questions）

1. **RP1 Mailbox ABI 細節**：需核對目標 Raspberry Pi 5 EEPROM 韌體所對應的 Linux `rp1_mailbox` / `rp1_firmware` / `rp1_pio` 精確暫存器偏移、RPC opcodes 與 struct 佈局（目前本樹無相關標頭檔）。
2. **`ioctl` 相容性策略**：`/dev/pio0` 要直接相容 Linux `rp1_pio` 的 `ioctl` 定義（利於移植 `piolib`），還是定義精簡的 FreeBSD 原生 `ioctl` ABI？
3. **Attach 順序**：`rp1.c` 目前僅有 `FIXED_CLOCK` / `CLOCKS` / `GPIO` / `OTHER` 四階，是否需要新增 `RP1_ORDER_MBOX` / `RP1_ORDER_FIRMWARE` 確保 `rp1_pio` attach 時 IPC 已就緒？
4. **資料面直通能力**：針對 WS2812 / DShot 等對延遲敏感的負載，是否要進一步確認目標韌體與硬體版本是否支援 host 直寫 FIFO 或 `rp1_dma` 配合 PIO DREQ？
5. **第一批 Kernel Consumer**：初期是否只交付 `/dev/pio0` userland 介面，還是同步實作 `pwmbus` 或 WS2812 示範驅動？
