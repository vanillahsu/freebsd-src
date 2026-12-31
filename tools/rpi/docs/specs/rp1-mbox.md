# RP1 Mailbox / Firmware 傳輸層設計規格（`rp1_mbox` / `rp1_firmware`）

- **目標硬體**：Raspberry Pi 5（BCM2712 + RP1 南橋）內部 Cortex-M3 韌體通訊通道
- **相依消費端**：[rp1_pio.c](../../../../sys/arm64/broadcom/bcm2712/rp1_pio.c)（`raspberrypi,rp1-pio`，規格見 [rp1-pio.md](./rp1-pio.md)）
- **狀態**：Phase 1 安全骨架已入樹（預設關閉，`hw.rp1_mbox.enable=0`、`hw.rp1_firmware.enable=0`），尚不能通訊；`rp1_pio.c` 目前以 `RP1_PIO_HW_VERIFIED = 0` 與 `hw.rp1_pio.enable = 0` 安全骨架存在

---

## 1. 為何需要獨立於 `bcm2835_firmware` 的 RP1 傳輸層

目前 [rp1_pio.c](../../../../sys/arm64/broadcom/bcm2712/rp1_pio.c) 暫時以 `MODULE_DEPEND(rp1_pio, bcm2835_firmware, 1, 1, 1)` 作為樹內既有的 Pi 5 firmware 模組佔位，但兩者屬於**不同的處理器與匯流排域**，不可混用：

| 項目 | `bcm2835_firmware`（`bcm2835-mbox`） | `rp1_mbox` / `rp1_firmware`（目標實作） |
| --- | --- | --- |
| 目標韌體 | BCM2712 主 SoC 上的 VideoCore GPU | RP1 南橋晶片內部的 Cortex-M3 |
| 匯流排路徑 | 主 SoC 內部 mailbox 通道 | PCIe → RP1 BAR 1（`RP1_PERIPH_BASE = 0x40000000u`） |
| 服務範圍 | 電源、時脈、溫控、VideoCore 屬性標籤 | RP1 PIO（`0x40178000`）等由 RP1 韌體代管的週邊 |
| 中斷模型 | BCM2712 SoC 中斷控制器 | RP1 前端 MSI-X 中斷控制器（61 條向量） |

RP1 PIO 的指令記憶體（instruction RAM）與狀態機（SM）暫存器由 RP1 內部 Cortex-M3 韌體集中管理與序列化，因此必須建立專用的 `rp1_mbox`（低階 doorbell/register/IRQ 傳輸）與 `rp1_firmware`（高階 `rp1_fw_call()` RPC 介面）層。

`rp1_mbox` / `rp1_firmware` 落地後，[rp1_pio.c](../../../../sys/arm64/broadcom/bcm2712/rp1_pio.c) 的 `MODULE_DEPEND` 應改為依賴 `rp1_firmware`，並移除對 `bcm2835_firmware` 的暫時依賴（**尚未切換**）。

---

## 2. `rp1` `simplebus` 上的 DT 節點、資源與 MSI-X 中斷預期

依 [rp1.c](../../../../sys/arm64/broadcom/bcm2712/rp1.c) 的實作，RP1 子裝置透過以下機制掛載與分配資源：

### 2.1 `simplebus` 節點與記憶體資源

- `rp1.c` 在 PCIe 階層下尋找 `raspberrypi,rp1-clocks` 的父節點作為週邊根節點，呼叫 `simplebus_init()` 並逐一建立具有 `compatible` 屬性的子節點。
- `rp1_child_mem()` 將每個子節點的 `reg` 位址截斷為 32-bit，減去 `RP1_PERIPH_BASE`（`0x40000000u`），並檢查範圍須完整落在 BAR 1（`RP1_PERIPH_BAR = PCIR_BAR(1)`）或 SRAM BAR（`RP1_SRAM_BAR = PCIR_BAR(2)`）其中之一（單一段位址不可跨越兩者），之後以 `SYS_RES_MEMORY` 暴露給子驅動。
- `mmio-sram` 節點（`sram@400000`）位在 RP1 BAR 1（大小 `0x400000`）之外，`rp1.c` 現已嘗試配置獨立的 `RP1_SRAM_BAR`（`PCIR_BAR(2)`，64 KB）並將其接在 `mem_rman` 的 BAR 1 之後，同時於 `rp1_map_resource()` / `rp1_unmap_resource()` 嚴格區分 BAR 1 與 SRAM BAR。若成功配置，`rp1_add_sram_children()` 會暴露 `shmem@ff00`（大小 `0x100`，不存取硬體暫存器）；若不存在則維持略過。**BAR 2 掛載與 `shmem@ff00` 列舉已在 Pi 5 實機開機驗證成功**，目前仍無驅動使用這段 SRAM。
- 依 `bcm2712-rpi-5-b.dtb` 已知的節點資訊（**暫存器配置與 RPC 格式仍屬未驗證**）：
  - `mailbox@8000`：`raspberrypi,rp1-mbox`，RP1 位址 `0x40008000`，大小 `0x4000`，中斷 `58`（level high）。
  - `rp1_firmware`：`raspberrypi,rp1-firmware`，位於裝置樹**根目錄**（不在 RP1 底下），`shmem` 指向 `sram@400000` 內的 `shmem@ff00`（大小 `0x100`）。

### 2.1.1 Pi 5 Rev 1.1 實機列舉驗證紀錄

驗證環境：Raspberry Pi 5 Model B Rev 1.1，`FreeBSD 16.0-CURRENT #65 rpi5-support-n293303-14be93748e77`（`RPI5-NODEBUG`，`2026-12-31 19:30:01 CST`）。

- `pciconf -lvb` 確認 RP1 PCIe BAR 大小與基底偏移：
  - `bar [10]`：16384 B（base `0`）
  - `bar [14]`：4194304 B（base `0x400000`，BAR 1 / `RP1_PERIPH_BAR`）
  - `bar [18]`：65536 B（base `0x10000`，BAR 2 / `RP1_SRAM_BAR`）
- `devinfo -rv` 確認 `rp10` 底下已直接列舉出共享記憶體子節點：
  - `unknown pnpinfo name=shmem@ff00 compat=raspberrypi,rp1-shmem`
- 未透過 `/boot/loader.conf` 預載 `rp1_firmware` 時，`devinfo -rv` 確認 `simple_mfd` 會搶先掛上 `rp1_firmware` 節點：
  - `simple_mfd2 <Simple MFD> pnpinfo name=rp1_firmware compat=raspberrypi,rp1-firmware`

### 2.2 MSI-X 中斷與觸發類型

- `rp1_setup_msix()` 固定配置 `RP1_NIRQS = 61` 條 MSI-X 向量並註冊為中斷控制器（`pic_if.m`），向量設定暫存器位於 `RP1_MSIX_CFG(x) = 0x108008 + (x) * 4`。
- `rp1_child_intr()` 解析 2-cell `interrupts` 屬性（不追蹤可能指向 PCIe 控制器的 `interrupt-parent`）；若節點自帶 `interrupt-parent` 或 `interrupts-extended`，則交由 `ofw_bus_intr_to_rl()` 處理。
- `rp1_pic_decode()` 僅接受兩種觸發類型：
  - `RP1_IRQ_TYPE_EDGE_RISING`（`1`）：不設定 `RP1_MSIX_CFG_IACK_EN`。
  - `RP1_IRQ_TYPE_LEVEL_HIGH`（`4`）：設定 `RP1_MSIX_CFG_IACK_EN`，並於 `rp1_pic_post_ithread()` / `rp1_pic_post_filter()` 寫入 `RP1_MSIX_CFG_IACK` 清除狀態，避免舊訊息阻擋新中斷。
- 若 `rp1_mbox` 初期採 polling 驗證，仍應先確認 DT `interrupts` 綁定正確；改用 MSI-X 中斷時，ISR 僅設定完成旗標並 `wakeup()` 等待執行緒，不得於 filter/ISR 內持有可 sleep 的鎖。

### 2.3 Attach 順序

[rp1.c](../../../../sys/arm64/broadcom/bcm2712/rp1.c) 目前的 attach 優先順序為：

1. `RP1_ORDER_FIXED_CLOCK`
2. `RP1_ORDER_CLOCKS`（`raspberrypi,rp1-clocks`）
3. `RP1_ORDER_GPIO`（`raspberrypi,rp1-gpio`）
4. `RP1_ORDER_OTHER`

`rp1_mbox` / `rp1_firmware` 必須先於 `rp1_pio` 完成 attach。因 `mailbox@8000` 位於 RP1 `simplebus` 底下，可在 `rp1.c` 的 `RP1_ORDER_OTHER` 之前加入 `RP1_ORDER_MBOX`；但 `rp1_firmware` 位於裝置樹**根目錄**（不在 RP1 底下），且帶有 `"simple-mfd"`，必須透過 `/boot/loader.conf` 預載（`rp1_mbox_load="YES"`、`rp1_firmware_load="YES"`）並使用 `EARLY_DRIVER_MODULE(..., BUS_PASS_BUS + BUS_PASS_ORDER_LATE)` 才能先於 `simple_mfd` 掛上（開機後 `kldload` 無法掛上）。卸載 `rp1_firmware` 後若再載入 `rp1_mbox`，`simple_mfd` 會佔走這個節點，須重新開機才能再掛上 `rp1_firmware`。另外，`rp1_firmware` 會比 `rp1_mbox` 更早 attach，**日後的通訊初始化不可放在 `attach`**，必須等待 PCIe → RP1 → `rp1_mbox` 與共用 SRAM `shmem@ff00` 就緒後再建立 RPC 通道。

---

## 3. `rp1_fw_call()` 與 `rp1_pio.c` 的 RPC 封包契約

[rp1_pio.c](../../../../sys/arm64/broadcom/bcm2712/rp1_pio.c) 在 `#if RP1_PIO_HW_VERIFIED` 區段已定義結構化 RPC 佔位介面，待 `rp1_mbox` / `rp1_firmware` 落地後由 `rp1_pio_rpc_transport()` 轉呼叫 `rp1_fw_call()`。

### 3.1 標頭與負載配置

```c
#define RP1_PIO_RPC_MAX_PAYLOAD_WORDS   260
#define RP1_PIO_RPC_MAX_PAYLOAD_BYTES   (RP1_PIO_RPC_MAX_PAYLOAD_WORDS * sizeof(uint32_t))

struct rp1_pio_rpc_hdr {
    uint32_t    cmd;         /* enum rp1_pio_rpc_cmd */
    uint32_t    seq;         /* 單調遞增序號 */
    uint32_t    payload_len; /* Payload 長度（bytes） */
    uint32_t    status;      /* 0 = 成功，非 0 = 韌體錯誤 */
};

struct rp1_pio_rpc_msg {
    struct rp1_pio_rpc_hdr  hdr;
    uint32_t                payload[RP1_PIO_RPC_MAX_PAYLOAD_WORDS];
};
```

- **邊界斷言**：`rp1_pio.c` 透過 `_Static_assert` 保證 `sizeof(struct rp1_pio_sm_xfer_buf) <= RP1_PIO_RPC_MAX_PAYLOAD_BYTES`（[rp1_pio_ioctl.h](../../../../sys/arm64/broadcom/bcm2712/rp1_pio_ioctl.h) 中 `RP1_PIO_MAX_XFER_WORDS = 256`，加上標頭欄位共 260 words / 1040 bytes）。
- **4-byte 對齊填補**：`rp1_pio_rpc_init_req()` 會將不足 `sizeof(uint32_t)` 整數倍的 `payload_len` 尾端清零，確保 mailbox word 傳輸不洩漏殘餘堆疊/緩衝區資料。
- **佔位說明**：上述 `cmd` 列舉值與 `struct rp1_pio_rpc_hdr` 佈局為對齊契約的佔位 ABI；在核對上游 RP1 韌體 opcode 與 binary format 前，`RP1_PIO_HW_VERIFIED` 必須維持為 `0`。

### 3.2 `rpc_seq` 序號與回覆驗證

- 每次送出請求時由 `rp1_pio_rpc_init_req()` 遞增 `sc->rpc_seq` 並寫入 `req->hdr.seq`；呼叫端會於送出前清零 `resp->hdr`。
- `rp1_fw_call()` 須原樣傳遞請求並寫回韌體回覆，不得吞掉或改寫 `cmd` / `seq` / `status`。
- `rp1_pio_rpc_validate_resp()` 檢查：
  - `resp->hdr.cmd == req->hdr.cmd` 且 `resp->hdr.seq == req->hdr.seq`（不符回傳 `EPROTO`）。
  - `resp->hdr.payload_len` 必須落在 `[min_resp_len, max_resp_len]` 且不超過 `RP1_PIO_RPC_MAX_PAYLOAD_BYTES`（不符回傳 `EPROTO`）。
  - `resp->hdr.status != 0` 時由 `rp1_pio_rpc_call()` 轉為 `EIO`。

### 3.3 Timeout 與重試語意

- 依 [rp1_pio_ioctl.h](../../../../sys/arm64/broadcom/bcm2712/rp1_pio_ioctl.h)，`timeout_ms == 0` 時採用 `RP1_PIO_DEFAULT_TIMEOUT_MS`（`100` ms），超過 `RP1_PIO_MAX_TIMEOUT_MS`（`1000` ms）回傳 `EINVAL`。
- `rp1_pio_rpc_call()` 透過 `sbinuptime()` 計算 deadline；若 `rp1_fw_call()` 回傳 `ETIMEDOUT` 或完成時已超過 deadline，遞增 `sc->rpc_timeouts` 並回傳 `ETIMEDOUT`。
- **不自動盲目重試**：`rp1_pio_rpc_call()` 單次呼叫僅提交一次請求，避免在韌體已執行但回覆延遲時重複觸發有副作用的指令（例如 `ADD_PROGRAM`、`SM_PUT`、`SM_EXEC`）。若 `rp1_mbox` 底層需處理暫時性 doorbell busy，只應在**確認請求尚未送達韌體**且未逾 deadline 的前提下進行短暫退避重試。
- `rp1_fw_call()` 逾時後須安全中止或標記該筆 `seq` 過期，後續遲到的回覆必須丟棄（配合 `seq` 比對），避免錯配給下一筆請求。

### 3.4 序列化與鎖定（`sx`）

- `rp1_pio_rpc_call()` 入口要求 `sx_assert(&sc->sx, SA_XLOCKED)`，確保單一 `rp1_pio` instance 同時只會有一筆 RPC 在飛，且共用 `sc->rpc_req` / `sc->rpc_resp` 緩衝區不會競態覆寫。
- `rp1_fw_call()` / `rp1_mbox` 本身亦須以獨立的 `sx` 鎖序列化多個 RP1 consumer（避免未來其他子驅動與 `rp1_pio` 交錯存取 mailbox），並允許在持有 `sx` 時 sleeping wait 等待回覆。
- **固定鎖順序**：`rp1_pio sc->sx` → `rp1_firmware / rp1_mbox sx`。嚴禁在持有 `MTX_SPIN` 或中斷上下文呼叫 `rp1_fw_call()`。

---

## 4. 驗證計畫（先唯讀查詢，再開放 PIO 寫入）

在將 `RP1_PIO_HW_VERIFIED` 改為 `1` 或開放任何 PIO 寫入操作前，須依序完成以下階段：

1. **階段 A — ABI 與暫存器核對（離線）**
   - 對照目標 Raspberry Pi 5 Linux 上游與 EEPROM 韌體版本，確認 `rp1_mbox` / `rp1_firmware` 的 DT `compatible`、BAR 偏移、中斷編號與 RPC opcode / header 佈局。
   - 若實際 wire format 與 `struct rp1_pio_rpc_hdr` 不同，先於 `rp1_pio_rpc_transport()` 轉譯或更新結構定義，不直接對未驗證偏移送出寫入。
2. **階段 B — 唯讀韌體版本查詢（`RP1_PIO_RPC_GET_VERSION`）**
   - 保持所有 PIO 寫入 ioctl 仍回傳 `EOPNOTSUPP`，僅實作並啟用 `RP1_PIO_RPC_GET_VERSION` 的唯讀查詢路徑。
   - 於 Pi 5 實機開機驗證：
     - `rp1_mbox` / `rp1_firmware` 成功 attach 且不影響既有 `rp1` 子裝置（時脈、GPIO、UART、PWM、I2S 等）。
     - `sysctl dev.rp1_pio.0.fw_version` 回傳非零且合理的韌體版本，`dev.rp1_pio.0.rpc_ok` 遞增、`rpc_timeouts` 為 `0`。
     - 驗證逾時與無回應路徑（如模擬韌體未回應）會在 `RP1_PIO_DEFAULT_TIMEOUT_MS`（100 ms）內安全回傳 `ETIMEDOUT`，不 panic、不卡死開機。
3. **階段 C — 遲到回覆與序號錯配防護**
   - 確認在強制逾時後再次查詢版本，`rpc_seq` 遞增且不會誤收上一筆遲到回覆；不符的 `cmd` / `seq` 應回傳 `EPROTO`。
4. **階段 D — 逐步開放 PIO 寫入**
   - 只有在階段 B、C 全數通過後，才評估將 `RP1_PIO_HW_VERIFIED` 切換為 `1`，並依 [rp1-pio.md](./rp1-pio.md) 第 6 節執行 SM claim/release（含 `SIGKILL` 清理）、簡單方波輸出與並發壓力測試。
   - 預設開機仍維持 `hw.rp1_pio.enable=0`，避免未主動啟用的系統觸發額外 RP1 韌體 IPC。
