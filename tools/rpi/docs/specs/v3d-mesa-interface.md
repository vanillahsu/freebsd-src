# 讓 Mesa 使用 V3D 7.1:兩條路的評估

> 日期:2026-12-26。第 1 到 8 節是評估,第 9 節是裝置節點,已實作。
> 狀態:已決定走路線 2。
> 依據:Mesa 26.3.3 與 libdrm 2.4.134 原始碼(只讀)、`src/`(`477d75565ce` 加上未提交的修改)、實機測試結果。
> 標示「未查證」的部分來自一般知識,手邊沒有原始碼可以核對。
> 行數與工作量是估計,誤差可能到一倍。

## 1. 結論

**建議走路線 2:在現有的 `v3d` 驅動上,原生實作和 Linux 相同的 ioctl 介面。Mesa 的 GPU 驅動不用改。**

- Mesa 對 V3D 核心介面的需求不大:14 個 V3D ioctl,加上一小部分通用 DRM(GEM、syncobj、PRIME)。
- 硬體端最難的部分(供電、MMU、中斷、重設、binner、renderer、compute)已在實機驗證,路線 1 反而要重做或另外接上。
- 路線 1 缺的不是 V3D,而是「非 PCI 裝置」的 LinuxKPI 支援,這部分目前幾乎是空的。
- 主要代價:同步與共享緩衝區要自己寫;以後做完整 KMS 時可能要回頭用 LinuxKPI(見第 6 節)。

`graphics-vc6-v3d-iommu.md` 推薦 LinuxKPI,但它比較的對象是「自訂 ioctl 加上修改版 Mesa」。這裡的路線 2 使用相同的 Linux ioctl,那份文件列出的主要缺點(長期維護 Mesa 分支)大多不適用。

## 2. Mesa 需要什麼

| 項目 | OpenGL(`v3d`) | Vulkan(`v3dv`) |
|---|---|---|
| `GET_PARAM`、`CREATE_BO`、`MMAP_BO`、`WAIT_BO`、`GEM_CLOSE` | 必要 | 必要 |
| `SUBMIT_CL` | 必要 | 必要 |
| syncobj:create、destroy、wait、匯入/匯出 sync file | 必要(每次帶 fence 的 flush 都會匯出) | 必要,另需 reset、signal、handle/fd 轉換 |
| `SUBMIT_TFU`、`SUBMIT_CSD`、cache flush | 可選,回報不支援時少掉 mipmap、compute 等功能 | 必要 |
| multisync、`SUBMIT_CPU` | 可選,用於時間查詢 | 必要 |
| 重設計數參數 | 需要 | 需要 |
| PRIME(`HANDLE_TO_FD`/`FD_TO_HANDLE`)、`GET_BO_OFFSET` | 共享畫面時需要 | 共享畫面時需要 |
| 效能計數器(5 個 ioctl) | 可選 | 可選 |
| timeline syncobj | 不需要 | 不需要,`v3dv` 主動關閉並自行模擬 |

Vulkan 的五項必要功能在 `v3dv_device.c` 的 `device_has_expected_features()`,少一項就拒絕啟動。因此應先做 OpenGL ES 離屏,再做 Vulkan。

Mesa 還要能找到裝置:

- `v3dv` 只接受 `DRM_BUS_PLATFORM` 的裝置,且核心驅動名稱必須是 `v3d`。
- EGL 用 `drmGetDevice2()` 找裝置;失敗時 GBM 平台會初始化失敗,沒有退路。
- libdrm 2.4.134 在 FreeBSD 上只認 PCI 裝置(已讀原始碼確認),所以**兩條路都要修補 libdrm**,做法見第 9 節。

## 3. `src/` 現有的東西

| 部分 | 現況 |
|---|---|
| LinuxKPI 的 platform 裝置 | `platform_driver_register()` 只是空殼,直接回傳 `-ENXIO` |
| LinuxKPI 的中斷 | `lkpi_request_irq()` 只搜尋 PCI 裝置,V3D 不在 PCI 上 |
| `clk.h`、`reset.h` | 沒有 |
| `dma-fence`、`dma-resv`、`dma-buf`、`sync_file` | 沒有(應在外部的 `drm-kmod`,未查證) |
| `sys/dev/drm2` | 舊版 DRM,`.c` 檔約 29,000 行。沒有 syncobj,PRIME 固定回報不支援,原始碼已標示將移除。不建議使用 |

## 4. 現有 `v3d` 驅動的缺口(路線 2)

| 功能 | 已有 | 要補 |
|---|---|---|
| 記憶體 | 每個開啟檔案各自的緩衝區與隔離、`mmap`、釋放 | GEM handle、不固定的上限:已完成(render node)。快取屬性不必改:arm64 的 `VM_MEMATTR_UNCACHEABLE` 是 Normal Non-cacheable,CPU 寫入本來就能合併 |
| Compute | 使用者可提交,同步等待 | 非同步佇列 |
| Binner/renderer | 只有核心內的測試 | 開放給使用者提交 |
| Binner 記憶體不足 | 中斷位元已定義,沒有處理 | 補一塊記憶體後繼續(Mesa 模擬器每次給 256 KB);沒有這項,複雜畫面會停住 |
| TFU | 沒有 | 提交與中斷,暫存器位址要另找來源 |
| 同步 | 沒有 | syncobj、sync file(可 `poll` 的 fd)、緩衝區的隱含同步 |
| 重設 | 已在實機驗證 | 失敗工作的 fence 要通知等待者,並記錄是哪個 context 造成 |
| 時脈 | 固定最低頻率 | 有工作時升頻 |
| 權限 | 只有 root | 可給一般使用者的 render node;要先審查輸入檢查 |

每次只讓一個 client 使用 GPU,換 client 時重建對應。這比較慢,但隔離較好,初期足夠。

好的參考:Mesa 內的 `src/broadcom/simulator/` 以約 1,900 行 MIT 授權的程式實作了大部分 V3D ioctl,可用來確認語意。它不含暫存器位址,也幾乎沒有處理同步。`v3d_drm.h` 同樣是 MIT 授權。

## 5. 比較

| | 路線 1:移植 Linux `v3d` | 路線 2:原生實作相同介面 |
|---|---|---|
| 新寫或改寫的核心程式(估計) | 1,500–3,000 行,多數在 LinuxKPI 的 platform、中斷、時脈、重設 | OpenGL ES 離屏約 2,500 行;加上 Vulkan 與共享約 4,000 行 |
| 另外帶入的程式 | `drm-kmod` 核心與 Linux 驅動,要一起維護 | 無 |
| 需要下載 | `drm-kmod`、Linux `v3d` 原始碼、libdrm、Mesa 其餘相依套件 | libdrm、Mesa 其餘相依套件;另需少量暫存器資料 |
| 授權 | GPL(未查證各檔標示),需與 BSD 程式分開放 | BSD |
| 已驗證的程式 | 供電與重設要重新接上並重測 | 直接沿用 |
| 現有模型與測試 | 大多要改寫 | 直接沿用 |
| 最大風險 | LinuxKPI 與 CURRENT、`drm-kmod` 的版本搭配;非 PCI 裝置沒有先例可循 | syncobj、fence 與重設的語意錯誤,症狀是偶發停住或畫面錯誤 |
| 上游修正 | 較容易跟進 | 要自己看 Linux 的變更再實作 |
| 對以後 KMS 的幫助 | 大,可用同一套框架移植 `vc4` | 小,見第 6 節 |
| 失敗時的損失 | 前期投入大,到能執行第一個工作才知道可不可行 | 可分段驗證,每段都有用 |

## 6. 以後的 KMS(螢幕輸出)

**可以有。** Pi 5 的 GPU(V3D)和顯示輸出(HVS、PixelValve、HDMI)是兩個獨立硬體,在 Mesa 眼中也是兩個裝置,所以 KMS 可以晚一點做,不影響先完成 V3D。Mesa 的 `kmsro` 會接受任何名稱的 KMS 驅動,再把 V3D 的結果交給它顯示。

| 階段 | 做法 | 能做到 | 不能做到 | 難度 |
|---|---|---|---|---|
| K1 | 在韌體提供的 framebuffer 上做最小的 KMS 裝置:一個輸出、一個固定模式、dumb buffer、PRIME,換頁時複製畫面 | 有機會執行 Wayland 桌面與全螢幕 3D 程式 | 換解析度、熱插拔、雙螢幕;沒有真正的 vblank,可能有撕裂 | 中,約 1,500–2,500 行 |
| K2a | 用 LinuxKPI 移植 Linux 的 `vc4`(支援 VC6) | 完整 KMS | — | 高,需要第 3 節所有缺少的 LinuxKPI 部分 |
| K2b | 原生寫 HVS、PixelValve、HDMI | 完整 KMS | — | 很高,沒有公開文件,只能從 Linux 驅動了解硬體 |

要注意:

- K2 接手後,韌體畫面與 HDMI 音訊都要交接,`bcm2712_hdmi_audio` 必須一起改。出錯時會失去畫面,測試需要序列埠或 SSH。
- 走路線 2 之後再選 K2a 是可行的混合方案,但原生的共享緩衝區 fd 和 LinuxKPI 的 `dma-buf` 是不同實作,中間要寫轉接。設計路線 2 的 PRIME 時應先預留。
- 若目標是盡快有完整 KMS,路線 1 的價值會提高,因為 LinuxKPI 的缺口遲早要補。若先求 3D 能用,再接受 K1 的限制,路線 2 較合適。

## 7. 建議順序(路線 2)

1. **確認使用者端:** 已完成,需要修補 libdrm(第 9 節)。
2. **基本介面:** `/dev/dri/renderD128`、版本、參數、GEM、`mmap`。先用自己的測試程式驗證。**已完成。**
3. **同步與提交:** syncobj、sync file、非同步 `SUBMIT_CL`、binner 記憶體不足。用現有的三角形測試改走新介面。**已完成。**
4. **Mesa 離屏 OpenGL ES:** 建置 Mesa,畫圖並與軟體繪圖比對。**這是能不能繼續的決定點。2026-12-27 在實機通過(第 11 節)。**
5. **TFU、CSD、multisync、CPU 工作:** 啟用 Vulkan。
6. **PRIME 與 K1:** 顯示到螢幕。**程式已完成並在 VM 驗證,實機未測(第 12 節)。**
7. 視需要再決定 K2。

步驟 2、3 可以先用現有模型與 VM 測試,再到實機。

## 8. 還不知道的事

- FreeBSD Ports 的 libdrm 與 Mesa 是否已有相關修補。
- FreeBSD 的 aarch64 Mesa 套件是否包含 `v3d`;若沒有,要自行建置。
- `drm-kmod` 目前的版本、是否含 `v3d` 需要的 shmem GEM 部分,以及能否搭配目前的 CURRENT。
- TFU 的暫存器位址。Mesa 只有名稱,可能要查 Linux 的標頭檔(只取硬體事實)。
- binner 補充記憶體的暫存器目前用 core `0x308`(位址)與 `0x30c`(大小),`0x308` 來自一般知識,2026-12-26 在實機確認有效(4000 個三角形補了 1 次記憶體,畫面正確)。返回位址 `0x118`、`0x11c` 讀到的值也合理。
- 韌體 framebuffer 能否切換顯示位址。若可以,K1 可減少複製與撕裂。`rpi5-kms-test.txz` 的 `fbprobe` 會先讀出韌體的設定(只讀)。

## 9. libdrm 的修補與裝置節點

來源:`libdrm-2.4.134.tar.xz`,437,244 bytes,SHA256 `ac5e74d157830eb8bee44c6a6bf3ad49774ef0dd2a72bdad74a8f20308b52a95`(自行計算;官方沒有提供可比對的雜湊值,也沒有驗證簽章)。

### 未修補時的現況(`xf86drm.c`)

| 函式 | FreeBSD 上的行為 |
|---|---|
| `drmParseSubsystemType()` | 一律回傳 `DRM_BUS_PCI` |
| `get_sysctl_pci_bus_info()` | 節點名稱必須是 `drm/N`,再讀 `hw.dri.N.busid`,格式必須是 `pci:…`。原生的 `dri/renderD128` 一定失敗 |
| `drmParseOFBusInfo()`、`drmParseOFDeviceInfo()` | 沒有實作,回傳 `-EINVAL` |
| `drmNodeIsDRM()`、`drmGetMinorType()`、節點名稱轉換 | 已接受 `dri/cardN` 與 `dri/renderDN`,不必改 |
| ioctl、syncobj、PRIME 的包裝函式 | 直接呼叫 ioctl,不必改 |

不採用「假裝成 PCI 裝置」:`v3dv` 明確要求 `DRM_BUS_PLATFORM`,而且會和真正的 PCI 裝置混淆。

### 核心要提供的資訊

- 節點 `/dev/dri/renderD128`(`make_dev` 名稱 `dri/renderD128`)。號碼被占用時往後找。
- `DRM_IOCTL_VERSION` 的名稱為 `v3d`。
- 以節點號碼減 128 為 N:
  - `hw.dri.N.busid`:`platform:` 加上裝置樹節點的完整路徑
  - `hw.dri.N.compatible`:裝置樹的 `compatible`,以空白分隔

`hw.dri.N` 也是 `drm-kmod` 使用的名稱,同一個 N 不能重複建立。

初期只建立 render node。`v3dv` 允許沒有 primary node,但會多印一行開啟失敗的訊息。KMS(K1)之後由另一個裝置提供 `card0`,避免程式把沒有螢幕輸出的 V3D 當成顯示裝置。

### 錯誤碼

- `drmIoctl()` 遇到 `EINTR` 和 `EAGAIN` 會無限重試,所以等待逾時不能回傳 `EAGAIN`。
- FreeBSD 沒有 `ETIME`,Mesa 在編譯時改用 `ETIMEDOUT`,核心的等待逾時就回傳 `ETIMEDOUT`。
- 會重試的等待必須使用絕對時間,否則每次重試都會重新計時。

### libdrm 要改的地方

修補檔是 `libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch`,約 90 行,只影響 FreeBSD,PCI 裝置維持原本行為:

1. `drmParseSubsystemType()`:讀 `hw.dri.N.busid`,以 `platform:` 開頭時回傳 `DRM_BUS_PLATFORM`,其餘照舊。
2. `drmParseOFBusInfo()`:回傳 `platform:` 之後的路徑。
3. `drmParseOFDeviceInfo()`:把 `hw.dri.N.compatible` 拆成字串陣列。

### 已實作的部分

2026-12-26 在實機(`RPI5-NODEBUG`)全部通過,`busid` 為 `platform:/axi/v3d@2000000`。

- `VERSION`、`GET_CAP`、`GET_PARAM`、`CREATE_BO`、`MMAP_BO`、`GET_BO_OFFSET`、`WAIT_BO`、`GEM_CLOSE`。定義在 `v3d_drm.h`,號碼與欄位位置已在編譯時和 Mesa 26.3.3 的標頭檔比對。
- 其他呼叫回傳 `EINVAL`,和 Linux 相同。
- handle 從 1 開始,關閉後會重複使用。`mmap` 的 offset 就是緩衝區在 GPU 的位址。
- 配置記憶體時不持有驅動的鎖。沒有可用的分頁時最多等 5 秒,之後回傳 `ENOMEM`;等待可以被訊號中斷。
- `UIFCFG` 的暫存器位址(hub `0x4`)來自一般知識,Mesa 內只有名稱。實機讀到 `0x45`,和 Mesa `drm-shim/v3d_noop.c` 列出的值相同,位址正確。

## 10. 工作與同步(步驟 3)

2026-12-26 完成程式,`drmjob` 在軟體模型、VM 與實機(`RPI5-NODEBUG`)全部通過。程式在 `v3d.c`(工作)與 `v3d_sync.c`(fence、syncobj、sync file),測試是 `drmjob.c`。

### 工作

- `SUBMIT_CL` 檢查參數後把工作排入佇列就返回,由核心行程 `v3d` 執行:先 binner,再 renderer。GPU 一次只執行一個工作,binner 與別的工作的 renderer 不會重疊。這比 Linux 慢一些,以後可以改善。
- 同一個檔案的工作照順序。等待中的工作不會擋住其他檔案。每個檔案最多排 256 個,滿了之後提交會等待。
- `in_sync_bcl` 與 `in_sync_rcl` 都在工作開始前等待。
- 緩衝區由工作持有參考,提交後就可以關閉 handle。
- 每個工作結束後都會清快取,所以 `FLUSH_CACHE` 旗標不影響行為,`CACHE_FLUSH` 參數回報 1。
- 執行工作時不持有驅動的鎖,配置緩衝區等請求不會被擋住。

### 同步

- 每個工作有一個 fence,成功、失敗或取消都一定會通知。
- syncobj:建立、刪除、等待、重設、設為完成,以及和 sync file 互轉。沒有 timeline,也不能把 syncobj 本身轉成 fd。
- sync file 可用 `poll`、`kevent`、`SYNC_IOC_MERGE`、`SYNC_IOC_FILE_INFO`。合併後的檔案回報為一個 fence。
- libdrm 2.4.134 的 `drm_syncobj_handle` 比 Mesa 26.3.3 的標頭檔多 8 bytes(`point`),所以 ioctl 號碼不同。驅動兩種都接受。
- `WAIT_BO` 的時間是相對的。被訊號中斷後重試時會重新計時;Mesa 主要用 0 或無限,不受影響。

### 出錯處理

- 工作在 0.5 到 1 秒內沒有進展、總共超過 10 秒、存取錯誤位址,或補不到記憶體時,重設 GPU。sync file 的狀態是負的錯誤碼(`ETIMEDOUT`、`EFAULT`、`ENOMEM`)。
- hub(MMU 錯誤)與 core(工作結束)的中斷由不同的執行緒處理,順序不固定。所以工作結束時要直接讀 hub 的狀態,否則錯誤會漏掉,或算到下一個工作。
- syncobj 的等待不回報工作的錯誤,和 Linux 相同。Mesa 以 `GLOBAL_RESET_COUNTER` 與 `CONTEXT_RESET_COUNTER` 得知重設。
- 關閉檔案時先等工作 1 秒,之後取消還沒開始的(`ECANCELED`)。

## 11. 建置 Mesa 離屏 OpenGL ES 的需求(步驟 4)

2026-12-27 整理。同一天下載並核對 SHA256 後建置完成,結果見本節最後。大小與 SHA256 來自 PyPI 的 JSON、GNU 伺服器的標頭和 Homebrew 的公式資料。

### 範圍

`gallium-drivers=v3d,softpipe`,只要 EGL(surfaceless)與 GLES2,關閉 Vulkan、GBM、GLX、X11、Wayland。`softpipe` 是同一次建置出來的軟體繪圖,用來比對。這樣不需要 LLVM、libclc、SPIRV-Tools、glslang、Rust。

### 已經有的

- Mesa 26.3.3、libdrm 2.4.134 的原始碼與本專案的修補檔。
- Mac:ninja、pkgconf、Python 3.15.3、flex 2.6.4、clang。
- 目標端:`obj/` 的 sysroot 有 libc++、libthr、libexecinfo、libz 與 `zlib.pc`。

### 要下載的

| 檔案 | bytes | 來源 | SHA256 |
|---|---|---|---|
| `meson-1.13.1-py3-none-any.whl` | 1,142,749 | files.pythonhosted.org | `a00d772ab99f1388b360f9641563927261b27856f61d0f34e3efee791967acf7` |
| `mako-1.4.3-py3-none-any.whl` | 80,164 | 同上 | `723296007c870bfd6b3f0c3230dba7198096e5269297ebf5e4eff9e7ffa39d4f` |
| `markupsafe-3.0.4-cp315-cp315-macosx_11_0_arm64.whl` | 12,075 | 同上 | `ae9dcb8fbe244cb82f8a6458b455b927a03685e383d9bacf1ea5ce180b96dc97` |
| `pyyaml-6.0.5-cp315-cp315-macosx_11_0_arm64.whl` | 182,495 | 同上 | `898692e16e960e3fc48a300f4b005b89041eb6381cfbf09a9fdfc8cdbb03daac` |
| `packaging-26.4-py3-none-any.whl` | 140,049 | 同上 | `81383611a09c1bc0b08b76e0fd5829d7c6824c65b27a6aee339da133f4233ea2` |
| `bison-3.8.2.tar.xz` | 2,817,324 | ftp.gnu.org/gnu/bison | `9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2` |

合計 4,374,856 bytes。macOS 的 bison 是 2.3,Mesa 的文法檔用到 `%define parse.error`,需要較新的版本。

不需要:expat(關閉 `xmlconfig` 後只少了 driconf 設定檔)、zstd(改用 zlib)、libpciaccess(只有 Intel 需要)。

### FreeBSD Ports 的情況

`graphics/mesa-dri` 是 26.2.2,aarch64 的驅動清單沒有 `v3d`,`graphics/mesa-devel` 也沒有。所以不能直接裝套件,要自己建置。可以沿用的做法:連結時加 `-Wl,--undefined-version`;libdrm 的 `libsync.h` 在沒有 `ETIME` 時改用 `ETIMEDOUT`;`symbols-check.py` 把 FreeBSD 當成 Linux 處理(只影響測試)。

### 風險

- `v3d` 把貼圖轉換先交給 TFU。我們沒有 TFU,ioctl 會失敗,Mesa 印出 `Failed to submit TFU job` 後改走一般繪圖。結果應該正確,但會有訊息。
- 我們的軟體模型只認得自己測試用的指令,不能執行 Mesa 編出的 shader。VM 只能驗證載入、`softpipe` 與找到裝置;`v3d` 的繪圖要到實機才知道。
- 沒有人在 Ports 用過 `v3d`,可能遇到只有 Linux 測過的程式。

### 建置結果(2026-12-27)

- `sh mesa-rpi5/build.sh 工作目錄` 從 `mesa-rpi5/distfiles/` 重做全部,不需要網路。Mesa 的原始碼沒有修改;libdrm 只用原有的修補檔。
- Meson 1.13.1 在交叉編譯、又用到系統目錄外的函式庫時,會寫出空的 `-Wl,-rpath,`,把下一個參數吃掉。`meson-1.13.1-empty-rpath.patch` 只改工作目錄裡的那一份。
- VM:`softpipe` 的 11 個場景都能畫。接上軟體模型後,EGL 找到裝置,Mesa 回報 `V3D 7.1.10.2`、OpenGL ES 3.0,並提交工作。模型不認得 Mesa 的指令,所以工作失敗;驅動逐一重設,Mesa 沒有當掉。
- **實機(2026-12-27,`RPI5-NODEBUG`):Mesa 用 GPU 畫出全部 11 個場景。** 221 個工作沒有失敗或重設,binner 補了 6 次記憶體。10 個場景和 `softpipe` 相符,`shader` 最多差 1 個色階。1920×1080 貼圖每張 3.18 ms(GPU 時脈未升頻)。
- `texture` 差 1.107%,超過 1% 的限制。推測是方塊邊緣剛好在像素中心,兩邊取捨不同;驗算顯示這種情況可造成 0.27% 到 2.1% 的差異,但還沒有用實機的影像證實。比對程式現在會另外列出不能用邊緣解釋的像素。
- 沒有出現 TFU 失敗的訊息。
- 用新的比對程式重看同一批影像:`texture` 無法用鄰近像素解釋的有 135 個,列出的都在右邊緣那一行(x=487),數目等於方塊高度。`mipmap`、`many` 是同類邊緣,`feedback` 是放大後的斜邊。測試已修正,修正後的結果見下一項。
- **實機(2026-12-27,除錯核心 `RPI5`):修正後 11 個場景全部相符**,連續兩輪,沒有任何無法用邊緣解釋的像素。每輪 233 個工作,沒有失敗、重設或 MMU 錯誤。1920×1080 貼圖每張 3.22 與 3.24 ms。載入和卸載共 21 次(其中 9 次緊接在軟體繪圖之後,1 次在 GPU 畫過之後),沒有卡死,也沒有欠壓。所以下一項的卡死不是每次都會發生;同一天在 `RPI5-NODEBUG` 重跑兩輪,影像比對結果相同,每張 3.27 ms,再載入 22 次也沒有卡死(兩種核心合計 43 次)。接著重做卡死那次的順序:同一次開機先跑三輪 `rpi5-gpu-test`(含故意造成的錯誤與重設),再畫圖、卸載、閒置 400 秒、重新載入並畫圖,也正常。加上下一項,共載入 49 次。
- **四個程式同時用 GPU 畫圖**(`test.sh four`,五輪,`RPI5-NODEBUG`):每個程式的影像都和單獨畫的逐位元相同。451 個工作,binner 補記憶體 126 次,沒有失敗、重設或 MMU 錯誤。
- **未解決:同一天第二次執行時整台 Pi 卡死**,重設沒有用,必須拔電源。`/var/crash` 是空的(有 2.9 GB 的 dump 裝置)。`/var/log/messages` 裡第一次執行正常結束(`detached`)之後,到重開機之間沒有任何核心訊息,連 `v3d.ko` 載入時的第一行都沒有。所以不是單純的網路中斷,也不像一般的 panic;停住的位置在軟體繪圖結束之後、驅動訊息寫進 SD 卡之前(`sync`、`kldload`,或載入最初的幾步)。原因還不明。VM 中載入和卸載 324 次、四個程式同時繪圖並失敗重設 15 輪,都沒有重現;模型沒有韌體的時脈呼叫,也不能代表真實硬體。`test.sh` 改成分步執行,每一步先寫進 `gles-log/log` 並顯示在主控台;`cycle` 只反覆載入和卸載。
- 判讀時間要小心:拔電源後 RTC 會重來,開機時用檔案系統最後的時間,`<<BOOT>>` 的時間因此接近當機的時間,不是真正的開機時間。

## 12. 共享緩衝區與 K1 顯示裝置(步驟 6)

狀態:2026-12-27 完成程式,在 VM 驗證,**修正版同日在實機全部通過**(1920×1080,GPU 畫的方塊每秒 60 張,0 個錯誤像素,複製一張 5.1 ms)。預設關閉。

第一版在實機兩次都停在 `kmstest`。原因:Pi 的 console 把 framebuffer 對應成 Device 記憶體,`rpi_kms` 在程式關閉裝置時對它做 `memset()`,`dc zva` 造成對齊例外,核心 panic。QEMU 的 TCG 不檢查這種存取,`efifb` 又是 write-combining,所以原先的 VM 測試沒有發現。改用 HVF(真實 CPU)並強制 Device 對應後重現(`panic: Misaligned access from kernel space!`,`kms_client_dtor` → `memset`),修正版(自己的 write-combining 對應)通過。以後這類驅動要另外用 HVF 測試。

### 共享緩衝區(`v3d_dmabuf.c`)

- 描述子對應 Linux 的 `dma-buf`,編譯在 `v3d.ko` 裡,`rpi_kms.ko` 也用同一份。
- `v3d` 新增 `PRIME_HANDLE_TO_FD`、`PRIME_FD_TO_HANDLE`,並回報支援 PRIME。同一個檔案重複匯入同一塊記憶體,會得到相同的 handle(Mesa 需要)。
- 描述子支援 `lseek`(取得大小)、`mmap`、`fstat`、`poll`、`kevent`,以及 `DMA_BUF_IOCTL_SYNC`、`EXPORT_SYNC_FILE`、`IMPORT_SYNC_FILE`。
- 每塊共享記憶體記住最後一個 GPU 工作的 fence。GPU 一次只跑一個工作並照提交順序,所以工作之間不必另外等候;以後若加入第二個佇列(TFU、CSD),就必須等候這個 fence。
- 記憶體用量只算在配置它的檔案上。配置者關閉後,其他人仍持有的記憶體不再計入限額。
- 只要有描述子開著,`v3d.ko` 就不能卸載。

### 顯示裝置(`rpi_kms.c`)

- `/dev/dri/card1`,只有 root 可用。一個 CRTC、一個 encoder、一個 HDMI-A connector、一個 primary plane、一個固定模式,32 位元格式。
- **不碰顯示硬體的暫存器**,只把影像複製到 console 使用的 framebuffer。
- 用 40 位元 DMA 控制器(`bcm2712_dma40.c`)的一個通道複製,來源與目的都不經 cache。每個連續實體區段一個 control block,相鄰的合併到最多 32 KB,只有最後一個產生中斷。少於 64 KB 的局部更新、沒有空的通道、或 `hw.rpi_kms.dma=0` 時由 CPU 複製。DMA 出錯或 200 ms 內沒完成時,同一張影像改由 CPU 重做,之後不再使用 DMA,直到模組重新載入。
- 實機結果(2026-12-27,`RPI5-NODEBUG`,1920×1080,每秒 60 張,關、開各兩次):CPU 用量從 32%、34%(一顆核心為 100%)降到 4%、5%;複製一張的時間相同,約 5.1 ms,所以好處是省 CPU,不是更快。像素正確,DMA 錯誤 0 次。出錯、卡住、中斷遺失與延遲時退回 CPU 的路徑只在 VM 用暫存器模型測過。
- 核心行程以模擬的 60 Hz 執行:等該影像的 GPU 工作完成,複製,再送出換頁事件。與螢幕真正的更新無關,所以可能撕裂。
- 使用期間 console 停止繪圖(`FB_FLAG_NOWRITE`),程式結束或被終止後,console 會重畫全部文字。期間若核心 panic 或進入 DDB,`vt(4)` 會呼叫 `fb_info->enter`,`rpi_kms` 就把螢幕交還給 console,不使用鎖也不睡眠;若 DMA 還在複製,先等 20 ms。DDB 以 `c` 繼續後,程式的影像在約 1 秒內重畫。限制:若 panic 剛好打斷 `vt(4)` 的繪圖或終端機切換,`vt(4)` 會略過輸出,文字可能仍不出現。`efifb` 原本沒有 `vd_postswitch`,已補上;Pi 5 用的是 `fb`,本來就有。
- 不支援:atomic、硬體游標、overlay、gamma、換解析度、熱插拔。
- 沒有硬體游標,但接受「移除游標」(`handle` 為 0)。wlroots 的 legacy 路徑每次更新畫面都會移除游標,失敗就放棄整次更新;設定游標影像回 `ENXIO`。
- libdrm 在 FreeBSD 上用編號推算 render node 的名稱,`card1` 會得到不存在的 `renderD129`,wlroots 就無法配置緩衝區。`libdrm-rpi5` 的修補檔改為節點不存在時回傳 NULL,wlroots 便改用 `card1`(Mesa 再從那裡找到 V3D)。
- `kmsgles -w`(`kms-test.sh wl`)依 wlroots 0.20 的順序提出相同的要求:重新開啟裝置、指定 modifier 的緩衝區、以檔案匯入 EGL 與顯示裝置、每次移除游標,並顯示另一個 GPU 使用者剛畫、尚未等待完成的緩衝區。2026-12-27 在 VM 以 `softpipe` 通過;舊的 libdrm 與舊的驅動都會在此失敗。同日在實機以 V3D 通過(`RPI5-NODEBUG`,1920×1080):畫面與用戶端緩衝區(modifier `0x700000000000006`)都是 0 個錯誤像素,601 張、每秒 60 張,沒有新增失敗的工作或 GPU 重設。 不涵蓋 seatd、輸入、CPU 繪圖的用戶端與透明視窗。
- 與 Linux 不同:影像在更換 master 時不會保留。

### 驗證

| 項目 | 結果 |
|---|---|
| 結構與 ioctl 號碼對照 libdrm 2.4.134 的標頭 | 138 個欄位與全部號碼一致 |
| `kmstest`,兩種核心 | 全部通過。讀回 framebuffer 逐像素比對;120 次換頁為每秒 60 次;20 個程式在換頁中被強制終止後 console 都正常還原 |
| 與 `drmjob`(GPU 模型)同時執行、記憶體洩漏、反覆載入卸載 | 通過 |
| 既有的 `drmtest`、`drmjob`、`jobfuzz` | 通過 |
| Mesa + GBM + `softpipe`(`kmsgles`) | 通過,畫面 0 個錯誤像素,貼圖方塊正確 |
| Mesa + GBM + V3D | 只驗證到一半:Mesa 找到兩個裝置、共享緩衝區、提交工作,換頁有等 GPU。模型不能執行 Mesa 的指令,**畫面要到實機才能確認** |

### 重新載入 `v3d.ko` 時整台卡死(已修正,2026-12-27 實機驗證)

- 2026-12-27 發生四次,都是用 GPU 畫過圖、正常卸載之後,再載入 `v3d` 時。沒有畫圖的約 50 次載入都正常;畫過圖後也有幾次正常。
- 第四次每步停 1 秒,經 SSH 收到的最後一行是 `power-up: SMS power`,`SMS reset` 沒有出現。所以停在把 `CLR_POWER_OFF` 寫進 `V3D_SMS_TEE_CS`(從 `0xd` 斷電狀態重新上電)或緊接著的讀取。那次開機後沒有改過 GPU 時脈,所以和時脈呼叫無關。為什麼上電會停住還不知道。
- 剛開機時 SMS 是 `TEE 0x50`(有電、閒置),第一次載入不需要這個動作。
- 已改:卸載時不再用 SMS 斷電,改為 SMS 重設加上電源管理器的重設脈衝(與執行中的 `v3d_reset()` 相同,實機已多次使用),GPU 保持有電、有時脈、閒置。載入時 SMS 若不是閒置就拒絕啟動,要求關掉電源再開。代價是卸載後 GPU 仍有電。
- **實機驗證:連續 70 輪載入、畫圖、卸載,0 個失敗**(20 輪每步停 1 秒,50 輪每步停 50 ms)。舊版在第 2、3 輪就卡死。
- 前三次卡死後按電源鍵(短按)沒反應、機器發燙,必須拔電源;第四次 `watchdogd -t 15` 讓它自己重開成功。
- 核心 log 每 200 ms 才喚醒讀取者;`hw.v3d.step_delay` 可讓每一步停久一點。`test.sh cycle` 反覆載入、畫圖、卸載,預設每步停 1 秒;`idle` 不畫圖。

### GPU 時脈:設定 500 MHz、量到 960 MHz(2026-12-27 查明)

- 實機量測(`dev.rpi_throttle.0.clock.*`,閒置與一顆 CPU 忙碌各 5 次,全部一致):

| | ARM | core | V3D |
|---|---|---|---|
| 閒置 | 1500 MHz | 500 MHz | 500 MHz |
| CPU 忙碌 | 2400 MHz | 910 MHz | 960 MHz |

- `GET_CLOCK_RATE` 是最後一次要求的值,`GET_CLOCK_MEASURED` 才是實際頻率。韌體在 ARM 升頻時(要求中沒有 `skip_turbo`)一併拉高 core 與 V3D;`bcm2835_cpufreq` 不送這個欄位。500/960 是 Pi 5 的正常最低/最高值,不是超頻。
- `powerd` 在總負載超過一顆 CPU 的約 37% 時升頻,重負載結束後約 9 秒才降回。所以測試中常量到 960。
- 影響:吃 GPU 但不太用 CPU 的程式,GPU 可能只跑 500 MHz(未實測)。
- 自動升頻(`hw.v3d.boost`,預設 1,可隨時切換):render node 有工作時向韌體要求最高頻率,停工 1 秒後要求最低頻率;要求失敗時只提醒一次,之後不再升頻,降頻每 60 秒閒置時重試。`dev.v3d.0.clock.measured` 是實際頻率,`boosts` 是升頻次數。升頻期間 CPU 從 2400 降到 1500 MHz 時,GPU 仍維持 960 MHz(實機確認,30 秒內每 0.5 秒取樣)。
- **實機對照(2026-12-27,關/開/關/開,CPU 全程 1500 MHz、負載 3–5%):**

| 1920×1080 | 關(500 MHz) | 開(960 MHz) | 倍數 |
|---|---|---|---|
| 長 shader | 50.14、50.27 ms | 26.63、26.33 ms | 1.9 |
| 複製貼圖 ×8 | 12.60、12.57 ms | 7.09、7.09 ms | 1.8 |

  韌體在 CPU 1500 MHz 時接受要求;停工 2 秒後都已回到 500 MHz。結束時溫度:關 48.8、47.2 °C,開 51.6、49.9 °C(每次只畫約 16 秒,不代表長時間)。4471 個工作 0 失敗。
- 對照測試:`test.sh boost`(`mesa-rpi5/gpubench.c`),關/開各兩次,CPU 幾乎閒置。
- 2026-12-26 有一次量到 0,原因未確認;當時的舊版驅動會在卸載時請韌體關掉時脈。

### 要在實機確認的事(已確認:1920×1080、BGR、pitch 7680、複製 5.1 ms;撕裂程度未回報)

- framebuffer 的解析度、顏色順序與記憶體屬性。
- 複製一張影像的時間(`hw.rpi_kms.copy_us`)。來源沒有快取,CPU 讀取較慢;若 1080p 超過 16.7 ms,就達不到每秒 60 張;DMA 只省 CPU、不會更快(見第 12 節),要改為切換顯示位址。
- 撕裂的程度。
