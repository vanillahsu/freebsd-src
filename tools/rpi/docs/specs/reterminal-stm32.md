# Seeed reTerminal `STM32G030F6` I2C 橋接／背光協處理器規格

- **目標硬體**：Seeed Studio reTerminal（Raspberry Pi CM4 / BCM2711）板載 `STM32G030F6` I2C 顯示橋接／背光協處理器
- **相關檔案**：[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)、[reterminal.dtso](../../reterminal.dtso)、[reterminal-dsi.md](reterminal-dsi.md)、[RETERMINAL.md](../RETERMINAL.md)、[reterminal-check.sh](../../reterminal-check.sh)、[reterminal-auto.sh](../../reterminal-auto.sh)、[retermsens.c](../../../tools/retermsens/retermsens.c)
- **狀態**：Phase 1 安全骨架已加入原始碼樹（[sys/conf/files](../../../../sys/conf/files) 以 `optional reterm_stm32 iicbus fdt backlight` 註冊），預設關閉（`hw.reterm_stm32.enable=0`）且暫存器寫入受 `RETERM_STM32_HW_VERIFIED=0` 鎖定；**尚未經 Seeed 上游 Linux 驅動原始碼與 reTerminal 實機驗證**

---

## 1. 已知資訊與待驗證項目

> **誠實聲明**：本文件僅記錄本 repo 文件與 Device Tree Overlay 中已確認的事實。在取得 Seeed 上游 Linux `mipi_dsi` 驅動原始碼或於 reTerminal 實機驗證之前，**不臆測或預填任何暫存器偏移量（register offset）、位元遮罩或觸控封包格式**。

### 1.1 由本 repo 文件／DT 已知的事實

| 項目 | 已知內容 | 來源 |
| --- | --- | --- |
| **MCU 型號** | `STM32G030F6` | [reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)、[reterminal-dsi.md](reterminal-dsi.md) |
| **匯流排與時脈** | `i2c1`（GPIO 2/3，`clock-frequency = <300000>`） | [reterminal.dtso](../../reterminal.dtso) |
| **7-bit I2C 位址** | 舊版硬體為 **`0x45`**；較新硬體／韌體批次為 **`0x56`** | [reterminal.dtso](../../reterminal.dtso)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) |
| **DT compatible 字串** | `"i2c_dsi,ili9881x"`（overlay 目前使用）與 `"seeed,reterminal-stm32"`（驅動同時接受） | [reterminal.dtso](../../reterminal.dtso)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) |
| **亮度值範圍（驅動層假設）** | `RETERM_STM32_BRIGHTNESS_MAX = 255`（0–255；尚待實機確認是否與韌體實際範圍一致） | [reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) |
| **已知職責** | 面板上電／復位時序、背光控制；部分硬體批次可能將 Goodix GT911 觸控代理於 STM32 後方 | [reterminal-dsi.md](reterminal-dsi.md)、[reterminal.dtso](../../reterminal.dtso) |
| **編譯與模組整合** | `optional reterm_stm32 iicbus fdt backlight`；相依於 `iicbus` 與 `backlight` | [sys/conf/files](../../../../sys/conf/files)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) |

### 1.2 必須對照 Seeed 上游 Linux `mipi_dsi` 驅動與實機驗證的項目

| 待驗證項目 | 說明 | 現況 |
| --- | --- | --- |
| **`0x45` vs `0x56` 差異** | 確認舊版（`0x45`）與新版（`0x56`）各自對應的硬體批次、bootloader 與韌體版本，以及兩者暫存器對照表是否完全相容 | **未驗證** |
| **ID / 韌體版本暫存器** | 確認用於識別 MCU 與韌體版本（註解中提及 v1.9+）的暫存器偏移量、長度與讀取方式 | **未驗證** |
| **背光控制暫存器與有效範圍** | 確認 `RETERM_STM32_REG_BACKLIGHT` 實際偏移量（目前於 `#if RETERM_STM32_HW_VERIFIED` 下僅有佔位值 **`0x00`**，**不可直接使用**）、寫入長度（1 byte 或其他）、實際亮度範圍（是否為 `0..255`、是否非線性或有最小／關閉門檻）與回讀行為 | **未驗證** |
| **LCD / 觸控復位與電源位元** | 確認面板電源致能、LCD reset、touch reset 的暫存器偏移量、位元定義、極性（active high/low）以及必須遵守的上電／下電延遲時序 | **未驗證** |
| **GT911 觸控代理協定** | 若 Phase 0 `retermsens --scan` 未在 `i2c1` 直接看到 `0x5d` 或 `0x14`，需確認觸控是否由 STM32 代理，以及代理讀取封包的暫存器偏移量、欄位格式、最大觸控點數、座標範圍、狀態位元與中斷機制 | **未驗證** |
| **I2C 交易格式** | 確認 STM32 韌體是否接受標準單暫存器寫入（`iicdev_writeto(sc->dev, reg, &val, 1, IIC_WAIT)`），或需要特定 command/checksum/延遲 | **未驗證** |

---

## 2. `reterm_stm32.c` 驅動設計與安全閘門

### 2.1 兩層安全閘門（預設皆為關閉）

1. **執行期 opt-in tunable：`hw.reterm_stm32.enable`**（預設 `0`，`CTLFLAG_RWTUN`）
   - 在 `reterm_stm32_attach()` 時讀取並快取於 `sc->enabled = (reterm_stm32_enable != 0)`。
   - 若 `!sc->enabled || reterm_stm32_enable == 0`，所有寫入（`backlight_update_status` 與 `dev.reterm_stm32.<unit>.brightness`）皆回傳 `EOPNOTSUPP`，且不觸發任何 I2C 交易。
2. **編譯期硬體確認巨集：`RETERM_STM32_HW_VERIFIED`**（預設 `0`）
   - 定義於 [reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)。
   - 當為 `0` 時，`RETERM_STM32_REG_BACKLIGHT`、`reterm_stm32_pct_to_raw()` 與 `reterm_stm32_write_reg()` 皆不編譯；即使使用者將 `hw.reterm_stm32.enable=1`，寫入路徑仍固定回傳 `EOPNOTSUPP`。
   - 當為 `1` 時，寫入路徑才會透過 `iicdev_writeto(sc->dev, RETERM_STM32_REG_BACKLIGHT, &val, 1, IIC_WAIT)` 執行 1-byte I2C 暫存器寫入，並將結果透過 `iic2errno()` 轉換回 errno；寫入成功後才更新軟體快取 `sc->brightness`。

> **重要**：在確認真實背光暫存器偏移量前，**不得**將 `RETERM_STM32_HW_VERIFIED` 設為 `1`，因為目前的 `#define RETERM_STM32_REG_BACKLIGHT 0x00` 僅為編譯檢查佔位值。

### 2.2 `backlight(9)`（0–100%）與 raw 亮度（0–255）換算

`reterm_stm32.c` 實作 `backlight_if` 的三個方法：

- **`backlight_get_info`**：回報 `info->type = BACKLIGHT_TYPE_PANEL`、`info->name = "reterm_stm32"`。
- **`backlight_update_status`**（`0..100` → `0..255`）：
  - 若 `props->brightness > 100`，直接回傳 `EINVAL`。
  - 啟用且 `RETERM_STM32_HW_VERIFIED=1` 時，以 `reterm_stm32_pct_to_raw()` 四捨五入換算：
    $$\text{raw} = \left\lfloor \frac{\text{pct} \times 255 + 50}{100} \right\rfloor$$
    （並於函式內先 clamp `pct > 100` 為 `100`）。
- **`backlight_get_status`**（`0..255` → `0..100`）：
  - 由軟體快取 `sc->brightness` 透過 `reterm_stm32_raw_to_pct()` 四捨五入反算：
    $$\text{pct} = \left\lfloor \frac{\text{raw} \times 100 + \lfloor 255 / 2 \rfloor}{255} \right\rfloor = \left\lfloor \frac{\text{raw} \times 100 + 127}{255} \right\rfloor$$
    （`raw <= 0` 回傳 `0`，`raw >= 255` 回傳 `100`）。
  - `props->nlevels` 固定設為 `0`（連續百分比模式）。

### 2.3 `sysctl` 介面與 `RETERM_STM32_HW_VERIFIED=0` 下的細節

`attach` 時會於 `dev.reterm_stm32.<unit>.*` 建立以下節點，並呼叫 `backlight_register("reterm_stm32", dev)`：

| 節點 | 類型／權限 | 行為說明 |
| --- | --- | --- |
| `dev.reterm_stm32.<unit>.state` | 字串，唯讀 | `disabled`（未啟用或 `sc->enabled == 0`）、`stub`（已啟用但 `RETERM_STM32_HW_VERIFIED=0`）、`ready`（已啟用且 `RETERM_STM32_HW_VERIFIED=1`）。 |
| `dev.reterm_stm32.<unit>.addr` | 字串，唯讀 | 以 `0x%02x` 輸出 `iicbus_get_addr(dev) >> 1`（7-bit 位址，例如 `"0x45"` 或 `"0x56"`）。 |
| `dev.reterm_stm32.<unit>.brightness` | 整數，讀寫 | 讀取回傳軟體快取 `sc->brightness`（初始為 `0`）；寫入檢查 `0..255`（超範圍回傳 `EINVAL`），若未啟用或 `RETERM_STM32_HW_VERIFIED=0` 則回傳 `EOPNOTSUPP`。 |

**實作細節提醒（目前 `reterm_stm32.c` 行為）**：

1. **`state` 會區分 `hw_verified`**：當 `RETERM_STM32_HW_VERIFIED=0` 且 `hw.reterm_stm32.enable=1`（於 `attach` 前設定）時，`dev.reterm_stm32.<unit>.state` 會顯示 `"stub"`（`dmesg` 印出 `addr 0xXX (stub, hw_verified=0)`），且任何背光寫入仍回傳 `EOPNOTSUPP`；只有 `RETERM_STM32_HW_VERIFIED=1` 且已啟用時才會顯示 `"ready"`。
2. **`hw.reterm_stm32.enable` 的執行期切換不對稱**：`sc->enabled` 僅於 `attach` 時擷取一次。若開機時為 `0`，事後以 `sysctl` 改為 `1`，`state` 仍會是 `"disabled"` 且寫入維持 `EOPNOTSUPP`；反之若開機時為 `1`，事後改為 `0`，`state` 會立即轉為 `"disabled"` 並停止寫入。
3. **亮度讀值僅為軟體快取**：無論 `RETERM_STM32_HW_VERIFIED` 為 `0` 或 `1`，`brightness` sysctl 與 `backlight_get_status` 皆不會向 STM32 執行 I2C 回讀；剛 attach 時固定回傳 `0`。
4. **未驗證或未啟用時仍會註冊 backlight 裝置**：`backlight_register()` 不受 `sc->enabled` 或 `RETERM_STM32_HW_VERIFIED` 阻擋，因此 `/dev/backlight/backlight*` 仍可能出現，但寫入會回傳 `EOPNOTSUPP`。
5. **輸入範圍檢查先於安全閘門**：`backlight_update_status`（`> 100`）與 `sysctl brightness`（`< 0 || > 255`）會先回傳 `EINVAL`，合法數值才進入 `enabled` / `RETERM_STM32_HW_VERIFIED` 檢查回傳 `EOPNOTSUPP`。

---

## 3. 編譯期驗證（`RETERM_STM32_HW_VERIFIED=1` 暫存複本）

為確認 `#if RETERM_STM32_HW_VERIFIED` 分支本身沒有語法或型別錯誤，已將 `reterm_stm32.c` 複製至暫存檔，**僅在暫存檔**將 `RETERM_STM32_HW_VERIFIED` 改為 `1` 後，以本 repo 的 FreeBSD 交叉編譯器 `tools-xbin/clang`（搭配 `obj/.../RPI5-STM32TEST` 產生之標頭檔）驗證：

- 不抑制 FreeBSD 核心 `-Wextra` 常見警告時，兩個版本（`0` 與 `1`）僅出現完全相同的 13 筆標頭／框架警告（`libkern.h` 的 `-Wsign-compare`、`machine/intr.h` 與 `SYSCTL_HANDLER_ARGS` 的 `-Wunused-parameter`、`driver_t` 少了 `baseclasses` 的 `-Wmissing-field-initializers`），`#if RETERM_STM32_HW_VERIFIED` 分支內部**零警告、零錯誤**。
- 加上 FreeBSD 核心慣例之 `-Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers` 後，以 `-Wall -Wextra -Werror` 編譯 `RETERM_STM32_HW_VERIFIED=0` 與 `1` 皆**成功產出 `.o` 且零警告**。

> 注意：此項僅驗證程式碼可編譯性，**不代表**佔位值 `RETERM_STM32_REG_BACKLIGHT = 0x00` 可用於實機。

---

## 4. 解鎖 `RETERM_STM32_HW_VERIFIED=1` 檢查清單

在將 repo 中 [reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) 的 `RETERM_STM32_HW_VERIFIED` 改為 `1` 之前，必須逐項完成：

- [ ] **Phase 0 實機探測**：於 reTerminal 上執行 `sh reterminal-check.sh` 與 `retermsens --scan`，確認 `STM32G030F6` 實際回應位址為 `0x45` 或 `0x56`，並確認 `gt911` 是否直連 `i2c1`（`0x5d`/`0x14`）或由 STM32 代理。
- [ ] **取得官方參考實作**：核對 Seeed 上游 Linux `mipi_dsi` 驅動原始碼（及對應硬體版本之韌體說明），記錄：
  - `0x45` 與 `0x56` 兩版各自對應的韌體版本與相容性。
  - ID／韌體版本暫存器偏移量與讀取格式。
  - 背光暫存器偏移量（取代佔位值 `0x00`）、寫入格式、有效範圍與是否支援回讀。
  - LCD／觸控 reset 與電源控制暫存器與時序延遲。
  - 若需透過 STM32 讀取觸控：完整觸控代理封包規格。
- [ ] **補齊實作與保護**：
  - 將確認後的 `RETERM_STM32_REG_BACKLIGHT`（及視需要 `RETERM_STM32_BRIGHTNESS_MAX`）填入 `reterm_stm32.c`。
  - 若有 ID／韌體版本暫存器，於 `attach` 時驗證後才允許寫入（避免對不知名韌體或錯誤位址誤寫）。
  - [x] 已讓 `dev.reterm_stm32.<unit>.state` 在 `RETERM_STM32_HW_VERIFIED=0` 且已啟用時明確回報 `"stub"`（取代 `"ready"`），`dmesg` 亦同步顯示 `stub`。
  - 確認 `iicdev_writeto()` 交易格式符合韌體協定（是否需要 multi-byte、checksum 或寫入延遲）。
- [ ] **交叉編譯與實機驗證**：
  - 使用目標核心（`RPI4` / `RPI4-NODEBUG`）完整編譯通過。
  - 在 reTerminal 實機上設定 `hw.reterm_stm32.enable=1` 後測試 `backlight(8)`（0% / 50% / 100%）與 `sysctl dev.reterm_stm32.0.brightness`，確認畫面亮度確實變化、無 I2C NACK/逾時且不會導致 `i2c1` 卡死。
  - 驗證 [reterminal-auto.sh](../../reterminal-auto.sh) `-b`（自動背光）與 `-n`（dry-run）行為符合預期。
  - 保存實機 `dmesg`、韌體版本與測試結果作為變更依據。
