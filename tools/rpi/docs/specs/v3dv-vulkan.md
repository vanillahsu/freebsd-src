# Mesa `v3dv`（Vulkan）在 Raspberry Pi 5 `v3d(4)` 上的 Bring-Up 規格

> 日期：2026-12-29；2026-12-30 更新 Phase 2–4 的測試結果；2026-12-31 補充 `desktop-13` 驗證與 `vkwsi` 目視結果。
> 狀態：Phase 1 的 ABI 定義已完成（`v3d_drm.h`、`v3d_reg.h`）；Phase 2 的 `hw.v3d.multisync`（含 `V3D_DRM_SUBMIT_EXTENSION`）與 `hw.v3d.csd`（等待時放開 `sc->lock`）已接進 `v3d.c`，驅動預設關閉（`0`），新 Pi 5 映像（`build-image.sh`）已於 `loader.conf` 設為 `1`；正式測試 `drmcsd` 已加入，2026-12-30 於實機（`12855c98d2e`，`RPI5-NODEBUG`）通過，並在兩者開啟時使用桌面數分鐘沒有 GPU 錯誤。Phase 3 的 TFU 已接線（驅動預設 `hw.v3d.tfu=0`，映像設為 `1`），輸出與 mipmap 於 2026-12-30 在實機（`ad05ec80608`，`RPI5-NODEBUG`）通過；CPU 佇列的計時查詢與間接運算（驅動預設 `hw.v3d.cpu_queue=0`，映像設為 `1`）同日在實機（`5388ddd067d`，`RPI5-NODEBUG`）通過 `drmcpu` 與 `v3dv` 測試，效能查詢仍不支援（回傳 `EOPNOTSUPP`）；Phase 4 的 `WITH_VULKAN=1` 建置與打包已完成，`board-files.sh` 亦會在 `rpi5-vulkan-test.txz` 存在時將 `v3dv` 與 ICD JSON 一併裝進映像（`/usr/local/rpi5-vulkan` 與 `/usr/local/share/vulkan/icd.d/broadcom_icd.aarch64.json`）。2026-12-30 於 `desktop-12` 實機通過基本測試（緩衝區與圖片的複製、填滿、清除、運算著色器）、render pass 清除與讀回（`vkgfxtest`）、Wayland 視窗顯示（`vkwsi`），以及包含頂點／片段著色器三角形繪圖在內的 **60 分鐘壓力測試**（897 + 882 輪、約 82 萬個 GPU 工作，無失敗／重設／MMU 錯誤，最高 59.1 °C）；`desktop-13`（`29cbd512552`）已確認開機後四個 GPU 設定皆為 `1`，並於 2026-12-31 由使用者目視確認 `vkwsi` 視窗顏色正常。大型 3D 遊戲與更長時間測試仍待驗證。
> 前置文件：[v3d-mesa-interface.md](v3d-mesa-interface.md)（GLES 離屏與 K1 顯示已於實機通過）。
> 依據：`src/sys/arm64/broadcom/bcm2712/v3d.c`、`v3d_drm.h`、`v3d_reg.h`、`v3d_sync.h`、`v3d_sync.c`、`src/tools/rpi/mesa-rpi5/build.sh`；以及 Linux `drivers/gpu/drm/v3d/`（`v3d_regs.h`、`uapi/drm/v3d_drm.h`）與 Mesa `v3dv_device.c` 的公開規格。標註「未實機查證」者須於實作前以 Linux 原始碼或實機確認。

## 1. 目標與現況總覽

延續路線 2（原生實作與 Linux 相同的 DRM ioctl ABI，不修改 Mesa GPU 驅動），讓未修補的 Mesa `v3dv` Vulkan 驅動在 FreeBSD/arm64 的 `/dev/dri/renderD128` 上啟動，並通過 `vulkaninfo` 與 `v3dtest` 驗證。

`v3d(4)` 目前狀態對照 `v3dv` 需求：

| 項目 | Linux UAPI / 參數 | `v3d(4)` 現況 | 缺口 |
|---|---|---|---|
| `SUBMIT_CL` | `DRM_V3D_SUBMIT_CL` (`0x40`) | 已實作（含 binner spill，以及 `hw.v3d.multisync` 開啟時的 `V3D_DRM_SUBMIT_EXTENSION` / `v3d_multi_sync` 解析） | `hw.v3d.multisync` 預設 `0`；`drmcsd` 與 60 分鐘壓力測試已於 `desktop-12` 實機通過（見 3.2） |
| `cache flush` | `V3D_PARAM_SUPPORTS_CACHE_FLUSH` (`9`) / `DRM_V3D_SUBMIT_CL_FLUSH_CACHE` (`0x01`) | `V3D_DRM_PARAM_CACHE_FLUSH` 已回傳 `1`；每次 job 前後皆執行 `v3d_cache_invalidate()` 與 `v3d_cache_clean()` | 已滿足；若要區分旗標再細化 |
| `syncobj` reset / signal | `DRM_IOCTL_SYNCOBJ_RESET` (`0xc4`) / `SIGNAL` (`0xc5`) | **已實作**（`v3d_drm_syncobj_update()`） | `count_handles == 0` 時回傳 `EINVAL`（已核對 `v3d.c`） |
| `syncobj` handle ↔ fd | `HANDLE_TO_FD` (`0xc1`) / `FD_TO_HANDLE` (`0xc2`) | **已實作**（同時相容 `v3d_drm_syncobj_handle` 與 `v3d_drm_syncobj_handle2`；支援 `V3D_DRM_SYNCOBJ_SYNC_FILE` 與 `flags == 0` 的 `OPAQUE_FD`） | 已於 `v3d_drm_syncobj_convert()` 支援 `flags == 0`（每次匯入配置新 handle） |
| `SUBMIT_CSD` | `DRM_V3D_SUBMIT_CSD` (`0x47`, offset `0x07`) | **已接線 `V3D_DRM_SUBMIT_CSD` 至 `v3d_worker`（`hw.v3d.csd` 預設 `0`）**，等待時放鎖並於完成後呼叫 `v3d_cache_clean()` | `drmcsd` 與 60 分鐘壓力測試已於 `desktop-12` 實機通過（見 3.1）；`coef[4]` 尚未處理 |
| `multi_sync` | `V3D_PARAM_SUPPORTS_MULTISYNC` (`11`) / `DRM_V3D_EXT_ID_MULTI_SYNC` (`0x01`) | **已接線至 `v3d.c`（`hw.v3d.multisync` 預設 `0`）**；支援 `V3D_DRM_SUBMIT_EXTENSION` 與動態 `in_ext` / `out_syncs` | `drmcsd` 與 60 分鐘壓力測試已於 `desktop-12` 實機通過（見 3.2） |
| `SUBMIT_TFU` | `DRM_V3D_SUBMIT_TFU` (`0x46`, offset `0x06`) | **已接線至 `v3d_worker`（`hw.v3d.tfu` 預設 `0`）**；支援 `V3D_HUB_INT_TFUC` 等待與 `v3d_cache_clean()` | 2026-12-30 於 `desktop-12` 實機通過：raster 複製逐點正確、OpenGL ES mipmap 與計算值最多差 2，60 分鐘壓力測試亦通過 |
| `SUBMIT_CPU` | `DRM_V3D_SUBMIT_CPU` (`0x4b`, offset `0x0b`) / `V3D_PARAM_SUPPORTS_CPU_QUEUE` (`12`) | **已實作計時查詢與間接運算（`hw.v3d.cpu_queue` 預設 `0`）**；效能查詢仍回傳 `EOPNOTSUPP` | 2026-12-30 於實機通過（`drmcpu` 與 `v3dv` 的間接運算、計時查詢）；效能查詢仍不支援 |
| `timeline syncobj` | `DRM_CAP_SYNCOBJ_TIMELINE` (`0x14`) | 回傳 `0` | **不需要**（`v3dv` 主動關閉並自行模擬） |
| `perfmon` | `V3D_PARAM_SUPPORTS_PERFMON` (`10`) | 回傳 `0` | 可選，非 `v3dv` 啟動必要條件 |

> 備註：Linux `DRM_IOCTL_V3D_*` 的 ioctl 編號為 `DRM_COMMAND_BASE` (`0x40`) 加上 `DRM_V3D_*` offset（`SUBMIT_TFU` = `0x46`、`SUBMIT_CL` = `0x40`、`SUBMIT_CSD` = `0x47`、`SUBMIT_CPU` = `0x4b`）。

## 2. Mesa `v3dv` 啟動檢查需求

如 [v3d-mesa-interface.md](v3d-mesa-interface.md) 第 2 節所述，Mesa `src/broadcom/vulkan/v3dv_device.c` 的 `device_has_expected_features()` 在初始化物理裝置時會透過 `DRM_IOCTL_V3D_GET_PARAM` 檢查下列五項必要功能，缺任一項即回傳 `VK_ERROR_INITIALIZATION_FAILED`（訊息 `Kernel driver doesn't have required features.`）：

1. **`has_tfu`**（`V3D_PARAM_SUPPORTS_TFU` = `7`）
2. **`has_csd`**（`V3D_PARAM_SUPPORTS_CSD` = `8`）
3. **`has_cache_flush`**（`V3D_PARAM_SUPPORTS_CACHE_FLUSH` = `9`）
4. **`has_multisync`**（`V3D_PARAM_SUPPORTS_MULTISYNC` = `11`）
5. **`has_cpu_queue`**（`V3D_PARAM_SUPPORTS_CPU_QUEUE` = `12`）

另外 `v3dv` 亦要求：
- 裝置匯流排類型為 `DRM_BUS_PLATFORM`，驅動名稱為 `v3d`（已由 `libdrm-rpi5` 修補與 `hw.dri.N.busid` 滿足）。
- `DRM_CAP_SYNCOBJ` = `1`、`DRM_CAP_TIMESTAMP_MONOTONIC` = `1`（皆已滿足）。
- `GLOBAL_RESET_COUNTER` (`15`) 與 `CONTEXT_RESET_COUNTER` (`16`)（皆已滿足）。
- 完整 `syncobj` 操作：create、destroy、wait、reset、signal、sync file import/export。

## 3. 各項介面與驅動設計細節

### 3.1 `V3D_SUBMIT_CSD`（Compute Shader Dispatch）

`v3d.c` 已有同步函式 `v3d_csd_run(sc, cfg[7], timeout, &time, &fault)`，供自我測試與 `/dev/v3d0` 使用，已於自我測試與內部 ioctl 驗證過 V3D 7.1 的 CSD 暫存器：
- `V3D_CSD_QUEUED_CFG(1..6)` 先寫入，`V3D_CSD_QUEUED_CFG(7)` 寫 `0`，最後寫 `V3D_CSD_QUEUED_CFG(0)` 觸發 dispatch。
- 等待 `V3D_CORE_INT_CSDDONE` (`1u << 6`)。
- 逾時或異常時傾印 `V3D_CSD_STATUS` (`0x0900`) 與 `V3D_CSD_CURRENT_CFG(4)` (`0x0968`)。

`V3D_DRM_SUBMIT_CSD` 非同步 ioctl 已實作（`hw.v3d.csd`，不經過 `v3d_csd_run()`）：
- 結構 `struct drm_v3d_submit_csd`：`cfg[7]`、`coef[4]`、`bo_handles`、`bo_handle_count`、`in_sync`、`out_sync`、`perfmon_id`、`extensions`。
- `struct v3d_job` 以 job type 區分 `CL` / `CSD`，並有對應參數的 union；`TFU` / `CPU` 待 Phase 3。
- `v3d_worker` 經 `v3d_client_map()`、`v3d_job_run_csd()` 執行工作，等待時（`v3d_job_wait_csd()`）設定 `sc->busy` 並放開 `sc->lock`。
- 完成後呼叫 `v3d_cache_clean()`、`v3d_fault_poll()`；失敗則 `client->resets++` 並呼叫 `v3d_recover(sc)`。等待期間 GPU 已被重設或停用時只回傳 `EIO`，不再存取暫存器，也不重複重設。
- 測試：`tools/tools/v3dtest/drmcsd.c`。2026-12-30 於實機 100 輪結果全部正確，存取未對應位址後能恢復。拿掉 `v3d_cache_clean()` 時，測試在有模擬快取的軟體模型中會失敗。
- **注意**：`v3d_drm_submit_csd()` 目前會拒絕非零 `coef[0..3]`（回傳 `EINVAL`）。此欄位在 Linux `v3d_submit.c` 會寫入 `V3D_CSD_QUEUED_CFG(1..4)` 或對應的 coeff 暫存器；**須確認 V3D 7.1 的 `V3D_CSD_QUEUED_CFG` 與 `coef` 對應方式**（詳見第 5 節）。

### 3.2 `v3d_multi_sync`（`DRM_V3D_EXT_ID_MULTI_SYNC`）

- 所有 submission ioctl（`SUBMIT_CL`、`SUBMIT_CSD`、`SUBMIT_TFU`、`SUBMIT_CPU`）的 `extensions` 欄位指向 `struct drm_v3d_extension` 鏈結串列（`next`、`id`、`flags`）。
- `struct drm_v3d_multi_sync`（`id = 0x01`）：
  - `in_syncs` / `in_sync_count`：指向 `struct drm_v3d_sem` 陣列（`handle`、`flags`、`point`、`mbz[2]`）。
  - `out_syncs` / `out_sync_count`：同上。
  - `wait_stage`：套用等待相依的佇列階段（`V3D_BIN`、`V3D_RENDER`、`V3D_TFU`、`V3D_CSD`、`V3D_CPU`）。因目前 `v3d_worker` 為單一序列化佇列，所有 `in_syncs` 皆在工作開始前等待即可，語意保守但安全。
- `v3d_job` 的 `in_ext` 與輸出 syncobj 為動態配置，`v3d_job_queue()` 維持「all or nothing」：任何一個 handle 無效即不修改任何 syncobj、不加入佇列。
- 若存在 `multi_sync` extension，依 Linux 語意覆寫結構體上原本的單一 `in_sync` / `out_sync` 欄位。
- `point` 欄位因不支援 timeline syncobj，非 `0` 時回傳 `EINVAL`（與 Linux `v3d_get_multisync_post_deps()` 的行為是否相同，尚未核對）。
- 測試：`drmcsd` 對 `CL` 與 `CSD` 各測 3 個 `in_syncs`、3 個 `out_syncs` 與錯誤參數，2026-12-30 於實機通過。
- **測試的限制**：目前佇列一次只執行一個 job，且依提交順序執行，工作開始前它等待的 fence 都已完成，因此測試無法發現「少等了某個 `in_sync`」的錯誤。拆成多個佇列時必須重新設計這項測試。

### 3.3 `V3D_SUBMIT_TFU`（Texture Formatting Unit）

`v3d_reg.h` 已定義 `V3D_HUB_INT_TFUC` (`1u << 1`) 與 V3D 7.1 `V3D_TFU_*` 暫存器（`0x00700`–`0x00734`，含 `V3D_V7_TFU_IOC`），`v3d.c` 已實作 TFU 處理路徑（`hw.v3d.tfu` 預設 `0`），等待時放開 `sc->lock`、於 `v3d_mmu_fault()` 一併喚醒 `&sc->hub_sts`，並設有獨立的 2 秒上限（`V3D_TFU_MAX_TIME`）。2026-12-30 於實機驗證：raster→raster 複製（最大 1920×1080）逐點正確，raster→UIF→raster 經 `v3dv` 來回 20 次正確，OpenGL ES 的 mipmap（8×8 到 1024×512）與計算值最多差 2；開啟後使用桌面沒有 GPU 錯誤。`v3d_drm.h` 也已定義 `SUBMIT_TFU`（含 `v71.ioc`）、`SUBMIT_CSD`（`extensions` 於位移 72、含尾端 `flags`）、`SUBMIT_CPU`（24 bytes）、`extension`、`multi_sync`、`sem`。
- Linux `drivers/gpu/drm/v3d/v3d_regs.h` 中，TFU 暫存器在 V3D 7.1（`ver >= 71`）由舊版 `0x004xx` 移至 `0x007xx`（`0x00700`–`0x00734`）。目前用到的暫存器已由實機輸出證實；仍須確認 `0x00704` 與 `0x00734` 之後的欄位與 `BUSY`/`NFREE` 位元。
- 結構 `struct drm_v3d_submit_tfu`：`icfg`、`iia`、`iis`、`ica`、`iua`、`ioa`、`ios`、`coef[4]`、`bo_handles[4]`、`in_sync`、`out_sync`、`flags`、`extensions`、`v71.ioc`（共 88 bytes）。
- 提交前確認 `V3D_TFU_CS` 非 busy；觸發後於 hub 中斷等待 `V3D_HUB_INT_TFUC`（注意：TFU 完成中斷位於 **hub** 而非 core，與 `CL`/`CSD` 不同）。
- 與 `v3d_job_wait_cl()` 相同，完成時仍需 `v3d_fault_poll(sc)` 避免 hub MMU 錯誤與完成中斷順序錯亂。

### 3.4 `V3D_SUBMIT_CPU`（CPU Queue）

`V3D_DRM_SUBMIT_CPU` 用於在 GPU 佇列相依順序中插入由核心 CPU 執行的操作，包含六種 extension ID：
- `DRM_V3D_EXT_ID_CPU_INDIRECT_CSD` (`0x02`)：從 BO 讀取 indirect dispatch 的 workgroup 數量並提交 CSD job。
- `DRM_V3D_EXT_ID_CPU_TIMESTAMP_QUERY` (`0x03`)：記錄 monotonic timestamp 寫入 BO。
- `DRM_V3D_EXT_ID_CPU_RESET_TIMESTAMP_QUERY` (`0x04`)：重設 timestamp query 槽位與 availability。
- `DRM_V3D_EXT_ID_CPU_COPY_TIMESTAMP_QUERY` (`0x05`)：複製 timestamp query 結果到目標 BO（32/64-bit、partial/availability）。
- `DRM_V3D_EXT_ID_CPU_RESET_PERFORMANCE_QUERY` (`0x06`)：重設 perf query（可先回傳成功並清零或對齊無 perfmon 語意）。
- `DRM_V3D_EXT_ID_CPU_COPY_PERFORMANCE_QUERY` (`0x07`)：複製 perf query。

由於 `v3d_worker` 本身已在核心執行緒中依序等待 `in_syncs` 並執行每個 job，CPU job 可直接在 `v3d_worker` 內以 `v3d_buf` 的核心映射（或 `pmap_kextract` / `sf_buf` / 暫存 KVA 映射）存取 BO 並完成讀寫，不需額外建立第二個排程器。但 `CPU_INDIRECT_CSD` 需在讀取 BO 後重用 `v3d_csd_run` 路徑。

### 3.5 Cache Flush 與 Syncobj 邊界

- **Cache flush**：`v3d_cache_invalidate()`（`V3D_L2TCACTL_FLUSHING | V3D_L2TCACTL_FLUSH` 與 `V3D_SLCACTL_ALL`）與 `v3d_cache_clean()`（`V3D_L2TCACTL_TMUWCF` 與 `V3D_L2TCACTL_FLUSHING | V3D_L2TCACTL_CLEAN`）已在每個 job 前後執行，因此 `V3D_DRM_PARAM_CACHE_FLUSH = 1` 已滿足 Mesa 需求。
- **Syncobj fd 互轉**：`v3d_drm_syncobj_convert()` 已同時支援 `V3D_DRM_SYNCOBJ_SYNC_FILE`（`0x01`）與 `flags == 0` 的 `OPAQUE_FD`（透過 `v3d_syncobj_fileops` 匯出／匯入，每次匯入皆配置新 handle）。

## 4. 分階段實作計畫

| 階段 | 範圍 | 修改檔案（預期） | 驗證方式 |
|---|---|---|---|
| **Phase 1：ABI 與 syncobj（已完成）** | `v3d_drm.h` 已新增 `SUBMIT_TFU`（含 `v71.ioc`）、`SUBMIT_CSD`（`extensions` 位移 72、含 `flags`）、`SUBMIT_CPU`（24 bytes）、`extension`、`multi_sync`、`sem` 與 `_Static_assert`（與 Mesa 26.3.3 一致）；`v3d.c` 既有 `SYNCOBJ_RESET` / `SIGNAL` 已可用，`HANDLE_TO_FD` / `FD_TO_HANDLE` 也已支援 `flags == 0`。 | `v3d_drm.h`、`v3d_sync.c`、`v3d.c` | `v3dtest` 新增 ioctl ABI / syncobj 單元測試（軟體模型 + VM） |
| **Phase 2：`SUBMIT_CSD` 非同步 + cache flush + `multi_sync`（已實作，驅動預設關閉、映像已開啟）** | 已重構 `struct v3d_job` 支援 job type 與動態 in/out syncs，實作 `extension` / `DRM_V3D_EXT_ID_MULTI_SYNC`（`hw.v3d.multisync=0` 預設拒絕 `V3D_DRM_SUBMIT_EXTENSION`），並將非同步 `V3D_DRM_SUBMIT_CSD`（`hw.v3d.csd=0`）接入 `v3d_worker`（等待時放開 `sc->lock`、完成後 `v3d_cache_clean()`）。 | `v3d.c`、`v3d_drm.h`、`v3dtest/drmcsd.c` | `drmcsd`、`drmjob`、`drmtest` 於軟體模型（兩個設定的四種組合）與實機通過；2026-12-30 於 `desktop-12` 通過 60 分鐘壓力測試，無 GPU 錯誤 |
| **Phase 3：`SUBMIT_TFU` + `SUBMIT_CPU`（部分已實作，驅動預設關閉、映像已開啟）** | `V3D_DRM_SUBMIT_TFU` 已接線（`hw.v3d.tfu=0`），含 `V3D_HUB_INT_TFUC` 等待與 `v3d_cache_clean()`；`V3D_DRM_SUBMIT_CPU`（`hw.v3d.cpu_queue=0`）的計時查詢與間接運算已實作；效能查詢仍回傳 `EOPNOTSUPP`。 | `v3d_reg.h`、`v3d.c`、`v3dtest/drmtfu.c`、`v3dtest/drmcpu.c` | `drmtfu`、`drmcpu`、TFU 輸出、mipmap、`v3dv` 間接運算與計時查詢，以及 60 分鐘壓力測試皆於 2026-12-30 在 `desktop-12` 實機通過 |
| **Phase 4：Mesa `v3dv` 交叉編譯與實機驗證（已完成，60 分鐘壓力測試通過）** | `mesa-rpi5/build.sh` 已支援 opt-in `WITH_VULKAN=1` 獨立建置 `-Dvulkan-drivers=broadcom`（含 `CLOCK_MONOTONIC_RAW` patch，不需要額外工具）並打包 `rpi5-vulkan-test.txz`；`board-files.sh` 會在套件存在時將驅動與 ICD JSON 納入映像。 | `src/tools/rpi/mesa-rpi5/build.sh`、`board-files.sh`、`vkgfxtest.c`、`vkwsi.c`、`mesa-26.3.3-freebsd-clock-monotonic-raw.patch` | 不經 loader 直接載入驅動的小測試、`vkgfxtest`（256×256 清除與讀回）、`vkwsi`（600 張 10.00 秒，另 5 次各 60 張）與 **60 分鐘 Vulkan 壓力測試**（含頂點／片段著色器三角形繪圖，897 + 882 輪、約 82 萬個工作、最高 59.1 °C、零錯誤／重設／MMU fault）皆於 2026-12-30 在 `desktop-12` 實機通過；2026-12-31 於 `desktop-13` 由使用者目視確認 `vkwsi` 視窗顏色正常；待大型 3D 遊戲與更長時間驗證 |

## 5. 風險與未查證的 V3D 7.1.10 暫存器細節

1. **V3D 7.1 TFU 暫存器偏移（部分未實機查證）**：`v3d_reg.h` 的 `0x00700`–`0x00734` 中，提交工作用到的來源、目的、大小、`ICFG` 與 `IOC` 已由實機輸出證實；`COEF0`–`COEF3`、`ICA`、`IUA`（YUV 用）未測，其他欄位仍須確認（含 `0x00704`、`0x00734` 之後欄位與 `V3D_TFU_CS_BUSY` / `NFREE` 位元遮罩）。
2. **CSD `coef[4]` 與 `V3D_CSD_QUEUED_CFG` 互動（未實機查證）**：`v3d_job_run_csd()` 與 `v3d_csd_run()` 皆僅寫入 `cfg[0..6]` 與 `cfg[7] = 0`，目前 `v3d_drm_submit_csd()` 會**拒絕非零 `coef[0..3]`（回傳 `EINVAL`）**；待核對 V3D 7.1 的 `coef` 暫存器位置後再評估開放。
3. **單一序列化佇列與共用緩衝區**：`v3d_worker` 目前一次只執行一個 job，好處是跨 queue 隱含同步簡單；但若未來拆成獨立佇列（`BIN`/`RENDER`/`TFU`/`CSD`/`CPU`），必須在 `v3d_dmabuf` 補強多佇列 fence 相依等待，並重新設計 `in_syncs` 的測試（見 3.2）。
4. **Hub / Core 中斷競態**：`V3D_HUB_INT_TFUC` 與 MMU 錯誤皆在 hub 中斷，與 core 中斷（`FLDONE`/`FRDONE`/`CSDDONE`）分屬不同執行緒；所有新 job type 結束時必須保留 `v3d_fault_poll(sc)`。
5. **Syncobj 非 sync_file fd 互轉（已支援）**：`v3d_drm_syncobj_convert()` 已支援 `flags == 0` 的 `OPAQUE_FD` 匯出與匯入（每次匯入配置新 handle），尚待實機與 `v3dv` 驗證 `VK_KHR_external_semaphore_fd`。
6. **Mesa `v3dv` 建置選項**：`mesa-rpi5/build.sh` 預設關閉 Vulkan，可用 `WITH_VULKAN=1` 開啟獨立建置 `-Dvulkan-drivers=broadcom` 並打包 `rpi5-vulkan-test.txz`；已確認不需要 `spirv-tools`、`glslangValidator` 或 Python `ply`，僅需 `CLOCK_MONOTONIC_RAW` patch。
7. **硬體錯誤與重設**：TFU 或 CSD 卡死時，`v3d_recover()` 的 SMS/PM reset 是否完整清除 TFU FIFO（`V3D_TFU_CS_TFURST`）須於實機壓力測試確認。
8. **打開 CSD / TFU 旗標會影響既有 OpenGL 桌面**：開啟 `V3D_DRM_PARAM_CSD` 與 `V3D_DRM_PARAM_TFU` 後，現有的 Mesa OpenGL 驅動也會開始使用它們（compute shader、產生 mipmap），因此**每打開一個功能旗標，都要重測現在的 Wayland / OpenGL 桌面**。`V3D_DRM_PARAM_CSD` 與 `V3D_DRM_PARAM_MULTISYNC` 已於 2026-12-30 在實機開啟並使用桌面數分鐘，沒有 GPU 錯誤；同日四個設定（含 TFU）都開啟時使用桌面，多完成 1,103 個工作，也沒有 GPU 錯誤。
