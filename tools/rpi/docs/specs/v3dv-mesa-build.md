# Mesa `v3dv`（Vulkan）Phase 4 建置與相依性稽核

> 日期：2026-12-30。
> 定位：配合 [v3dv-vulkan.md](v3dv-vulkan.md) 的 Phase 4（交叉編譯 `v3dv` 與實機驗證），稽核現行 [build.sh](../../mesa-rpi5/build.sh) 的確切組態、開啟 `-Dvulkan-drivers=broadcom` 所需的工具與相依性，以及 `v3d(4)` 核心功能旗標現況。
> 依據：[build.sh](../../mesa-rpi5/build.sh)、[SHA256SUMS](../../mesa-rpi5/distfiles/SHA256SUMS)、[meson-1.13.1-empty-rpath.patch](../../mesa-rpi5/meson-1.13.1-empty-rpath.patch)、[setup.sh](../../setup.sh)、[v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c)、[v3d_drm.h](../../../../sys/arm64/broadcom/bcm2712/v3d_drm.h)、[v3dv-vulkan.md](v3dv-vulkan.md)。
> **狀態註記**：`mesa-26.3.3.tar.xz` 已位於工作目錄的 `mesa-rpi5/distfiles/`。依實際建置確認，目前的 meson 選項**不需要** `glslang`、`spirv-tools` 或 Python `ply`，僅需套用 [mesa-26.3.3-freebsd-clock-monotonic-raw.patch](../../mesa-rpi5/mesa-26.3.3-freebsd-clock-monotonic-raw.patch)。

---

## 1. 現行 `mesa-rpi5/build.sh` 組態稽核

### 1.1 版本與 distfiles（[SHA256SUMS](../../mesa-rpi5/distfiles/SHA256SUMS)）

| 類別 | 套件 / 檔案 | 版本 | 用途 |
|---|---|---|---|
| 核心原始碼 | `mesa` | `26.3.3` | 交叉編譯 GLES / OpenGL / GBM / V3D Gallium |
| 核心原始碼 | `libdrm` | `2.4.134` | 套用 [libdrm-2.4.134-freebsd-platform.patch](../../libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch) |
| Host 工具原始碼 | `bison` | `3.8.2` | 由 `build.sh` 現場編譯至 `$W/bison`（`--disable-nls --disable-dependency-tracking`） |
| Python wheels | `meson` | `1.13.1` | 裝入 `$W/venv` 並套用 [meson-1.13.1-empty-rpath.patch](../../mesa-rpi5/meson-1.13.1-empty-rpath.patch) |
| Python wheels | `mako` | `1.4.3` | `py3-none-any` |
| Python wheels | `markupsafe` | `3.0.4` | `cp315-cp315-macosx_11_0_arm64` |
| Python wheels | `packaging` | `26.4` | `py3-none-any` |
| Python wheels | `pyyaml` | `6.0.5` | `cp315-cp315-macosx_11_0_arm64` |
| Host 腳本 | [wayland-scanner.py](../../mesa-rpi5/wayland-scanner.py) | repo 內建 | 包成 `$W/venv/bin/wayland-scanner`（`python3 -I`） |
| Target `.pkg`（僅供連結） | `wayland` | `1.26.0_1` | 解壓 `/usr/local/*` 至 `$W/wayland` |
| Target `.pkg`（僅供連結） | `wayland-protocols` | `1.49` | 提供 `wayland-protocols.pc` 與 xdg XML |
| Target `.pkg`（僅供連結） | `libffi` | `3.8.2` | 供 `wayland-client` 連結與打包 |
| Target `.pkg`（僅供連結） | `libepoll-shim` | `0.0.20240608` | 供 `wayland-client` 連結與打包 |
| Target `.pkg`（僅供連結） | `libglvnd` | `1.7.0` | 第二次建置 `mesa-glvnd` 產出 `libEGL_mesa.so.0` |

### 1.2 `cross.ini` 交叉編譯設定

[build.sh](../../mesa-rpi5/build.sh) 第 37–62 行以 macOS 上的 Clang + `ld.lld` 交叉編譯 `aarch64-unknown-freebsd16.0`：

- **`[constants]`**：`f = ['--target=aarch64-unknown-freebsd16.0', '--sysroot=$O', '-B$R/tools-xbin', '-mcpu=cortex-a76']`（其中 `$O = $R/obj$SRC/arm64.aarch64/tmp`）。
- **`[binaries]`**：`c = '/usr/bin/clang'`、`cpp = '/usr/bin/clang++'`、`ar` / `nm` / `strip` 指向 `$O/usr/bin/llvm-*`、`c_ld` / `cpp_ld` 指向 `$R/tools-xbin/ld.lld`、`pkg-config = 'pkgconf'`。
- **`[built-in options]`**：
  - `c_args`：`f + ['-Wno-unused-command-line-argument']`
  - `cpp_args`：`f + ['-Wno-unused-command-line-argument', '-stdlib=libc++']`
  - `c_link_args`：`f + ['-Wl,--undefined-version', '-Wl,-z,origin', '-Wl,-rpath,\$ORIGIN/wayland:\$ORIGIN/../wayland:\$ORIGIN/..']`
  - `cpp_link_args`：同上並加 `'-stdlib=libc++'`
- **`[properties]`**：`pkg_config_libdir = ['$W/pc']`、`needs_exe_wrapper = true`。
- **`[host_machine]`**：`system = 'freebsd'`、`cpu_family = 'aarch64'`、`cpu = 'aarch64'`、`endian = 'little'`。

### 1.3 Meson 建置選項

共用參數（`build()` 函式）：`--cross-file "$W/cross.ini" --prefix=/opt/v3d-mesa --libdir=lib --buildtype=release --wrap-mode=nodownload`。

- **`libdrm-2.4.134`**：`-Dauto_features=disabled -Dtests=false -Dudev=false`。
- **`mesa-26.3.3`**（執行兩次：`mesa` 為 `-Dglvnd=disabled`，`mesa-glvnd` 為 `-Dglvnd=enabled`）：

| 選項 | 現行值 | 備註 |
|---|---|---|
| `-Dgallium-drivers` | `v3d,softpipe` | 啟用 V3D 與 softpipe |
| `-Dvulkan-drivers` | ``（空） | **關閉 Vulkan** |
| `-Dplatforms` | `wayland` | 僅 Wayland |
| `-Dlegacy-wayland` | ``（空） | 關閉 |
| `-Degl-native-platform` | `surfaceless` | 離屏測試用 |
| `-Degl` / `-Dgles2` / `-Dgbm` | `enabled` | 開啟 |
| `-Dgles1` | `disabled` | 關閉 |
| `-Dopengl` | `true` | 開啟 |
| `-Dglx` | `disabled` | 關閉 |
| `-Dllvm` | `disabled` | 關閉 |
| `-Dexpat` / `-Dxmlconfig` | `disabled` | 關閉 |
| `-Dzstd` | `disabled` | 關閉 |
| `-Dzlib` / `-Dshader-cache` | `enabled` | 取自 sysroot 的 `zlib.pc` |
| `-Dlibunwind` / `-Dvalgrind` / `-Dlmsensors` | `disabled` | 關閉 |
| `-Ddisplay-info` / `-Dxlib-lease` | `disabled` | 關閉 |
| `-Dspirv-tools` | `disabled` | **關閉 SPIR-V Tools** |
| `-Dbuild-tests` | `false` | 關閉 |
| `-Dvideo-codecs` | ``（空） | 關閉 |
| `-Dallow-kcmp` | `disabled` | 關閉（FreeBSD 無 `kcmp`） |

`mesa-rpi5/build.sh` 最後將產物打包為 `rpi5-gles-test.txz`（離屏）與 `rpi5-kms-test.txz`（GBM/KMS/Wayland + `libglvnd` 用的 `libEGL_mesa.so.0`、`50_mesa.json`），皆不含 Vulkan ICD。

---

## 2. 開啟 `-Dvulkan-drivers=broadcom` 的需求分析

### 2.1 Meson 選項變更（已以 `WITH_VULKAN=1` 實際建置確認）

| 項目 | 設定值 | 說明 |
|---|---|---|
| `-Dvulkan-drivers` | `broadcom` | 啟用 `v3dv`；已獨立成 `WITH_VULKAN=1` 的第三次建置，不影響既有 GLES/KMS 打包流程 |
| `-Dplatforms` | `wayland` | `v3dv` WSI 使用 Wayland，無 X11 |
| `-Dvulkan-layers` | ``（維持空） | 最小化 Phase 4 體積，不需要 validation/overlay layer |
| `-Dspirv-tools` | `disabled` | 已確認目前選項下可完整建置成功，不需要 `spirv-tools` |
| `-Dshader-cache` / `-Dzlib` | `enabled` | 現行已啟用 |
| `-Dallow-kcmp` | `disabled` | 維持關閉 |

### 2.2 Host 端建置工具

| 工具 / Python 套件 | 現行狀態 | `v3dv` 需求結果 |
|---|---|---|
| `meson` `1.13.1`、`mako` `1.4.3`、`markupsafe` `3.0.4`、`packaging` `26.4`、`pyyaml` `6.0.5` | **已具備**（於 `$W/venv`） | 滿足 Mesa Vulkan XML/entrypoint 程式碼生成所需 |
| Python `ply` | **未具備（不需要）** | 已確認目前選項下完整建置成功，不需要 `ply` |
| `glslangValidator` / `spirv-tools`（host binary） | **未具備（不需要）** | 已確認目前選項下完整建置成功，不需要 `glslangValidator` 或 `spirv-tools` |
| `wayland-scanner` | **已具備**（[wayland-scanner.py](../../mesa-rpi5/wayland-scanner.py)） | 供 Wayland WSI 產生 `xdg-shell` / `linux-dmabuf` 等 protocol 程式碼；`WITH_VULKAN=1` 已完整建置成功，足以處理 `v3dv` WSI 所需的 XML |
| `bison` `3.8.2` | **已具備** | 現行已於 `$W/bison` 編譯 |

### 2.3 Target 端標頭檔、函式庫與 `pkg-config`

`build.sh` 的 `cross.ini` 設定 `pkg_config_libdir = ['$W/pc']`，所有外部 `.pc` 皆須手動改寫 `prefix=` 後放入 `$W/pc`。

| 相依項目 | 現行狀態 | 說明 |
|---|---|---|
| `libdrm` `2.4.134` | **已具備**（含 `libdrm.pc` 與 FreeBSD platform 修補） | 已於 2026-12-30 在 Pi 5 實機確認 `v3dv` 可列出並建立裝置、提交工作；尚未逐一確認 [libdrm-2.4.134-freebsd-platform.patch](../../libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch) 已涵蓋 `v3dv` 呼叫的 `drmSyncobj*`、`drmGetDevice2`（`DRM_BUS_PLATFORM`）與 `renderD128` 探測路徑 |
| `zlib` | **已具備**（取自 `$O/usr/libdata/pkgconfig/zlib.pc`） | `shader-cache` 與 `v3dv` 皆會用到 |
| `wayland-client` / `wayland-protocols` / `libepoll-shim` / `libffi` | **已具備** | 供 Wayland WSI 連結；`wayland-protocols` `1.49` 已足夠新 |
| `vulkan-headers` | **未具備** | 編譯期不一定強制（Mesa 內附 Vulkan XML registry 與 `include/vulkan/`），若使用系統 ICD loader 測試才需要 |
| `vulkan-loader`（FreeBSD `aarch64` `.pkg`） | **未具備** | **僅實機執行 `vulkaninfo` / Vulkan 應用程式時需要**；建置 `libvulkan_broadcom.so` 本身不連結 `libvulkan.so` |
| `vulkan-tools`（FreeBSD `aarch64` `.pkg`） | **未具備** | 提供實機驗證用的 `vulkaninfo` |
| `spirv-tools`（target `.pkg` 或原始碼） | **未具備** | 若 Mesa 26.3.3 保持 `-Dspirv-tools=disabled` 則不需加入 |
| `xorgproto` / `libxcb` / `libX11` | **未具備** | 維持 `-Dplatforms=wayland` 則不需要 |

### 2.4 預估 distfiles 與建置影響

- **若 `-Dspirv-tools=disabled` 且僅編譯 `libvulkan_broadcom.so`（不打包 X11/layers/tests）**：
  - distfiles **可能為 0–1 個新增小 wheel**（若需要 `ply`）；實機驗證則另行由 FreeBSD pkg 或離線 `.pkg` 提供 `vulkan-loader` 與 `vulkan-tools`。
  - 建置時間預估增加約數十秒（`v3dv` + `vk_runtime` + `nir` / `spirv` 相關目標，且共用多數 `src/broadcom/compiler` 與 `cle`）。
- **若 `mesa-26.3.3` 強制開啟 `-Dspirv-tools=enabled`**：
  - 需額外交叉編譯 `SPIRV-Tools` 與 `SPIRV-Headers`（或引入 FreeBSD `.pkg`），distfiles 體積與維護成本明顯上升。
- **建議**：在 `build.sh` 新增獨立目標（如第三組 `mesa-vulkan` 或旗標控制）輸出到 `$W/stage-vulkan`，避免破壞現行 `rpi5-gles-test.txz` / `rpi5-kms-test.txz` 的 ABI 與 rpath 結構。

---

## 3. FreeBSD 核心 `v3d(4)` 功能閘門稽核

依據 [v3dv-vulkan.md](v3dv-vulkan.md) 第 2 節，Mesa `src/broadcom/vulkan/v3dv_device.c` 的 `device_has_expected_features()` 會透過 `DRM_IOCTL_V3D_GET_PARAM` 檢查五項必要功能，缺任一項即回傳 `VK_ERROR_INITIALIZATION_FAILED`（`Kernel driver doesn't have required features.`）。

下表為對照 [v3d.c](../../../../sys/arm64/broadcom/bcm2712/v3d.c) 與 [v3d_drm.h](../../../../sys/arm64/broadcom/bcm2712/v3d_drm.h) 的現行實作狀態：

| `v3dv` 欄位 | `v3d_drm.h` 列舉值 | `v3d.c` 回傳邏輯 | 對應 ioctl 分派（`v3d.c`） | 目前狀態 |
|---|---|---|---|---|
| `has_tfu` | `V3D_DRM_PARAM_TFU` (`7`) | `v3d_tfu_enable != 0 ? 1 : 0` | `hw.v3d.tfu=0` 預設回傳 `EOPNOTSUPP`；開啟後呼叫 `v3d_drm_submit_tfu()` | **已實作，驅動預設關閉、新 Pi 5 映像已開啟**（`hw.v3d.tfu`，2026-12-30 於實機驗證輸出與 mipmap） |
| `has_csd` | `V3D_DRM_PARAM_CSD` (`8`) | `v3d_csd_enable != 0 ? 1 : 0` | `hw.v3d.csd=0` 預設回傳 `EOPNOTSUPP`；開啟後呼叫 `v3d_drm_submit_csd()` | **已實作，驅動預設關閉、新 Pi 5 映像已開啟**（`hw.v3d.csd`，`CTLFLAG_RDTUN`；拒絕非零 `coef[0..3]`） |
| `has_cache_flush` | `V3D_DRM_PARAM_CACHE_FLUSH` (`9`) | `arg->value = 1;` | 每個 job 前後皆執行 cache invalidate/clean | **已滿足** |
| `has_multisync` | `V3D_DRM_PARAM_MULTISYNC` (`11`) | `v3d_multisync_enable != 0 ? 1 : 0` | 依 `hw.v3d.multisync` 決定是否解析 `V3D_DRM_SUBMIT_EXTENSION` | **已實作，驅動預設關閉、新 Pi 5 映像已開啟**（`hw.v3d.multisync`，`CTLFLAG_RDTUN`） |
| `has_cpu_queue` | `V3D_DRM_PARAM_CPU_QUEUE` (`12`) | `v3d_cpu_queue_enable != 0 ? 1 : 0` | `hw.v3d.cpu_queue=0` 預設回傳 `EOPNOTSUPP`；開啟後呼叫 `v3d_drm_submit_cpu()` | **計時查詢與間接運算已實作，驅動預設關閉、新 Pi 5 映像已開啟**（`hw.v3d.cpu_queue`，2026-12-30 於實機通過 `drmcpu` 與 `v3dv` 測試）；效能查詢仍不支援 |

其他 `v3dv` 啟動相關能力對照（`v3d.c` 之 `v3d_drm_get_cap()` / `v3d_drm_get_param()` / `v3d_drm_syncobj_convert()`）：

- `V3D_DRM_CAP_TIMESTAMP_MONOTONIC`：`1`（滿足）。
- `V3D_DRM_CAP_SYNCOBJ`：`1`（滿足）；`V3D_DRM_CAP_SYNCOBJ_TIMELINE`：`0`（`v3dv` 會自行模擬，不構成阻斷）。
- `V3D_DRM_PARAM_GLOBAL_RESETS` (`15`) / `V3D_DRM_PARAM_CONTEXT_RESETS` (`16`)：已實作。
- **`syncobj` fd 互轉（已實作）**：`v3d_drm_syncobj_convert()` 已同時支援 `V3D_DRM_SYNCOBJ_SYNC_FILE`（`0x01`）與 `flags == 0` 的 `OPAQUE_FD`（每次匯入皆配置新 handle）。

> 結論：**`hw.v3d.cpu_queue=1` 的計時查詢與間接運算（效能查詢仍回傳 `EOPNOTSUPP`），以及 `hw.v3d.tfu=1` 的輸出與 mipmap，都已於 2026-12-30 在 Pi 5 實機驗證，尚未長時間測試。**

---

## 4. Phase 4 最小化打包與實機驗證清單

1. **前置確認（Mac 端）**
   - 已確認目前選項下完整建置成功，不需要 `spirv-tools`、`glslangValidator` 或 Python `ply`，但需套用 [mesa-26.3.3-freebsd-clock-monotonic-raw.patch](../../mesa-rpi5/mesa-26.3.3-freebsd-clock-monotonic-raw.patch)。
   - 維持 `--wrap-mode=nodownload` 離線可重現建置。
   - 已確認 [wayland-scanner.py](../../mesa-rpi5/wayland-scanner.py) 可處理 `v3dv` WSI 編譯期間產生的 Wayland XML 協定檔案。

2. **建置與產物抽取（僅最小集合）**
   - 以 `WITH_VULKAN=1` 建置獨立 stage（`$W/stage-vulkan`），啟用 `-Dvulkan-drivers=broadcom`，其餘選項對齊現行 `build.sh`。
   - 打包以下最小檔案（維持 `llvm-objcopy --strip-unneeded` 與 `$ORIGIN` rpath 慣例）：
     - `lib/libvulkan_broadcom.so`
     - `share/vulkan/icd.d/broadcom_icd.aarch64.json`（將 `library_path` 指向 `../../../lib/libvulkan_broadcom.so`）
     - `lib/wayland/{libdrm.so.2,libwayland-client.so.0,libepoll-shim.so.0,libffi.so.8}`（對應 RUNPATH `$ORIGIN/wayland:$ORIGIN/../wayland:$ORIGIN/..`）
   - 檢查 `readelf -d libvulkan_broadcom.so` 的 `NEEDED` 清單，確認無 macOS 路徑或未打包相依。

3. **實機驗證指令（Raspberry Pi 5）**
   - 確認 `/boot/loader.conf` 或啟動參數已啟用：
     - `hw.v3d.enable=1`
     - `hw.v3d.render_node=1`
     - `hw.v3d.csd=1`
     - `hw.v3d.multisync=1`
     - `hw.v3d.tfu=1`
     - `hw.v3d.cpu_queue=1`
   - 安裝 `vulkan-loader` 與 `vulkan-tools`（若未內含於系統），執行：

     ```sh
     sysctl hw.v3d.csd hw.v3d.multisync hw.v3d.tfu hw.v3d.cpu_queue
     ls -l /dev/dri/renderD128
     VK_ICD_FILENAMES=/path/to/broadcom_icd.aarch64.json \
       VK_LOADER_DEBUG=error,warn \
       vulkaninfo --summary
     ```

   - 驗收標準：
     - `vulkaninfo --summary` 列出 `V3D 7.1.10`（或實際 GPU revision）的 `PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU`，無 `Kernel driver doesn't have required features.`。
     - 回歸測試既有 Wayland / OpenGL 桌面與 `v3dtest`（[v3dv-vulkan.md](v3dv-vulkan.md) 第 5 節第 8 點：每打開一個 `V3D_DRM_PARAM_*` 功能旗標後，須重測現有 OpenGL/Wayland 桌面）。
