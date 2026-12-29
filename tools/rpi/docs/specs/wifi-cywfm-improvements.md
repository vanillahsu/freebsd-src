# `cywfm` Wi-Fi 驅動盤點與改善建議（Raspberry Pi 5）

本文件為唯讀原始碼盤點結果，針對 `src/sys/dev/cywfm/` 與目前在 [RPI5.md](../RPI5.md) 記錄的已知問題與限制，整理具體的技術現況、可調參數與後續驗證方向。

> 基準來源：`spagu/freebsd-rpi-drivers` `v1.0.0`（commit `fd82f267143596ead90a2985a34438abae93ecaf`，見 `src/sys/dev/cywfm/README`）。

---

## 1. WPA3-SAE 就緒狀態

### 核心端現況（`src/sys/dev/cywfm/cywfm_sae.c`）

`cywfm` 已實作 **External SAE**（僅限 AKM 8、`RSN_ASE_SAE_UNSPEC`）的驅動側骨架：

- 雙重閘門：`hw.cywfm.sae`（預設 `0`，`CTLFLAG_RDTUN`）與 `hw.cywfm.mfp` 皆須為 `1`。
- 韌體能力探測：`cywfmSaeEventsInit()` 會讀取韌體變數 `"cap"`，檢查是否包含 `"sae_ext"` 字樣，成功後透過 `"event_msgs_ext"` 啟用韌體事件：
  - `187`：`CYWFM_E_EXT_AUTH_REQ`（start / abort）
  - `188`：`CYWFM_E_EXT_AUTH_FRAME`（收到的 Authentication frame）
  - `189`：`CYWFM_E_EXT_AUTH_TXSTAT`（`mgmt_frame` 傳送狀態）
- 使用者空間介面：
  - 私有 ioctl：`CYWFM_XA_IOC_CAPS`、`CYWFM_XA_IOC_RECV`、`CYWFM_XA_IOC_TX`、`CYWFM_XA_IOC_STATUS`。
  - 事件通知：`rt_ieee80211msg(ifp, CYWFM_XA_RTM, ...)`。
- Join 參數：`cywfm_assoc.c` 在 `saeJoin` 時會寫入 `extauth_enable=1`，並強制將 `assoc_retry_max` 設為 `0`（不啟用韌體自動重試）。

### 尚未補齊的缺口

1. **實機未驗證**：`cywfm_sae.c` 註解載明僅測試過 `sae=0` / `sae=1` 的載入與卸載；事件 `187`/`188`、`mgmt_frame` 與 `auth_status` 尚未對 WPA3 AP 實測。
2. **韌體支援未知**：尚未在 Pi 5 實機確認 `/boot/firmware/brcmfmac43455-sdio.bin` 的 `"cap"` 是否包含 `sae_ext`。
3. **FreeBSD `net80211`**：`src/sys/net80211/ieee80211.h` 目前僅定義 `RSN_ASE_SAE_UNSPEC`（8）與 `RSN_ASE_FT_SAE`（9），尚無標準化的 external authentication ioctl 編號（目前仰賴 `cywfm` 私有 `CYWFM_XA_IOC_*`）。
4. **`wpa_supplicant` 缺漏**：`src/contrib/wpa/src/drivers/driver_bsd.c` 中沒有任何 `ext_auth`、`EXTERNAL_AUTH` 或 `SAE` 處理邏輯。必須額外 patch `wpa_supplicant` 以對接 `CYWFM_XA_IOC_*` 與 `CYWFM_XA_RTM`。

### 建議下一步

- 先在 Pi 5 實機以 `kenv hw.cywfm.sae=1` 與 `kenv hw.cywfm.mfp=1` 載入 `cywfm`，確認 `sysctl hw.cywfm.sae_cap` 與 `dmesg | grep sae` 是否顯示 `event_msgs_ext: events 187-189 on`，藉此確認韌體前提是否成立。

---

## 2. 5 GHz TX 不穩定與重傳逾時（6.1–10.7 MB/s 波動）

盤點 `cywfm_datapath.c`、`cywfm_cardhost.c`、`cywfm_hsbus.c` 與 `cywfm_poll.c` 後，整理出以下結構性瓶頸：

| 層級 | 檔案 / 機制 | 觀察到的限制與影響 |
|---|---|---|
| **缺少 SDIO card interrupt** | `cywfm_cardhost.c` | interrupt status filter 僅實作於 Pi 4 的 `sdhci_bcm`；在 Pi 5 的 `sdhci_fdt` 上退回 `polling only`。TX credit 回補與 RX 事件完全依賴輪詢週期（`hw.cywfm.poll_ms`）。 |
| **每輪 TX 上限與單一優先權** | `cywfm_datapath.c` | `CYWFM_TX_BOUND` 固定為 `16`（每輪 poll 最多送 16 包），且所有封包一律以 priority `0`（best effort，`CYWFM_DATA_PRIO`）送出。 |
| **Flow control vs credit wait** | `cywfm_datapath.c`、`cywfm_poll.c` | `cywfmTxWait()` 僅在「credit 不足」時縮短睡眠至 `hw.cywfm.poll_tx_ms`（預設 `1` ms）；當韌體透過 `fcMask` 暫停 best-effort FIFO 時，poll thread 會睡滿整個 `hw.cywfm.poll_ms`。 |
| **Flow control stall guard** | `cywfm_fcguard.c` | 僅在 FIFO 被持續阻擋達 `hw.cywfm.fc_stall_ms` 才會觸發 re-join；短暫阻塞（數十 ms 級距）不會記錄為 stall，但會直接表現為吞吐量波動。 |
| **無 TX aggregation** | `cywfm_datapath.c` | 每個封包逐一 `m_copydata()` 進 `sc->txBuf` 後立即 `m_freem(m)`，並逐包呼叫 `cywfmF2Rw()` 執行 SDIO Function 2 傳輸。 |
| **SDIO High Speed（50 MHz）** | `cywfm_hsbus.c` | 切換後會做 8 次 `CHIPID` 讀取檢查，若失敗會退回 25 MHz 並累計 `hw.cywfm.bus_hs_fallbacks`。 |

### 實機診斷建議

在重現 5 GHz TX 波動（`rpi5-wifi-speed.sh`）當下，前後對照以下 sysctl：

- `hw.cywfm.bus_hs_set`、`hw.cywfm.bus_hs_fallbacks`（確認是否發生降速）
- `hw.cywfm.tx_waits`、`hw.cywfm.fc_stalls`（確認卡在 credit 還是 flow control）
- `hw.cywfm.poll_us`、`hw.cywfm.rx_errors`（確認單輪 poll 耗時是否飆升）
- 開啟 `hw.cywfm.debug=1` 觀察是否出現頻繁的 `flow control mask ... data stopped / started` 切換。

> 註：已另外完成的改進（不在本文件範圍內，尚未實機測試）包含 `cywfm_poll.c` 新增的 opt-in `hw.cywfm.poll_idle_ms`（閒置降低輪詢 CPU 佔用）與 `cywfm_link.c` 修正 `ifconfig` 速率顯示上限 `63M` 的問題。

---

## 3. Join 認證逾時

### 已知根因與現有可調參數（`cywfm_assoc.c`、`cywfm_joindiag.c`）

Pi 5 上的 CYW43455 在送出 Authentication Request 後 25 ms 內僅確認約 16% 的管理回應，200 ms 後才達 100%。目前可調整與觀測的 knobs：

| Sysctl 名稱 | 預設值 | 範圍 / 類型 | 用途說明 |
|---|---|---|---|
| `hw.cywfm.join_fw_retry` | `3` | `0–15` (`RWTUN`) | 寫入韌體變數 `assoc_retry_max`，讓晶片在約 0.8 s 內自行重試（`saeJoin` 時強制 `0`） |
| `hw.cywfm.join_tries` | `6` | `1–8` (`RWTUN`) | 驅動層逾時後重送整個 join（AUTH→AUTH 靜默重試，上限 `8` 以避免超過 `wpa_supplicant` 的 10 s 逾時） |
| `hw.cywfm.join_agains` | — | `RD` | 驅動實際觸發重試的累計次數 |
| `hw.cywfm.pm` | `0` | `0/1/2` (`RWTUN`) | 每次 join 透過 `CYWFM_BCDC_CMD_SET_PM` 設定省電模式（`0` off、`1` max、`2` fast） |
| `hw.cywfm.join_down` | `1` | `0/1` (`RWTUN`) | 每次 join 前是否先送 `DOWN`/`UP`（實測 `0` 無改善） |
| `hw.cywfm.join_wait_ms` | `0` | `0–2000` (`RWTUN`) | `UP` 後等待 ms（實測 `1000` 無改善） |
| `hw.cywfm.init_set` | `0` | bitmask (`RDTUN`) | 診斷用：`0x01` scan times、`0x02` `mpc=1`、`0x04` `join_pref`、`0x08` `bcn_timeout=4`、`0x10` `infra=1`、`0x20` 固定 2.4 GHz |
| `hw.cywfm.join_counters` | `0` | `0/1` (`RWTUN`) | 印出每次 join 前後韌體 frame counters 差異 |

### Pi 5 實機下一步實驗建議

1. **測試 `mpc=1` 與 scan times（尚未記錄於 `RPI5.md`）**：分別以 `kenv hw.cywfm.init_set=0x02` 與 `kenv hw.cywfm.init_set=0x03` 執行 `rpi5-wifi-join-test.sh`，比較首次認證逾時比例與 `hw.cywfm.join_agains`。
2. **對照 `join_fw_retry` 邊際效益**：開啟 `hw.cywfm.join_counters=1`，對比 `join_fw_retry=3`、`7`、`15` 在同頻段（如第 44 頻道）的總連線時間與逾時次數。
3. **檢查 PM 模式交互作用**：對比 `hw.cywfm.pm=0` 與 `hw.cywfm.pm=2`（fast）對認證逾時與 5 GHz TX 波動是否產生關聯。

---

## 4. IPv6 `radix6` panic workaround 與 `MMCCAM`

### IPv6 `radix6` workaround

- 現況：[RPI5.md](../RPI5.md) 要求使用 IPv6 時於 `/etc/sysctl.conf.local` 設定 `net.route.algo.inet6.algo=radix6`，否則移除 `wlan0` 或卸載模組可能觸發 kernel panic。
- 前提與風險：此問題屬 FreeBSD 預設 IPv6 路由演算法與介面移除互動，並非 `cywfm` 獨有；在尚未於 Pi 5 實機透過 `RPI5` 核心（含 debug）取得 `vmcore` 確認並追蹤上游 `netinet6` 修正前，建議保留該設定。

### `MMCCAM` 支援狀態

- 現況：`cywfm` 原始碼註解保留了 `mmcbr`（classic MMC）與 `sdiob`（`options MMCCAM`）雙層設計，但本 repository 已移除 `cywfm_sdiob.c` 與 `cywfm_sdiob_cam.c`（見 `src/sys/dev/cywfm/README`）。因此目前僅能使用預設 classic MMC 架構，**無法搭配 `GENERIC-MMCCAM` 核心**。
- 未來支援前提：
  1. 重新引入 `cywfm_sdiob.c` / `cywfm_sdiob_cam.c` 並更新 `src/sys/modules/cywfm/Makefile`。
  2. 確認 `sdhci_fdt` 在 `MMCCAM` 模式下具備穩定的 SDIO 與 card interrupt 支援。
  3. 實機驗證 Wi-Fi 與 SD 卡在 `MMCCAM` 下的共存與卸載穩定度。

---

## 5. 上游變更檢查（`spagu/freebsd-rpi-drivers`）— 已結案

- 2026-12-30 確認 [GitHub (`spagu/freebsd-rpi-drivers`)](https://github.com/spagu/freebsd-rpi-drivers) 在我們使用的版本（`fd82f267143596ead90a2985a34438abae93ecaf`，`v1.0.0`）之後沒有新的 commit，無需追蹤上游 diff。
