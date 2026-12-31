# FreeBSD-CURRENT on Raspberry Pi 5(與 Pi 4 / CM4)

這個目錄放驅動以外的東西:建置腳本、映像、測試、說明文件,以及給 libdrm 的修補檔。驅動和核心修改都是這個分支(`rpi5-support`)的一般 commit。

## 從頭開始

在 Apple 晶片的 Mac 上,不需要 root:

```sh
mkdir freebsd-rpi5 && cd freebsd-rpi5
git clone -b rpi5-support https://github.com/vanillahsu/freebsd-src.git src
cd src/tools/rpi
./setup.sh                        # 準備工具,並列出缺少的檔案
./build-world.sh                  # 不要和 build-kernel.sh 同時執行
./build-kernel.sh RPI5
./build-kernel.sh RPI5-NODEBUG
./build-image.sh -A -K RPI5-NODEBUG -k ~/.ssh/id_ed25519.pub
```

寫入 SD 卡、之後的更新和其他選項見 [docs/RPI5.md](docs/RPI5.md)。Pi 4 / CM4 見 [docs/RPI4.md](docs/RPI4.md)。

需要 Xcode 的命令列工具、Python 3,以及 `ld.lld`(Homebrew 的 `lld` 或 Rust 附的都可以)。

所有產物都放在原始碼的**上一層目錄**(`obj/`、`tools-xbin/`、記錄檔、`*.img`),可用環境變數 `RPI_WORK` 改到別處,不會弄髒這個 repository。

## 不在 repository 裡的檔案

這些是別人的二進位檔,各有自己的授權,所以不放進來。`setup.sh` 依 `external.sha256` 檢查它們,但不會下載。請放在原始碼的上一層目錄:

| 目錄 | 內容 | 來源 |
|---|---|---|
| `boot-rpi5/` | U-Boot、裝置樹 | [boot-rpi5/README.txt](boot-rpi5/README.txt) |
| `boot-rpi4/` | 同上,Pi 4 / CM4 | [boot-rpi4/README.txt](boot-rpi4/README.txt) |
| `firmware-rpi5-wifi/` | Wi-Fi 晶片韌體(Pi 4 也用這份) | [firmware-rpi5-wifi/README.md](firmware-rpi5-wifi/README.md) |
| `firmware-rpi5-bluetooth/` | 藍牙晶片韌體 | [firmware-rpi5-bluetooth/README.md](firmware-rpi5-bluetooth/README.md) |
| `mesa-rpi5/distfiles/` | Mesa、libdrm、bison 與 Python 套件的原始檔,以及連結用的五個 FreeBSD 套件(`wayland`、`wayland-protocols`、`libffi`、`libepoll-shim`、`libglvnd`) | 各專案的官方發行檔,PyPI,`pkg.freebsd.org`(`FreeBSD:16:aarch64`) |
| `rpi5-test-kernel/rpi5-kms-test.txz` | 編譯好的 Mesa 與 GPU 測試,由 `mesa-rpi5/build.sh` 產生;沒有它也能做映像,只是沒有 OpenGL ES;有登入畫面與桌面的映像(`-P`)一定要有 | 自己編譯 |
| `rpi5-test-kernel/rpi5-vulkan-test.txz` | 編譯好的 Vulkan 驅動(`v3dv`)與測試(`vkgfxtest`、`vkwsi`),以 `WITH_VULKAN=1` 執行 `mesa-rpi5/build.sh` 產生後複製到該目錄;沒有它也能做映像,只是不含 `v3dv` 驅動 | 自己編譯 |

只做 Pi 5 映像時執行 `./setup.sh`;其他情況用 `./setup.sh rpi4` 或 `./setup.sh mesa`。

## 內容

| 路徑 | 用途 |
|---|---|
| `build-world.sh`、`build-kernel.sh`、`build-image.sh` | 編譯使用者空間、核心,產生 SD 卡映像 |
| `board-files.sh` | 映像在 FreeBSD 之外另外加上的檔案,由 `build-image.sh` 讀取 |
| `build-arch.sh` | 確認其他平台的核心仍可編譯 |
| [docs/RPI5.md](docs/RPI5.md)、[docs/RPI4.md](docs/RPI4.md) | 使用說明與實機測試結果 |
| [docs/specs/](docs/specs/README.md) | 設計文件 |
| `rpi5-ab/` | 兩份唯讀系統、資料分割區與線上更新 `rpi5-ab`(`build-image.sh -A`)。用法見 [docs/RPI5.md](docs/RPI5.md),設計見 [docs/specs/ab-update.md](docs/specs/ab-update.md) |
| `rpi5-tryboot/` | 測試韌體的一次性旗標 `tryboot`,見 [docs/specs/ab-update.md](docs/specs/ab-update.md) |
| `rpi5-check.sh` | 在板子上檢查每個驅動 |
| `rpi5-wifi-*`、`rpi5-gpu-boot/` | 映像裡的開機服務,以及 Wi-Fi 測試 |
| `rpi5-stress.sh`、`rpi5-io-test.sh`、`rpi5-nvme-root.sh` | 負載測試、GPIO 等測試、把系統移到 NVMe |
| `rpi5-sd-uhs-test.sh` | 只用一次開機測試 SD 卡高速模式(UHS-I) |
| `rpi5-desktop/` | 開機後的圖形登入畫面(SDDM)與桌面 |
| `mesa-rpi5/`、`libdrm-rpi5/` | 交叉編譯 Mesa、給 libdrm 的修補檔、GPU 測試程式,以及啟動 Wayland 桌面的 `desktop.sh` |
| `rpi5-ab/packages.py`、`packages.list` | 把官方套件放進 A/B 映像:列出、下載、核對(`build-image.sh -A -P`,需要 QEMU) |
| `update-board.sh`、`sign-update.sh` | 在 Mac 上用一個指令更新板子、替更新檔簽章,見 [docs/RPI5.md](docs/RPI5.md) |
| `irqtest/` | `bhyve` 虛擬 GIC 的中斷測試 |
| `rpi5-u-boot-fix/` | 修改 `u-boot.bin` 的內建環境變數,由 `build-image.sh` 呼叫 |
| `rpi5-i2s.dtso`、`imx519.dtso` | I2S 輸出與 IMX519 相機的裝置樹 overlay |

其他測試程式在 `tools/tools/v3dtest` 與 `tools/tools/rp1cam`。

## 更新到新的 FreeBSD

```sh
git fetch https://git.FreeBSD.org/src.git main
git merge FETCH_HEAD
```

用 merge,不用 rebase,已推送的分支才不需要強制推送。之後重新編譯 world 和兩個核心,並在虛擬機開機測試。
