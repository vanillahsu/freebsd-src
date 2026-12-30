# `v3d(4)` 效能計數器（Perfmon）實作規格

> 狀態：Phase 1 安全 ioctl 骨架已入樹（預設關閉：`hw.v3d.perfmon=0`、`V3D_PERFMON_HW_VERIFIED=0`），所有效能計數器操作仍回傳 `EOPNOTSUPP`。
> 依據：[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c)、[v3d_drm.h](../../../../sys/arm64/broadcom/bcm2712/v3d_drm.h)、[v3d_reg.h](../../../../sys/arm64/broadcom/bcm2712/v3d_reg.h) 與 [v3dv-vulkan.md](v3dv-vulkan.md)。
> 本文件定義在 Raspberry Pi 5（BCM2712 / V3D 7.1）上為 `v3d(4)` 補齊 DRM perfmon 與 CPU queue 效能查詢所需的最小介面與驗證範圍。

## 1. 目前 `v3d.c` 現況

| 項目 | 目前狀態 | 位置 |
|---|---|---|
| `V3D_DRM_PARAM_PERFMON` (`10`) | 回傳 `0`（待 V3D 7.1 `PCTR` 暫存器驗證與接線後才開放） | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L2270-L2277) |
| `V3D_DRM_PARAM_MAX_PERF_COUNTERS` (`13`) | 回傳 `0`（同上） | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L2270-L2277) |
| `V3D_DRM_PERFMON_CREATE` / `DESTROY` / `GET_VALUES` | 已定義 `v3d_perfmon_ioctl()` 並由 `v3d_render_ioctl()` 呼叫，受 `hw.v3d.perfmon=0`（`CTLFLAG_RDTUN`）與 `V3D_PERFMON_HW_VERIFIED=0` 雙重保護；目前不論參數如何皆回傳 `EOPNOTSUPP`（啟用巨集與 tunable 後才執行基本欄位檢查並仍回傳 `EOPNOTSUPP`） | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L404-L411)、[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L4259-L4293)、[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L4350) |
| `V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY` (`0x06`) | `v3d_cpu_ext_load()` 已做基本欄位檢查；`v3d_drm_submit_cpu()` 與 `v3d_job_exec_cpu()` 皆回傳 `EOPNOTSUPP` | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3476-L3477) |
| `V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY` (`0x07`) | 同上，目前回傳 `EOPNOTSUPP` | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3488-L3489) |
| `perfmon_id`（`SUBMIT_CL` / `SUBMIT_CSD` / `INDIRECT_CSD`） | 非零時回傳 `EINVAL` | [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3372)、[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3715)、[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3774) |
| `v3d_reg.h` PCTR 暫存器 | 尚未定義任何 `PCTR` / `PERFMON` 暫存器 | [v3d_reg.h](../../../../sys/arm64/broadcom/bcm2712/v3d_reg.h) |

UAPI 結構現況：

- `struct v3d_drm_reset_performance_query`（40 bytes）：`base`（16）+ `syncs`（8）+ `count`（4）+ `nperfmons`（4）+ `kperfmon_ids`（8）。
- `struct v3d_drm_copy_performance_query`（56 bytes）：**已對齊 Mesa 26.3.3 UAPI（56 bytes）**。欄位配置為 `base`（0..15）、`do_64bit`（16）、`do_partial`（17）、`availability_bit`（18）、`pad`（19）、`offset`（20..23）、`stride`（24..27）、`nperfmons`（28..31）、`ncounters`（32..35）、`count`（36..39）、`syncs`（40..47）、`kperfmon_ids`（48..55）。

## 2. 所需 DRM ioctls 與 job `perfmon_id` 綁定

### 2.1 新增 DRM ioctls（對應 Linux `DRM_COMMAND_BASE + 0x08..0x0a`）

| ioctl | 編號 | 方向 | 最小語意 |
|---|---|---|---|
| `V3D_DRM_PERFMON_CREATE` | `_IOWR('d', 0x48, ...)` | IOWR | 建立 client 專有的 perfmon 物件；檢查 `ncounters`（`1..max_counters`）與每個 counter ID 合法性；回傳非零 `id`。 |
| `V3D_DRM_PERFMON_DESTROY` | `_IOWR('d', 0x49, ...)` | IOWR | 釋放 client 擁有的 `id`（若仍有 job 持有 refcount，待最後一個 job 完成後才回收記憶體）。 |
| `V3D_DRM_PERFMON_GET_VALUES` | `_IOWR('d', 0x4a, ...)` | IOWR | 以 `copyout()` 回傳該 `perfmon` 累計的 `ncounters` 個 `uint64_t` 計數值；若 `id` 不存在或非此 client 擁有則回傳 `EINVAL` / `ENOENT`。 |

實作前須補齊：

1. 在 [v3d_reg.h](../../../../sys/arm64/broadcom/bcm2712/v3d_reg.h) 新增 V3D 7.1 `PCTR` 暫存器定義（實作時須對照 Linux `v3d_regs.h` 並在實機驗證偏移與欄位）。
2. 在 `struct v3d_client` 以 handle 表管理 perfmon 物件，並於 `v3d_close` 時自動釋放所有殘留物件；新增 `sysctl hw.v3d.perfmon`（預設 `0`），關閉時 `V3D_DRM_PARAM_PERFMON` 與 `V3D_DRM_PARAM_MAX_PERF_COUNTERS` 維持回傳 `0`，三個 ioctl 回傳 `EOPNOTSUPP`。
3. 開啟 `hw.v3d.perfmon=1` 時，`V3D_DRM_PARAM_PERFMON` 回傳 `1`，`V3D_DRM_PARAM_MAX_PERF_COUNTERS` 回傳實機支援上限（須於 Pi 5 確認 `V3D_CORE_IDENT` 對應值，不寫死未查證常數）。

### 2.2 `SUBMIT_CL` / `SUBMIT_CSD` / `SUBMIT_TFU` 的 `perfmon_id` 綁定

- **`SUBMIT_CL`**：移除 `arg->perfmon_id != 0` 的拒絕；若 `perfmon_id != 0`，於 `v3d_job_queue()` 鎖定期間查找並增加 refcount，存於 `struct v3d_job`。`v3d_worker` 在 job 開始前啟動對應 PCTR、結束後停止並將差值累加回 `perfmon->values[]`，最後釋放 refcount。
- **`SUBMIT_CSD` 與 `CPU_INDIRECT_CSD`**：與 `SUBMIT_CL` 採用相同的 lookup / start / stop / accumulate / put 生命週期。
- **`SUBMIT_TFU`**：目前 [v3d_drm.h](../../../../sys/arm64/broadcom/bcm2712/v3d_drm.h#L236-L253) 的 `struct v3d_drm_submit_tfu` 並無 `perfmon_id` 欄位（與現行 UAPI 一致）；TFU job 不需綁定硬體 `perfmon_id`，僅需確保序列化執行時不誤停／誤覆蓋其他 job 的 active perfmon 狀態。
- 錯誤與重設：`v3d_worker` 在 job 失敗或 `v3d_recover()` 時仍必須正確釋放 `job->perfmon` 的 refcount，避免洩漏或懸空指標。

## 3. CPU Queue `RESET` / `COPY_PERFORMANCE_QUERY` 執行契約

沿用既有 `v3d_cpu_ext_load()` 與 `v3d_job_exec_cpu()` 路徑（參見 [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c#L3453-L3480)），完成以下契約：

### 3.1 `kperfmon_ids` 雙層指標 `copyin`

`kperfmon_ids` 在 UAPI 中為雙層指標（`uint64_t[] -> uint32_t[]`）：

- 第一層：長度為 `count` 的 `uint64_t` 陣列，第 `i` 個元素是第 `i` 個 query slot 的使用者態指標。
- 第二層：每個指標各指向長度為 `nperfmons` 的 `uint32_t` 陣列，存放該 query slot 對應的 perfmon IDs。
- 在 `v3d_cpu_ext_load()`（ioctl context）中完成所有兩層 `copyin()` 與邊界檢查，不得在 `v3d_worker` 執行緒中存取使用者態指標。
- 任一指標為 `0`、`nperfmons == 0`、`count == 0`、`count > V3D_SYNCOBJ_MAX` 或任意 ID 不屬於該 client 時，於送出前即回傳 `EINVAL`（維持 all-or-nothing）。
- 針對每個 `query` 內的所有 perfmon ID 取得 refcount，由 `v3d_cpu_job_free()` 統一釋放。

### 3.2 `RESET_PERFORMANCE_QUERY`

- 對 `i = 0 .. count - 1`：
  - 將 `query[i]` 的所有 perfmon 計數器清零（`values[] = 0`）。
  - 將對應 `syncs[i]` 重設為 unsignaled（或依既有 `CPU_RESET_TIMESTAMP_QUERY` 語意更新）。

### 3.3 `COPY_PERFORMANCE_QUERY`

對 `i = 0 .. count - 1`，目的位址為 BO 內 `offset + i * stride`（須先檢查整數溢位與 BO 範圍，越界則回傳 `EINVAL` 或失敗而不寫入）：

- **Availability 判斷**：以 `syncs[i]` 是否已 signaled 判斷該 query 是否 available。
- **`availability_bit` 正規化**：在 `v3d_cpu_ext_load()` 中以 `u.copy_perf.availability_bit != 0` 正規化為布林值（`v3d.c` 現有程式碼已照此處理）。
- **`do_64bit`**：
  - `true`：每個 counter 寫出 `uint64_t`（8 bytes）；若 `availability_bit` 為真，在所有 `ncounters` 之後寫出 `uint64_t` availability 值（`0` 或 `1`）。
  - `false`：每個 counter 截斷寫出 `uint32_t`（4 bytes）；若 `availability_bit` 為真，在所有 `ncounters` 之後寫出 `uint32_t` availability 值（`0` 或 `1`）。
- **`do_partial`**：
  - `true`：尚未 available 時仍允許寫出當前已累積值（或維持既有內容），並在有 `availability_bit` 時寫 `0`。
  - `false`：尚未 available 時不覆寫 counter 數值，僅在有 `availability_bit` 時寫 `0`（與 timestamp query 的 partial 語意一致）。
- **`v3d_cpu_ext_load()`**：補齊 `cpu->offset`、`cpu->stride`、`cpu->count`、`cpu->syncs`、`cpu->nsyncs` 與 `ncounters` 檢查，並於 `v3d_drm_submit_cpu()` 移除 `EOPNOTSUPP` 攔截（當 `hw.v3d.perfmon != 0` 時）。
- 寫入 BO 後須配合 CPU/GPU 快取一致性（與既有 CPU query 路徑一致）。

## 4. 最小測試計畫

### 4.1 `drmperf`（新增於 `tools/tools/v3dtest/`）

1. **Feature gate 關閉**：確認 `hw.v3d.perfmon=0` 時 `PARAM_PERFMON=0`、`PARAM_MAX_PERF_COUNTERS=0`，三個 `PERFMON_*` ioctl 與 `RESET`/`COPY_PERFORMANCE_QUERY` 回傳 `EOPNOTSUPP`。
2. **Lifecycle 與錯誤輸入**：`PERFMON_CREATE` / `GET_VALUES` / `DESTROY`；測試非法 counter ID、`ncounters=0`、跨 fd 存取不存在的 `id`、重複 destroy。
3. **Job 綁定**：對 `SUBMIT_CL` 與 `SUBMIT_CSD` 綁定同一個 `perfmon_id`（並穿插 `SUBMIT_TFU`），確認計數值單調遞增且不會歸零或損壞。
4. **CPU queue `RESET` / `COPY`**：驗證 `kperfmon_ids` 雙層指標、32-bit 與 64-bit 輸出、`do_partial`（0/1）、`availability_bit`（0/1 與非 1 的非零輸入正規化為 1），以及 `offset + i * stride` 邊界與溢位檢查。
5. **Cleanup / Recovery**：建立 perfmon 後不 destroy 直接關閉 fd，以及在 job 失敗/GPU reset 後確認無記憶體洩漏或 panic。

### 4.2 Raspberry Pi 5 實機驗證清單

- [ ] 確認 V3D 7.1 `PCTR` 暫存器偏移與 `MAX_PERF_COUNTERS` 數值。
- [ ] `hw.v3d.perfmon=0`（預設）時既有 `drmtest`、`drmcsd`、`drmtfu`、`drmcpu` 與 Wayland/OpenGL 桌面無迴歸。
- [ ] `hw.v3d.perfmon=1` 時執行 `drmperf` 全數通過。
- [ ] `hw.v3d.perfmon=1` 時執行 `v3dv` 效能查詢小測試（若啟用），確認無 GPU hang 或 MMU fault。
- [ ] 反覆開關 fd 與提交錯誤參數，確認 `vmstat -m` 無穩定成長。
