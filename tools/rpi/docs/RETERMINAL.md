# Seeed reTerminal (CM4 / BCM2711) Phase 0 驗證與啟動指南

本文件說明如何在 FreeBSD-CURRENT（見 [RPI4.md](RPI4.md)）上準備並驗證 Seeed Studio reTerminal 的板載周邊（I2C 感測器、RTC、GPIO 擴充器、DSI 橋接 MCU 與觸控）。

**目前屬於 Phase 0 唯讀驗證階段**：所有新增驅動的硬體存取皆預設關閉（opt-in），請先完成實機位址與接腳核對後再逐步啟用。

## 1. 開機檔與 Device Tree Overlay (`boot-rpi4` + `reterminal.dtbo`)

1. 使用 `RPI4` / `RPI4-NODEBUG` 核心與 `boot-rpi4` 開機檔建置映像（詳見 [RPI4.md](RPI4.md)）。
2. 將 [reterminal.dtso](../reterminal.dtso) 編譯為 overlay（必須加上 `-@` 保留 symbols）：

```sh
dtc -@ -I dts -O dtb -o reterminal.dtbo src/tools/rpi/reterminal.dtso
```

3. 將 `reterminal.dtbo` 複製到 FAT 分割區的 `/boot/efi/overlays/reterminal.dtbo`，並在 `/boot/efi/config.txt` 加入：

```ini
dtoverlay=reterminal
```

`reterminal.dtso` 會啟用兩條 I2C 匯流排：
- `i2c1`（GPIO 2/3，300 kHz）：`lis331dlh@19`、`mcp23008@20`、`ltr303@29`、`mipi_dsi@45`（另有註解中的選用 `gt911@5d` / `0x14`）。
- `i2c3`（GPIO 4/5，100 kHz）：`pcf8563@51`。

## 2. 核心模組載入

依板子硬體版本載入對應模組（可於開機後用 `kldload`，或於 `/boot/loader.conf` 加入 `<mod>_load="YES"`）：

| 模組 | 匯流排 / 位址 | 用途 | 備註 |
|---|---|---|---|
| `nxprtc` | `i2c3` / `0x51` | PCF8563 RTC | 可直接載入讀取系統時間 |
| `mcp23008` | `i2c1` / `0x20` | MCP23008 GPIO 擴充器 | 舊版／標準 reTerminal |
| `tca64xx` | `i2c1` / `0x20` | PCA9554 GPIO 擴充器 | 新版硬體若改用 `nxp,pca9554`，改載入此模組 |
| `ltr303` | `i2c1` / `0x29` | LTR-303ALS-01 環境光感測器 | 預設停用，需 opt-in |
| `lis3dh` | `i2c1` / `0x19` | LIS331DLH / LIS3DHTR 加速度計 | 預設停用，需 opt-in |
| `reterm_stm32` | `i2c1` / `0x45`（或 `0x56`） | MIPI DSI 橋接 / 背光 MCU | 預設停用，需 opt-in |
| `gt911` | `i2c1` / `0x5d`（或 `0x14`） | Goodix GT911 電容觸控 | 僅直連 `i2c1` 時使用，預設停用 |

## 3. Opt-in Tunables (`/boot/loader.conf`)

為避免在未核對硬體版本前誤寫暫存器，下列驅動皆需明確開啟 tunable：

```sh
# /boot/loader.conf（依 Phase 0 實機驗證結果逐項打開）
hw.ltr303.enable=1
hw.lis3dh.enable=1
hw.reterm_stm32.enable=1
hw.gt911.enable=1
```

> **注意**：`reterm_stm32` 的實際暫存器寫入仍受原始碼中 `RETERM_STM32_HW_VERIFIED=0` 保護，在實機確認 MCU 韌體暫存器對照表前不會執行背光寫入。

## 4. 使用 `retermsens` 進行唯讀掃描與探測

[retermsens](../../tools/retermsens/retermsens.c) 透過 `/dev/iic1` 與周邊通訊：

```sh
# 唯讀掃描 i2c1 上已知的 reTerminal 位址（不寫入暫存器）
retermsens --scan

# 唯讀讀取 LTR-303 / LIS331DLH / LIS3DHTR 的 ID 與狀態暫存器
retermsens --probe

# 如需指定其他 I2C 裝置節點
retermsens -d /dev/iic1 --scan
```

預設 `--once` 與 `--watch` 模式會寫入感測器控制暫存器以啟動量測；Phase 0 首次檢查請優先使用 `--scan` 與 `--probe`。

## 5. 一鍵唯讀檢查腳本

在 reTerminal 的 FreeBSD 上以 `root` 執行 [reterminal-check.sh](../reterminal-check.sh)（純唯讀，不會修改任何暫存器或系統設定）：

```sh
sh reterminal-check.sh
# 若 retermsens 不在 PATH 中，可透過參數指定路徑
sh reterminal-check.sh /path/to/retermsens
```

腳本會檢查：
- `uname` 核心版本與架構資訊
- 開機資訊、DTB 模型（`hw.fdt.model`）、`config.txt` 與 OFW reTerminal 節點
- `/dev/iic1` 與 `/dev/iic3` 裝置節點
- 上表 7 個核心模組的載入狀態（`kldstat`）
- 各驅動的 `sysctl` 狀態與 opt-in tunable（僅在存在時輸出）
- `gpioctl -l`
- `date` / RTC（`dev.nxprtc` 與 `rtc` 相關狀態）
- 若 `retermsens` 可執行，自動執行 `retermsens --scan`

## 6. 實機硬體核對清單（Phase 0 Checklist）

- [ ] **確認 `/dev/iic1` 與 `/dev/iic3` 存在**，且 `ofwdump` 可見對應 `status = "okay"` 節點。
- [ ] **確認 RTC (`0x51` on `i2c3`)**：載入 `nxprtc` 後確認 `dmesg` 有 attach 訊息，且 `date` / RTC 讀值合理。
- [ ] **核對感測器 ID**：`retermsens --probe` 回報
  - `0x29`（LTR-303）：`PART_ID=0xa0`、`MANUFAC_ID=0x05`
  - `0x19`（LIS331DLH / LIS3DHTR）：`WHO_AM_I=0x32`（LIS331DLH）或 `0x33`（LIS3DHTR）
- [ ] **核對 MCU 位址（`0x45` vs `0x56`）**：透過 `retermsens --scan` 確認此板版本是舊版 STM32G030 (`0x45`) 或新版 (`0x56`)；必要時調整 `reterminal.dtso` 的 `mipi_dsi@45` 節點位址。
- [ ] **核對 GT911 連接方式（直連 `i2c1` vs STM32 橋接）**：
  - 若 `retermsens --scan` 在 `0x5d` 或 `0x14` 看到回應：為直連 `i2c1`，可取消 `reterminal.dtso` 內 `gt911` 範例節點註解並開啟 `hw.gt911.enable=1`（同時依螢幕方向設定 `touchscreen-inverted-*` / `touchscreen-swapped-x-y`）。
  - **注意**：`bcm2835_bsc` 目前未實作子裝置的 `bus_alloc_resource`/中斷轉發，因此 `gt911` 在 reTerminal 上只會使用輪詢模式（`mode=poll`）。

## 7. 輔助腳本

- **[reterminal-io.sh](../reterminal-io.sh)**：包裝 `gpioctl(8)` 控制擴充器（`mcp23008` / `pca9554`）的按鍵、LED 與蜂鳴器，支援 `-n` / `--dry-run`。**預設腳位編號（`PIN_KEY_*`、`PIN_LED_*`、`PIN_BUZZER`）只是佔位值**，寫入輸出前請先對照實機線路圖／硬體批次核對並用環境變數覆寫。
- **[reterminal-auto.sh](../reterminal-auto.sh)**：讀取 `retermsens --watch --quiet`，支援自動背光（`-b`，呼叫 `backlight(8)`）與自動旋轉（`-r`，呼叫 `wlr-randr`/`xrandr`），並提供 `-n` / `--dry-run`。可用 `--lux-debounce <n>`（預設 `2`，需 `>= 1`）設定切換亮度區間前須連續符合的取樣次數，避免環境光臨界值抖動造成背光閃爍（首次有效讀值立即套用，後續切換才套用 debounce）。**注意**：在 `reterm_stm32.c` 的 `RETERM_STM32_HW_VERIFIED=0` 期間，驅動不會寫入背光硬體暫存器，因此 `reterminal-auto` 的自動背光目前不會有實際效果。
- **[reterminal_auto](../reterminal_auto)**：FreeBSD `rc.d` 服務範本（配合 `reterminal-auto.sh` 背景常駐執行）。安裝至 `/usr/local/etc/rc.d/reterminal_auto` 後，可在 `/etc/rc.conf` 設定：
  - `reterminal_auto_enable="YES"`（預設 `"NO"`）
  - `reterminal_auto_script="/usr/local/bin/reterminal-auto.sh"`
  - `reterminal_auto_device=""`（選填，對應 `-d` I2C 裝置路徑）
  - `reterminal_auto_interval="500"`（取樣間隔 ms，對應 `-i`）
  - `reterminal_auto_flags="-b"`（額外參數，例如 `"--lux-debounce 3"`）
  - **注意**：自動旋轉（`-r`）需要 `wlr-randr`／`xrandr` 以及桌面工作階段環境變數（`WAYLAND_DISPLAY`、`XDG_RUNTIME_DIR` 或 `DISPLAY`），系統服務沒有這些環境變數，因此 `-r` 應在使用者的桌面工作階段內執行，不要加進 `reterminal_auto_flags`。
  - 單次試跑：`service reterminal_auto onestart`（另支援 `stop` / `status`）。服務啟動時會將 `/usr/local/sbin:/usr/local/bin` 加入 `PATH` 並透過 `daemon -T reterminal_auto` 將錯誤訊息送到 syslog；若子程序啟動後立刻結束，會顯示警告並回傳非 0。同樣提醒：當 `RETERM_STM32_HW_VERIFIED=0` 時，自動背光不會對硬體產生實際效果。
  - 若 `0x5d` 與 `0x14` 皆無回應：代表觸控可能經由 STM32 MCU 橋接，**不要**啟用 `gt911` 直連節點。
- [ ] **核對 GPIO 擴充器型號與接腳（`mcp23008` vs `pca9554`）**：
  - 確認 `0x20` 是 `microchip,mcp23008` 或新版 `nxp,pca9554`（後者需修改 `reterminal.dtso` 並改載入 `tca64xx`）。
  - 以 `gpioctl -l` 記錄擴充器接腳，並對照該硬體版本電路圖核對按鍵（F1、F2、F3、O 鍵）、LED（USR、STA）與蜂鳴器的實際腳位與極性（以及 BCM GPIO 6 中斷線）。
