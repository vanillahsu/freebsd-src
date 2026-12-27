# FreeBSD-CURRENT on Raspberry Pi 4 / Compute Module 4

和 Pi 5 用同一份原始碼(見 [RPI5.md](RPI5.md)),但核心設定、開機檔和映像都分開。

**還沒有在實機上開過機。** 目前只做過 QEMU 測試與檔案核對,見最後一節。

## 建置

```sh
./build-kernel.sh RPI4            # 保留除錯檢查,第一次開機用這個
./build-kernel.sh RPI4-NODEBUG    # 平常使用,速度較快
./build-world.sh                  # 和 Pi 5 共用,已經建置過就不用再做
./build-image.sh -B rpi4 -k ~/.ssh/id_ed25519.pub
```

產生 `rpi4.img`。沒有 `-B` 時和以前一樣,做的是 Pi 5 的 `rpi5.img`。

不要同時執行 `build-world.sh` 和 `build-kernel.sh`。

## 支援的板子

| 板子 | 裝置樹 | 說明 |
|---|---|---|
| Pi 4 Model B | `bcm2711-rpi-4-b.dtb` | 建議先在這片上測試 |
| CM4(含 eMMC 版) | `bcm2711-rpi-cm4.dtb` | USB 需要額外設定,見下面 |
| Pi 400、CM4S | `bcm2711-rpi-400.dtb`、`bcm2711-rpi-cm4s.dtb` | 只附開機檔,沒有特別檢查;Pi 400 的 Wi-Fi 晶片不同,映像裡沒有它的韌體 |

開機檔的來源與雜湊見 `boot-rpi4/README.txt`。`u-boot.bin` 是套件原本的檔案,不像 Pi 5 那樣修改過環境變數。

## 第一次開機

1. 接 HDMI 螢幕和 USB 鍵盤。用映像裡的 SSH 公鑰也可以用 `freebsd` 帳號登入。
2. 以 `root` 登入(沒有密碼),先執行 `passwd` 設定密碼。
3. 有線網路會自動用 DHCP。
4. 要用 Wi-Fi 時,以 root 執行,`NAME` 換成網路名稱,輸入密碼後按 Enter:

```sh
wpa_passphrase "NAME" >> /etc/wpa_supplicant.conf
service rpi4_wifi start
```

記錄在 `/var/log/rpi4-wifi.log`。連線中當機的話,下一次開機會跳過 Wi-Fi。

除錯序列埠是 GPIO 14/15,115200 bps。

## `config.txt`

在 SD 卡的 FAT 分割區,FreeBSD 裡是 `/boot/efi/config.txt`。

- `dtoverlay=disable-bt`:把完整的 UART 給主控台使用,所以**沒有藍牙**。
- `hdmi_safe=1`:螢幕全黑時改用這個,畫面會是 640x480。
- `[cm4]` 的 `dtoverlay=dwc2,dr_mode=host`:打開 CM4 的 USB 2.0。網路上有人用這個 overlay 讓 FreeBSD 13 的鍵盤可用,也有人在 15-CURRENT 上抓不到 USB 裝置。不行的話,把這行換成 `otg_mode=1`,會改用另一個控制器(`generic-xhci`),這個也沒有測過。

## 可調項目

`/boot/loader.conf` 裡的 `hw.cywfm.*` 是 Wi-Fi 加速設定,只在 Pi 5 上測過,所以這裡預設關閉。Pi 4 的 Wi-Fi 和 SD 卡共用一條中斷線,請先確認預設值穩定,再一次改一項。

## CM4 的 eMMC

寫入 eMMC 需要 `rpiboot`,而且**會清掉原本的系統**。請先備份。

## 還沒有的功能

- DSI 螢幕、觸控(reTerminal 的內建螢幕不會亮,請用 HDMI)
- 藍牙、相機
- reTerminal 的按鍵、LED、蜂鳴器和感測器

## 測試結果(2026-12-26,只有 QEMU 11.2)

| 測試 | 結果 |
|---|---|
| 一般虛擬機(`virt`)用映像開機,`RPI4` 與 `RPI4-NODEBUG` | 都可以開機登入,設定、SSH 服務、Wi-Fi 服務和開機檔雜湊正確,`vmm` 可載入 |
| `raspi4b` 加 `armstub8-gic.bin` | armstub、PSCI、4 個 CPU 啟動;之後停住,因為 QEMU 沒有模擬它需要的中斷設定 |
| `raspi4b` 不用 armstub,Pi 4 與 CM4 裝置樹 | `RPI4-NODEBUG` 開機到登入畫面;有線網路、GPIO、watchdog、CM4 的 USB 控制器等驅動都載入 |

模擬器的限制:

- U-Boot 在 `raspi4b` 上會停住(QEMU 的韌體不支援打開 USB 電源的要求),所以**韌體 → U-Boot → loader 這一段沒有在 Pi 4 上驗證過**。
- SD 卡要用 `hw.bcm2835.sdhci.pio_mode=1` 才能讀,預設的 DMA 模式會逾時。原因可能在 QEMU,沒有查證。實機若也有 `Controller timeout`,可以先試這個設定。
- QEMU 的 SD 卡接在 `sdhci_bcm0`,實機是 `sdhci_bcm1`(EMMC2),所以實機那條路徑沒測到。
- Wi-Fi、HDMI、USB 裝置、溫度與降頻都沒有測到。
