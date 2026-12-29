# Hailo-8（`hailo`）後續強化規格與實機驗證計畫

> 日期：2026-12-30
> 狀態：Draft（`fw_timeouts`/`fw_errors`/`reset_count` sysctl 已實作，其餘待排期與實機測試）
> 依據：`src/sys/dev/hailo/`（`hailo.c`、`hailo_dma.c`、`hailo_ioctl.h`、`hailovar.h`）、`src/sys/arm64/broadcom/bcm2712/v3d_dmabuf.h`、`tools/rpi/docs/RPI5.md`。

---

## 1. 現況

`hailo`（commit `1f81a541b23`）已通過 Pi 5 實機驗證：
- 載入韌體 4.24.0、讀取型號／版本／溫度、MSI 中斷與軟重設重新載入正常。
- DMA 輸出逐位元組相同（2,101 張影格）、`resnet_v1_18` 辨識正確、傳輸中 `kill -9` 11 次後可正常恢復。
- 雙模型交替執行 60 分鐘 soak test 通過（溫度最高約 48 °C、零漏中斷、零強制重設）。
- **已補上可觀測性計數**：`dev.hailo.0.fw_timeouts`、`dev.hailo.0.fw_errors`、`dev.hailo.0.reset_count`（`hailo.c` / `hailovar.h`）。

---

## 2. 功能強化規劃

### 2.1 DMA 時間戳記（延遲量測）
- **目標**：支援 HailoRT 4.24.0 的傳輸時間戳記查詢，讓 userland 能直接讀出硬體 DMA 完成時間，精準拆解「推論時間 vs. 排程／複製延遲」。
- **實作重點**：
  - 在 `hailo_dma.c` 紀錄每個 channel transfer 的 `binuptime()` / `getnanouptime()`（或 `sbt`）啟動與完成時間。
  - `hailo_ioctl.h` 目前只有請求旗標 `timestamps`（必須為 0，非 0 會被 `hailo_dma.c` 拒絕），回傳欄位的佈局尚須核對 HailoRT 4.24.0，再於 `hailo_dma_ioctl()` 開放；使用 ring buffer 固定大小（避免動態配置）。
- **驗收**：`hailortcli run` 或自訂 `hailo-bench` 回報單張延遲與 `sysctl dev.hailo.0.transfers` 一致，無額外中斷負擔。

### 2.2 驅動配置連續記憶體池（降低 Scatter-Gather 負擔）
- **現況**：userland 配置分頁後由驅動 pin 進 DMA，高解析度／多通道時 descriptor list 數量多。
- **設計**：
  - 依 `contigmalloc()`（40-bit/64-bit PCIe DMA 相容）配置固定對齊的大塊連續緩衝區，透過 `mmap` 映射給 userland，減少 SG descriptors。
  - **安全限制**：維持既有 `hw.hailo.max_pinned` 總上限計算（連續緩衝區計入同一個上限），關閉裝置或 `kill -9` 時遵守既有「確認 DMA 停止 → 否則 reset → 否則保留直到重開機」的鐵律。
  - 若 `contigmalloc()` 失敗，平滑退回既有 userland pinned-page 路徑。

### 2.3 `dma-buf` 零複製管線（`rp1_csi` → `hailo` → `v3d` / `rpi_kms`）
- **目標**：對齊本 repo 既有的原生共享介面（[v3d_dmabuf.h](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h)），避免相機影格先拷到 CPU 再餵 Hailo、再拷進 GPU/畫面。
- **設計**：
  - 第一步先抽出 `v3d_dmabuf` 的最小匯入 API（取得實體分頁陣列 + `v3d_fence`），讓 `hailo_dma.c` 能直接把 `dmabuf fd` 建成 DMA descriptor list。
  - **前置條件**：確認 `hailo`（無 IOMMU，能存取全部記憶體）與 `rp1_csi` / `v3d` 的快取一致性（`VM_MEMATTR_UNCACHEABLE` vs. 明確 `bus_dmamap_sync()`）。
  - 保留既有 root-only `/dev/hailo0` 安全模型。

### 2.4 多行程／多模型排程評估
- **現況**：同時只允許一個行程擁有 DMA（第二個拿到 `EBUSY`）。
- **評估**：HailoRT 的硬體狀態機切換成本高、且 Pi 5 沒有 PCIe IOMMU，多行程直接共用容易產生隔離與錯誤恢復複雜度。**建議維持單一 DMA 擁有者**，改由 userland daemon（例如單一 inference service）負責多模型佇列排程。

---

## 3. 實機驗證計畫（補齊尚未測過的風險項目）

| 項目 | 目的 | 驗收重點 |
|---|---|---|
| 新 sysctl 觀察 | 確認 `fw_timeouts`、`fw_errors`、`reset_count` | 正常負載下 `fw_timeouts=0`、`fw_errors=0`；韌體已在執行時執行 `dev.hailo.0.load=1`，`reset_count` 加 1（開機後第一次載入不會增加）；晶片重設後完全沒起來時 `fw_timeouts` 也會加 1 |
| 錯誤恢復（forced stop） | 補測只在 QEMU 模擬過的「韌體無回應 → 強制重設」路徑 | 建議於備份後、獨立測試環境進行：確認 `forced_stops` 加 1、記憶體未提前釋放、`dev.hailo.0.load=1` 後可恢復正常推論 |
| 長時間 soak test（>4 小時） | 驗證長時間熱平衡與記憶體穩定度 | 交替執行 2 個以上模型，檢查 `pinned`/`buffers`/`lists` 結束後歸零、`lost_msi=0`、`fw_timeouts=0`、`temperature` 穩定 |
| 韌體版本相容性 | 確認未來升級韌體時的行為 | 保持拒絕舊版格式並印出明確訊息；若升級 >4.24.0 韌體先檢查控制訊息結構 |

---

## 4. 非目標（Non-Goals）
- 不開放一般非 `root` 使用者直接開啟 `/dev/hailo0`（Pi 5 對 PCIe 無 IOMMU）。
- 不放行韌體更新、快閃記憶體寫入、或關閉過電流保護的連續功耗量測 ioctl。
- 不將受授權限制的 `hailo8_fw.4.24.0.bin` 放進 repo 或公開映像。
