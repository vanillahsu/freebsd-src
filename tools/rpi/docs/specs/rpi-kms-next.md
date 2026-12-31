# `rpi_kms` 後續演進規格：硬體游標、Modeset／Hotplug 與 Atomic 路線圖

> 日期：2026-12-30
> 狀態：Draft（工程規劃）
> 目標硬體：Raspberry Pi 5（BCM2712）
> 依據：[`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c)、[`rpi_kms_drm.h`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms_drm.h)、[`v3d_dmabuf.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h)、[`v3d_drm.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_drm.h)、[`bcm2712_dma40.h`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_dma40.h)。
> 相關規格：[graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md)、[v3d-mesa-interface.md](v3d-mesa-interface.md)、[rp1-dsi.md](rp1-dsi.md)。

---

## 1. 現況能力與精確限制

`rpi_kms` 目前是建置在韌體 console framebuffer（`efifb` 或 `fb`）之上的最小化 DRM KMS 裝置（`/dev/dri/card1`，`KMS_MINOR = 1`，預設 `hw.rpi_kms.enable = 0`，僅 root `0600` 可開啟）。

### 1.1 已實作能力

| 面向 | 現況實作（來源） |
|---|---|
| 裝置與 DRM 識別 | `hw.dri.1.busid = "platform:/rpi_kms"`、`hw.dri.1.compatible = "freebsd,rpi-kms"`；僅支援單一 `master`（第一個開啟或 `KMS_SET_MASTER`）與 `KMS_GET_MAGIC`/`KMS_AUTH_MAGIC`（固定 magic `1`） |
| 物件拓撲 | 單一 CRTC（`KMS_ID_CRTC = 1`）、單一 Encoder（`KMS_ID_ENCODER = 2`，`KMS_ENCODER_TMDS`）、單一 Connector（`KMS_ID_CONNECTOR = 3`，`KMS_CONNECTOR_HDMIA`）、單一 Plane（`KMS_ID_PLANE = 4`，`type = Primary`）；屬性僅 `type`（immutable enum）與 `DPMS` |
| Buffer 與 PRIME | `KMS_CREATE_DUMB` / `MAP_DUMB` / `DESTROY_DUMB`、`V3D_DRM_PRIME_TO_FD` / `FROM_FD`（共用 [`v3d_dmabuf.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h)）；上限 `hw.rpi_kms.mem`（預設 256 MB）、每 client 最多 `4096` handle / `1024` FB |
| Framebuffer 格式 | 僅 32-bit 單平面線性格式（modifier 必須為 `0`），依 console `fb_rgboffs` 決定 `XR24`/`AR24` 或 `XB24`/`AB24`；支援 `KMS_ADDFB` / `KMS_ADDFB2` / `KMS_RMFB` |
| 顯示更新與搬運 | `kms_worker` kproc 以 60 Hz 軟體計時器（`KMS_PERIOD = SBT_1S / 60`）將 `sc->next` 複製到 Write-Combining 映射的 console framebuffer（`sc->screen`）；優先使用 `bcm2712_dma40`（`>= 64 KiB`、`KMS_DMA_MAX_BLOCKS = 16384`），失敗或逾時後永久退回 CPU `memcpy()` |
| 局部更新與同步 | `KMS_DIRTYFB`（最多 `256` 個 clip）會等待 `v3d_dmabuf_get_fence()` 完成後局部複製；`KMS_PAGE_FLIP` 支援 `KMS_PAGE_FLIP_EVENT`，在 60 Hz tick 檢查 `v3d_dmabuf_idle()`，未完成則遞增 `hw.rpi_kms.waits` |
| Vblank 與事件 | `KMS_WAIT_VBLANK` 支援 `RELATIVE` / `EVENT` / `NEXTONMISS`；透過 `read(2)` / `poll(2)` / `kqfilter` 輸出 `KMS_EVENT_VBLANK` 與 `KMS_EVENT_FLIP_COMPLETE`（每 client 佇列上限 `128`） |
| Capabilities | `DUMB_BUFFER=1`、`DUMB_PREFERRED_DEPTH=24`、`DUMB_PREFER_SHADOW=1`、`ADDFB2_MODIFIERS=1`、`CRTC_IN_VBLANK_EVENT=1`、`TIMESTAMP_MONOTONIC=1`、`CURSOR_WIDTH=64`、`CURSOR_HEIGHT=64`、`PRIME=IMPORT\|EXPORT`；`ASYNC_PAGE_FLIP=0`、`SYNCOBJ=0`、`SYNCOBJ_TIMELINE=0`；`KMS_SET_CLIENT_CAP` 僅接受 `UNIVERSAL_PLANES`（`2`） |
| 觀測性 sysctl | 調整：`hw.rpi_kms.enable`、`hw.rpi_kms.mem`、`hw.rpi_kms.dma`；計數：`flips`、`waits`、`copy_us`、`dma_copies`、`dma_errors` |
| Console 接管與除錯 | `kms_console_hold()` / `release()` 透過 `FB_FLAG_NOWRITE` 暫停 `vt(4)` 繪圖；`panic` 或 `kdb_active` 時於 `kms_console_enter()` 等待進行中的 DMA（`20 ms`）後交還畫面，結束後由 `kms_redraw()` 重繪 |

### 1.2 精確限制

1. **固定開機模式（無真正 modeset）**
   - `kms_mode_init()` 僅依據開機 framebuffer 寬高合成**唯一**一個 mode，porch 為寫死常見值（`+48/+32/+80`、`+3/+5/+23`）、`vrefresh = 60`、`KMS_MODE_NHSYNC | KMS_MODE_NVSYNC`。
   - `kms_set_crtc()` 若 `arg->mode.hdisplay != sc->mode.hdisplay || arg->mode.vdisplay != sc->mode.vdisplay` 直接回傳 `EINVAL`。
   - `kms_get_connector()` 固定回報 `KMS_CONNECTED`、`KMS_CONNECTOR_HDMIA`、`mm_width = mm_height = 0`、`subpixel = KMS_SUBPIXEL_UNKNOWN`。
2. **無硬體游標（no cursor plane）**
   - `kms_set_cursor()`（同時處理 `KMS_CURSOR` 與 `KMS_CURSOR2`）僅放行「清除游標」（`(flags & KMS_CURSOR_BO) != 0 && handle == 0`），避免 wlroots 每次送出畫面時因失敗而中止。
   - 任何 `handle != 0` 或單純 `KMS_CURSOR_MOVE` 皆回傳 `ENXIO`；`KMS_CURSOR2` 的 `hot_x`/`hot_y` 完全忽略。
   - `KMS_GETPLANERESOURCES` 在啟用 `UNIVERSAL_PLANES` 後僅回報單一 `Primary` plane，無 `Cursor` plane。
3. **無 hotplug 與實體電源控制**
   - 無 EDID 讀取、無 HPD 中斷或事件通知、無 HDMI/HVS 暫存器存取。
   - `DPMS` 屬性切換（`kms_set_property()`）僅將 `sc->screen` 清為全黑，並未真正關閉輸出訊號。
4. **無 atomic KMS**
   - `KMS_SET_CLIENT_CAP` 拒絕 `DRM_CLIENT_CAP_ATOMIC`（`3`）與其他未知 cap（回傳 `EOPNOTSUPP`）。
   - 未實作 `DRM_IOCTL_MODE_ATOMIC`、`MODE_GETPROPBLOB`、CRTC/Plane 屬性（`ACTIVE`、`MODE_ID`、`FB_ID`、`CRTC_ID`、`SRC_*`、`CRTC_*`、`IN_FORMATS`、`IN_FENCE_FD`、`OUT_FENCE_PTR`）。
5. **軟體計時與複製瓶頸**
   - 60 Hz 軟體計時器與真實顯示 vblank 無同步，全螢幕複製期間可能撕裂（tearing）。
   - 同時僅允許一個 pending flip（`sc->next != NULL` 回傳 `EBUSY`），且 `v3d_dmabuf_idle()` 僅在 60 Hz tick 輪詢，GPU 若剛逾越 tick 才完成將額外延遲一幀。

---

## 2. 硬體游標設計規劃

目標：讓 `labwc`（wlroots）等 compositor 在游標移動時不必重繪並全螢幕/局部搬運整個 Primary FB，降低 CPU/DMA 負載與輸入延遲。

### 2.1 Userland ABI 兩階段相容

| 階段 | 介面 | 說明 |
|---|---|---|
| Phase C1（Legacy ioctl） | 擴充 `KMS_CURSOR`（`0xa3`）與 `KMS_CURSOR2`（`0xbb`） | 保留既有 struct 佈局（`kms_cursor` / `kms_cursor2`）。支援 `KMS_CURSOR_BO`（設定/清除 64×64 ARGB8888 BO）與 `KMS_CURSOR_MOVE`（更新 `x`/`y` 座標）；`KMS_CURSOR2` 額外記錄 `hot_x`/`hot_y` 供後續硬體或合成座標換算。回報既有 `KMS_CAP_CURSOR_WIDTH = 64`、`KMS_CAP_CURSOR_HEIGHT = 64`。 |
| Phase C2（Universal Cursor Plane） | 新增 `KMS_ID_PLANE_CURSOR`（`type = 2` / `"Cursor"`） | 在 `client->planes` 為 true 時，`KMS_GETPLANERESOURCES` 回報 2 個 plane（Primary + Cursor）。支援 `XR24`/`AR24`（或 `XB24`/`AB24`）與線性 modifier `0`，與未來 Atomic 模式直接銜接。 |

### 2.2 後端實作選項與選型

1. **選項 A：Mailbox / 韌體游標通道（過渡期選項）**
   - 若目前 Pi 5 韌體對 framebuffer 介面仍提供 cursor plane/property tag，可透過 `bcm2835_firmware` mailbox 更新游標影像與座標。
   - **限制**：須先在實機確認 Pi 5 韌體是否實際實作 cursor tag（部分 Pi 5/FKMS 移除後已不保證支援）；即使可用，仍屬軟體/韌體非同步路徑，無法對齊 HVS vblank。
2. **選項 B：HVS 原生硬體 plane（長期目標，隨 VC6/HVS KMS 落地）**
   - 在 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 的 HVS display list 中配置獨立游標 plane（`64×64` ARGB8888），僅更新 dlist 的座標/stride/address 即可零複製合成，並天然與 HVS vblank 同步。
3. **選項 C：軟體 fallback（當韌體不暴露 cursor 或無 HVS 驅動時）**
   - 若探測不到韌體游標介面且 HVS 未就緒，維持可預測的降級行為：
     - **預設保守模式（現況）**：`KMS_CURSOR`/`KMS_CURSOR2` 在 `handle != 0` 時回傳 `ENXIO`，讓 wlroots/Xorg 自行退回 software cursor（避免雙重游標與 dirty 競爭）。
     - **選配核心疊加模式（實驗）**：僅在未來確認 compositor 不支援 fallback 時才考慮在 `kms_worker` 複製路徑中將游標 BO alpha-blend 至 `sc->screen`（必須維護舊游標區域還原與 `kms_copy` 互斥，複雜度較高，不建議作為首選）。

**建議策略**：先實作 `KMS_CURSOR` / `KMS_CURSOR2` 的狀態機與 BO refcount/驗證邏輯（掛鉤 backend ops `set_cursor` / `move_cursor`），預設走「偵測韌體/HVS → 無可用硬體則回傳 `ENXIO` 觸發 userland software cursor fallback」。

---

## 3. Modeset / Hotplug / Atomic 路線圖

本節將現行 `rpi_kms`（copy-to-console-fb）逐步演進至完整 DRM/KMS 顯示管線。

### 3.1 Phase 1：EDID 與 Connector 探測（前置準備）

- **EDID 取得**：
  - 透過 HDMI DDC（I2C `0x50`）或韌體介面（若可用）讀取 128–256 bytes EDID。
  - 建立 `EDID` blob property（immutable）掛於 `KMS_ID_CONNECTOR`，並解析 `mm_width` / `mm_height`、preferred mode 與支援解析度清單（取代目前寫死的單一 mode）。
- **Pi 5 Rev 1.1 實機顯示節點與 HDMI 狀態（`ofwdump -a` / dmesg）**：
  - 驗證環境：Raspberry Pi 5 Model B Rev 1.1，`FreeBSD 16.0-CURRENT #65 rpi5-support-n293303-14be93748e77`（`RPI5-NODEBUG`，`2026-12-31 19:30:01 CST`）。
  - 顯示管線 DT 節點：`pixelvalve@7c410000`、`pixelvalve@7c411000`、`mop@7c500000`、`moplet@7c501000`、`hdmi@7c701400`、`hdmi@7c706400`、`hvs@107c580000`。
  - HDMI DDC I2C 控制器節點：`i2c@7d508200`、`i2c@7d508280`。
  - 實機 HDMI link mode 狀態：`bcm2712_hdmi_audio1` 偵測到 HDMI1 處於 HDMI 模式，`bcm2712_hdmi_audio0` 則回報 HDMI0 非處於 HDMI 模式。
- **Connector 狀態與 Hotplug（HPD）**：
  - 監測 HDMI HPD 狀態，切換 `KMS_CONNECTED` / `KMS_DISCONNECTED`（目前固定 `KMS_CONNECTED`）。
  - 在狀態改變時更新 mode 清單、重新整理 `sc->info` / 輸出參數，並透過事件機制通知 userland（FreeBSD 端需配合 libudev/devd 或對應 hotplug 通知路徑）。
- **與 `rp1_dsi` 協作**：
  - 未來多輸出拓撲（如 HDMI0 + HDMI1 + DSI）需將目前寫死單例的 `KMS_ID_CRTC/ENCODER/CONNECTOR` 重構為陣列，並與 [rp1-dsi.md](rp1-dsi.md) 共用 connector/mode 抽象。

### 3.2 Phase 2：Modeset 與真實 Vblank 同步

- 接上 VC6 / HVS / HDMI（pixel valve + TXP/HDMI controller）後：
  - `kms_set_crtc()` 移除 `hdisplay/vdisplay == sc->mode` 限制，驗證 clock / timing 範圍後寫入 pixel valve 與 HVS dlist。
  - 以真實 HVS/PV vblank 中斷取代 `kms_worker` 的 60 Hz 軟體計時器（`kms_sleep_until`），同步回報 `kms_event_send()` 的 `tv_sec` / `tv_usec` / `sequence`。
  - `DPMS` 屬性改為真正控制 HDMI PHY / clock 啟停，而非僅以 `memset(sc->screen, 0, ...)` 清黑。
  - 保留 `hw.rpi_kms.dma` copy 路徑作為 fallback（或用於未支援 direct scanout 的 console/early boot）。

### 3.3 Phase 3：Atomic KMS 狀態驗證與提交

- **Client Cap 與新增 IOCTL**：
  - `KMS_SET_CLIENT_CAP` 支援 `DRM_CLIENT_CAP_ATOMIC`（開啟後隱含 `UNIVERSAL_PLANES`）。
  - 實作 `DRM_IOCTL_MODE_GETPROPBLOB` 與 `DRM_IOCTL_MODE_ATOMIC`。
- **必要屬性清單**：
  - Connector：`CRTC_ID`、`DPMS`、`EDID`（blob）。
  - CRTC：`ACTIVE`、`MODE_ID`（blob）。
  - Plane：`type`、`FB_ID`、`CRTC_ID`、`SRC_X/Y/W/H`（16.16 fixed-point）、`CRTC_X/Y/W/H`、`IN_FORMATS`（blob）；後續補 `IN_FENCE_FD` / `OUT_FENCE_PTR`（待 `v3d_sync` syncobj/sync_file 完整度就緒）。
- **狀態驗證（`TEST_ONLY` 路徑）**：
  - 將目標狀態複製至暫存 `kms_atomic_state`，在不修改硬體或 `sc->fb`/`sc->next` 的前提下檢查：
    - 物件 ID 與類型匹配、`master` 權限。
    - `ACTIVE` 與 `MODE_ID` 一致性、`FB` 範圍涵蓋 `CRTC` 區域、格式/modifier 支援。
    - 不允許同時有多個衝突的 pending commit（回傳 `EBUSY`）。
- **非同步提交與回滾**：
  - `DRM_MODE_ATOMIC_NONBLOCK` 必須立即回傳並排程至 worker/vblank IRQ，完成後發出 `KMS_EVENT_FLIP_COMPLETE`。
  - 若硬體寫入前失敗，完整釋放暫存 state 中的 `kms_fb` reference，避免洩漏或卡死 `sc->next`。

### 3.4 與 `v3d_dmabuf` 的 Page-Flip 協調

目前 [`v3d_dmabuf.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h) 已提供 `v3d_dmabuf_get_fence()` 與 `v3d_dmabuf_idle()`，但 `rpi_kms` 的協調方式仍有兩個可改善點：

1. **避免 tick 輪詢延遲**：目前 `kms_worker` 僅在 60 Hz tick 檢查 `v3d_dmabuf_idle(sc->next->bo->db)`，未完成則 `kms_waits++` 並等下一個 tick。後續可讓 `v3d_fence` 完成 callback 直接喚醒 `kms_worker`（或以 fence wait 取代輪詢），降低 frame drop。
2. **避免 `kms_dirty()` 持鎖等待阻塞**：目前 `kms_dirty()` 呼叫 `v3d_fence_wait(fence, SBT_MAX)` 時已正確先 `sx_xunlock(&sc->lock)`，未來引入 atomic commit queue 後，應延續「**無鎖等待 GPU fence、上鎖更新顯示狀態**」原則，並對單次 wait 設定合理 timeout 防護 GPU hang 導致 KMS 死鎖。
3. **邁向零複製 scanout**：在 VC6/HVS 支援直接掃描 `v3d_dmabuf` 實體/IOVA 頁面前，維持 `kms_bo_map()` + DMA40 copy 路徑；切換為 direct scanout 後，需確保 `v3d_dmabuf` 維持 uncached/WC 一致性，並在 flip 完成（收到硬體 frame-done）前保留舊 `fb` 與 `bo` 的 reference。

---

## 4. 實機最小測試計畫（Pi 5）

本計畫僅驗證在真實 Raspberry Pi 5 上啟用 `rpi_kms`（`hw.rpi_kms.enable=1`）後的基本正確性、回歸防護與游標/compositor 行為。

### 4.1 驗證項目與預期結果

| 編號 | 測試工具 / 步驟 | 驗證目標 | 通過標準 |
|---|---|---|---|
| T1 | `kldload rpi_kms`（或開機 loader tunables `hw.rpi_kms.enable=1`） | 裝置建立與 sysctl 輸出 | `/dev/dri/card1` 建立成功、`sysctl hw.dri.1` 回報 `platform:/rpi_kms`、無 kernel panic；`dmesg` 顯示解析度與 framebuffer 位址（無 DMA error） |
| T2 | `kmstest`（或等效 libdrm `drmModeGetResources` / `GetConnector` / `GetCrtc` 查詢） | KMS 拓撲與 Dumb buffer 翻頁 | 正確列舉 1 CRTC、1 Encoder、1 Connector（`HDMI-A-1`）、1+ mode；以 Dumb BO 繪製測試色塊並呼叫 `SETCRTC` / `PAGE_FLIP`（含 `EVENT`）與 `DIRTYFB` 正常顯示且 `hw.rpi_kms.flips` 遞增 |
| T3 | `kmstest` 游標測試（legacy `SET_CURSOR` / `MOVE_CURSOR`） | Cursor 清除與設定/降級契約 | `handle = 0` 清除游標回傳 `0`；未支援硬體游標時 `handle != 0` 穩定回傳 `ENXIO`（實作硬體游標後改為驗證影像顯示、移動與熱點偏移正確） |
| T4 | `labwc`（搭配 `v3d` render node 與 `rpi_kms` KMS） | 真實 Wayland compositor 整合 | 正常進入桌面、移動滑鼠游標不閃退（fallback software cursor 或硬體 cursor 運作正常）、視窗拖曳與局部重繪無花屏；觀察 `hw.rpi_kms.waits`、`copy_us`、`dma_copies`、`dma_errors`（`dma_errors` 應為 `0`） |
| T5 | 結束 `labwc` / `kmstest` 與觸發 `kdb`/console 切換 | Console 歸還與資源回收 | 關閉 master 後 `vt(4)` 文字 console 完整重繪、無殘影；重複開啟/關閉無記憶體洩漏（`hw.rpi_kms.mem` 配額正常回收） |

### 4.2 後續階段加測門檻

- **完成 Modeset / Hotplug 後**：加入 HDMI 熱插拔（拔插線確認 connector 狀態切換與恢復顯示）與至少 2 種解析度切換（如 `1920x1080` ↔ `1280x720`）。
- **完成 Atomic 後**：加入 `labwc`（開啟 atomic 路徑）與 `TEST_ONLY` 非法參數測試（確認不會影響目前畫面或觸發 kernel panic）。
