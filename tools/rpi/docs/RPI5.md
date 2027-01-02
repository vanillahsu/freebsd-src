# FreeBSD-CURRENT on Raspberry Pi 5:維護說明

基準:FreeBSD `main` 加上這個分支(`rpi5-support`)的修改,用 `git log --first-parent` 與 `git merge-base HEAD origin/main` 查看。文中的指令都在 `tools/rpi/` 執行,檔案放哪裡見 [README.md](../README.md);路徑開頭的 `src/` 是這個 repository 的根目錄。

## 實機測試結果

2026-12-25,Pi 5 Model B Rev 1.1(16 GB),`RPI5` 核心、預設設定。沒有列出的項目都只經過編譯、閱讀審查,以及 QEMU 加暫存器模型的測試。

| 項目 | 結果 |
|---|---|
| 從 SD 卡開機、HDMI 主控台、USB 鍵盤 | 可用 |
| SD 卡讀取 | 22.4 MB/s(50 MHz、4 位元) |
| 外接 PCIe | 以 Gen 3 x1 列舉出 Hailo-8。驅動(`hailo`,2026-12-28)可載入韌體 4.24.0,讀到晶片型號、版本與溫度(約 39 °C),MSI 中斷正常;重新載入韌體(含軟重設)、卸載再載入驅動也正常(`RPI5-NODEBUG`,各一次)。DMA 可用:測試模型的輸入與輸出共 2,101 張影格逐位元組相同,傳輸中強制結束程式 11 次後都能繼續使用(2026-12-30 發現偶爾會停用卡片,修正後 200 次都能繼續使用,見「執行模型」);影像辨識模型 `resnet_v1_18` 對 4 張答案明確的動物照片全部辨識正確,重複 200 輪結果完全相同。兩個模型交替執行 60 分鐘,同時反覆讀取 400 個檔案:影格全部正確,檔案內容不變,溫度最高約 48 °C,沒有漏掉中斷或強制重設,記憶體沒有持續減少 |
| 板載 Wi-Fi(`cywfm`) | 可連上基地台與 SSH;傳送 50 MB 為 5.5 MB/s(匯流排 25 MHz);5 GHz 調整設定後接收 14.0、傳送 13.1 MB/s,兩個方向各傳 4 GB 內容正確(見「傳輸速度」);`ssh` 雙向連續傳輸 60 分鐘通過(見「`ssh` 接收很慢」) |
| 板載藍牙(`rpibt`) | 韌體可載入,BLE 掃描 20 筆結果、12 個不同位址;一般搜尋 13 秒找到手機(預設的 6 秒三次都沒找到);連線與配對未測 |
| GPU 啟動測試(`v3d`) | V3D 7.1.10 可啟動,自我測試 6 次全部通過(MMU、hub 中斷、重設與恢復);GPU 核心執行運算小程式並讀寫記憶體,3 輪共 9 個工作全部正確;繪圖部分以顏色填滿影像,3 輪共 9 張全部正確;用 shader 畫三角形,3 輪共 30 張全部正確。給程式用的 `/dev/v3d0` 通過全部測試(隔離、逾時、14 次 MMU 錯誤與 15 次重設後仍正常) |
| HDMI 音訊(`bcm2712_hdmi_audio`) | 修正時脈檢查後(韌體回報 HDMI 時脈頻率為 0,改用量測值 648 MHz),HDMI1 建立 `pcm0`;接 1080p60 螢幕,由 PLL 算出 148.5 MHz。HDMI0 沒接螢幕,不建立裝置。播放 440 Hz 單音沒有確認到聲音(當時記為聲音乾淨,使用者後來表示沒有仔細聽,**不算通過**;2027-01-01 才確認有聲音,見「HDMI 音訊」),N/CTS 6144/148500,underrun 與 DMA 錯誤都是 0 |
| CPU 頻率、溫度、風扇、供電 | 4 核心滿載 90 秒時風扇變快;測試後為 56 °C、第 2 級、5010 rpm,CPU 實測 2400 MHz,開機以來沒有欠壓或降頻 |
| PMIC 感測器(`rpi_pmic`) | 可用:5 V 輸入 5126 mV、核心 749 mV/616 mA、量測到的各路合計約 2.5 W。這片板子的韌體不支援二進位查詢 `0x0003009f`,由文字查詢 `pmic_read_adc` 取得,所以沒有溫度 |
| 電源鍵(`gpiokeys`) | `hw.gpiokeys.poweroff=1` 時短按可正常關機,再按可開機,檔案系統正常卸載 |
| RTC(`rpi_rtc`) | 關機期間(未拔電源)時間正確;`wakealarm` 設定後關機,核心在鬧鐘時間後約 30 秒啟動 |
| watchdog(`bcmwd`) | `watchdog -t 20` 不餵食後板子重新開機,檔案系統乾淨(先改為唯讀);重設所花的秒數沒有記錄 |
| bhyve 虛擬機(`vgic_v2`) | 可用:小型 FreeBSD 虛擬機以 1 個和 4 個 vCPU 開機、讀磁碟、關機,`vmm` 可正常載入與卸載;專門的中斷測試全部通過(核心 `kernel.vmm`,2026-12-25 22:47 編譯)。2026-12-30 以 desktop-12(`RPI5-NODEBUG`)執行一般的完整 FreeBSD 虛擬機(4 個 vCPU、1 GB 記憶體)60 分鐘通過:虛擬機內的磁碟、CPU 與網路檢查 89 輪都正確,和 Pi 之間雙向傳 64 MB 的檔案 89 次,內容都相同,最後正常關機。網路只測 Pi 與虛擬機之間(`tap`);連到外部網路、同時執行多台、更長的時間未測 |
| GPIO、PWM、ADC、亂數 | 驅動已載入,多數功能未逐一測試 |
| 有線網路 | 驅動已載入,未接線測試 |
| 新映像 `rpi5.img`(2026-12-26) | `RPI5` 與 `RPI5-NODEBUG` 兩個核心都能開機,`rpi5-check.sh -t` 沒有 FAIL;開機後自動連上 Wi-Fi;HDMI 音訊能播放,但沒有確認到聲音(`RPI5`);映像內建的 `bhyve` 通過 3 輪測試(`RPI5-NODEBUG`,1 和 4 個 vCPU) |
| 新映像 `rpi5.img`(2026-12-27) | 兩個核心都能開機,`rpi5-check.sh -t` 沒有 FAIL,Wi-Fi 可連線,GPU 與螢幕輸出測試 0 個失敗。以下在 `RPI5-NODEBUG` 測得:GPU 畫的方塊 1200 張、每秒 60 張,複製一張 1920×1080 影像 5.1 ms;自動升頻(ARM 1500 MHz)使 shader 從 50.1 降到 26.2 ms、copy 從 12.4 降到 7.1 ms,約高 3 °C;載入、畫圖、卸載 5 輪正常;HDMI 音訊能播放,但沒有確認到聲音;`bhyve` 3 輪通過(1 和 4 個 vCPU);Wi-Fi 上 1000 個 ping 掉 5 個 |
| GPU 長時間滿載(`rpi5-gpu-temp.sh`,2026-12-27) | `RPI5-NODEBUG`,約 30 分鐘,0 個失敗,沒有降頻或欠壓。只有 GPU 滿載 16 分鐘:最高 57.6 °C,風扇第 1 級;GPU 加 4 顆 CPU 滿載 10 分鐘:最高 75.6 °C,風扇第 4 級約 9500 rpm,之後穩定在 71 到 74 °C;停止後 3 分鐘降到約 49 °C。GPU 全程 960 MHz,繪圖速度不變。室溫與外殼未記錄 |
| 用 DMA 複製影像(`hw.rpi_kms.dma`,2026-12-27) | `RPI5-NODEBUG`,1920×1080、每秒 60 張:CPU 用量從約 33% 降到約 5%(一顆核心為 100%),複製一張仍是 5.1 ms,像素正確,DMA 錯誤 0 次;同時播放 HDMI 音訊時畫面順暢(聲音沒有確認);載入、畫圖、卸載 10 輪正常。`rpi5.img`(2026-12-27)還沒有這個功能 |
| A/B 系統與更新(2026-12-28) | 第一次開機、更新、退回、試用中當住或斷電、安裝中斷電都正確;有桌面套件的版本桌面正常;從 Mac 用一個指令更新成功。之後的更新檔都由板子檢查簽章後才安裝。詳細見 [specs/ab-update.md](specs/ab-update.md) |
| 登入畫面與桌面(`rpi5-desktop`,2026-12-28) | `RPI5-NODEBUG`,1920×1080,A/B 系統。登入畫面由 GPU 繪圖(`gles2`),開機後自己出現;登入後 `wlgl` 的方塊順暢,從選單選 Exit 回到登入畫面,切換正常。GPU 沒有失敗的工作或重置。當時沒有測的 CPU 繪製、失敗處理與多個帳號,已在 desktop-13 測過(見該列) |
| Wayland 桌面(`desktop.sh`,2026-12-27) | `RPI5-NODEBUG`(`kernel.dma`),1920×1080,官方套件加上我們的 Mesa 與 libdrm。`cage` 由 V3D 7.1.10.2 繪圖,沒有錯誤訊息;終端機、鍵盤與滑鼠正常。`labwc` 視窗操作順暢。兩者結束後文字畫面都恢復。`labwc` 以一般使用者 `freebsd` 執行也正常,結束後文字畫面恢復 |
| Wayland 視窗裡的 OpenGL ES(`gpu-run wlgles`,2026-12-27) | `RPI5-NODEBUG`(`kernel.dma`),`labwc`,一般使用者。V3D 7.1.10.2 在 800×600 視窗、1920×1080 全螢幕與 10-bit 顏色都是每秒 60 張,最長間隔 18 ms,像素檢查全部通過,GPU 沒有失敗的工作或重置。執行中改變視窗大小見下一列 |
| 桌面版 OpenGL(`gpu-run wlgl`,2026-12-27) | 同上,經由官方套件 `libglvnd` 1.7.0。V3D 7.1.10.2 回報 OpenGL 3.1,包含固定管線與 `glBegin`:800×600 視窗、1920×1080 全螢幕與 10-bit 顏色都是每秒 60 張(第一次執行有一次停頓 332 ms,原因不明,重測時沒有再出現),像素檢查全部通過,GPU 沒有失敗的工作或重置。30 秒內改變視窗大小 250 次,仍是每秒 60 張,最長間隔 18 ms |
| 桌面程式自動用 GPU(不加 `gpu-run`,2026-12-27) | `RPI5-NODEBUG`(`kernel.dma`),`labwc` 0.20.3,一般使用者。`wlgl`(OpenGL 3.1)與 `wlgles`(OpenGL ES 3.0)都由 V3D 7.1.10.2 繪圖,像素檢查全部通過,每秒 59 到 60 張;從 `labwc` 選單開的終端機也一樣。第一次執行 `wlgl` 有一次停頓 179 ms,後兩次最長間隔 17 ms;先前第一次執行也停頓過,原因不明。只用自己的測試程式測過,還沒有測實際的應用程式 |
| A/B 更新 desktop-8(`ba223d50021`,2026-12-30) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統。Hailo-8 重新載入韌體 4.24.0 正常,約 42 °C;GPU 的 `computetest`、`rendertest`、`triangletest` 各一輪全部通過,沒有失敗的工作、重設或 MMU 錯誤;Wi-Fi 的 `link_rate` 讀到 `866`;閒置降頻輪詢可運作,但延遲變長,不建議開啟(見「傳輸速度」) |
| A/B 更新 desktop-9(`12855c98d2e`,2026-12-30) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統。預設設定下 GPU 沒有失敗的工作、重設或 MMU 錯誤。開啟 `hw.v3d.csd` 與 `hw.v3d.multisync` 後,`drmcsd`、`drmjob`、`drmtest` 各一輪全部通過;同樣的設定接著使用桌面數分鐘,GPU 多完成 1,483 個工作,沒有新的錯誤或重設。還沒有長時間測試 |
| A/B 更新 desktop-11(`ad05ec80608`,2026-12-30) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統。開啟 `hw.v3d.csd`、`hw.v3d.multisync`、`hw.v3d.tfu` 與 `hw.v3d.cpu_queue` 後:TFU 複製圖片逐點正確(最大 1920×1080);OpenGL ES 產生的 mipmap 與計算值最多差 2,1024×512 由 10 個工作減為 1 個;Vulkan 1.3(Mesa `v3dv`,V3D 7.1.10.2)的填滿、複製與清除、經 TFU 上傳圖片後讀回、運算著色器都正確。這些測試沒有失敗的工作、重設或 MMU 錯誤;`drmtfu`、`drmcsd`、`drmjob`、`drmtest` 也全部通過。同樣的設定接著使用桌面,GPU 多完成 1,103 個工作,沒有新的錯誤或重設。還沒有測 Vulkan 的繪圖與視窗顯示,也沒有長時間測試 |
| A/B 更新 desktop-12(`5388ddd067d`,2026-12-30) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統。四個 GPU 設定都開啟後,Vulkan 的間接運算(5 種大小,含數量為 0,以及連續 200 次不同大小)結果都正確,和直接運算一致;計時查詢的三種複製方式(等待、可用狀態、部分結果)都正確。這些測試與重跑的 TFU、mipmap、`v3dv` 基本測試共 320 個工作,沒有失敗、重設或 MMU 錯誤。`drmcpu` 在設定全關與全開時都通過,`drmtfu`、`drmcsd`、`drmjob`、`drmtest` 也全部通過。Vulkan 的繪圖、視窗顯示與長時間測試見下面兩列 |
| Vulkan 清除畫面與視窗顯示(desktop-12,測試程式 `10a1acf5a6f`,2026-12-30) | `RPI5-NODEBUG`,四個 GPU 設定都開啟,經 Vulkan loader 載入 Mesa `v3dv`。`vkgfxtest`:以 render pass 清除 256×256 圖片後讀回,3 次的每個像素都正確。`vkwsi`:在 labwc 桌面開 320×240 視窗,600 張在 10.00 秒內全部送出(每秒 60 張),另外 5 次各 60 張也都送出。沒有失敗的工作、重設或 MMU 錯誤。視窗顏色於 2026-12-31 在 desktop-13 以目視確認正常 |
| Vulkan 長時間執行(desktop-12,2026-12-30) | `RPI5-NODEBUG`,四個 GPU 設定都開啟,60 分鐘通過。兩組程式同時反覆執行:一組是間接運算與計時查詢、基本測試、三角形繪圖(含頂點與片段著色器)和清除畫面,共 897 輪;另一組是 TFU 複製、OpenGL ES 的 mipmap 和三角形繪圖,共 882 輪。約 82 萬個 GPU 工作,沒有失敗、重設或 MMU 錯誤,每輪的輸出都正確。速度沒有變慢,可用記憶體沒有持續減少,溫度最高 59.1 °C,沒有降頻或欠壓。3D 遊戲等大型程式與更長的時間未測 |
| A/B 更新 desktop-13(`29cbd512552`,2026-12-31) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統。開機後的設定符合預期:`hw.cywfm.fw_ack_ratio` 為 0、`tx_ack_merge` 為 1、`join_fw_wait_ms` 為 1000,`wlan0` 的 `scanvalid` 為 10,四個 GPU 設定都是 1。Wi-Fi 以 `ssh` 連續傳輸 60 分鐘通過(見「`ssh` 接收很慢」)。登入畫面以 GPU 繪圖,開機後自己出現,密碼錯誤時不能登入,登出後可以再登入,GPU 沒有失敗的工作、重設或 MMU 錯誤。第二個帳號可以登入;改用 CPU 繪製也正常。以 `pkill -KILL` 結束 `sddm`:第一次後改用 CPU 繪製,第三次後停止並回到文字畫面。把失敗次數設為 2 後重新開機,會停在文字畫面。後兩項是模擬的失敗,沒有測過真的當機 |
| A/B 更新 desktop-14(`14be93748e7`,2026-12-31) | `RPI5-NODEBUG`,含上游 `03851035eaa` 的合併。更新後自動確認並成為預設系統,四個 GPU 設定都是 1。RP1 的 SRAM 可以對映:`shmem@ff00` 出現在 `devinfo -v`(還沒有驅動使用它)。映像內的 Vulkan 驅動不必另外指定路徑:`vkgfxtest` 選到 V3D 7.1.10.2,全部通過,`vkwsi` 視窗顏色正常,核心訊息沒有 GPU 錯誤。Hailo 以 `kill -9` 結束程式 200 次都能繼續使用(見「執行模型」)。Wi-Fi 連續加入 40 次都連上(見「Wi-Fi」)。相機預覽正常 |
| A/B 更新 desktop-15(`45717d6b0f0`,2026-12-31) | `RPI5-NODEBUG`。更新後自動確認並成為預設系統,登入畫面與桌面正常。Wi-Fi 啟動時不再設定 `net.route.algo.inet6.algo=radix6`。以除錯核心 `RPI5` 測試移除 Wi-Fi 介面:持續傳送 IPv6 時移除 `wlan0` 10 次(FIB 0 與 1 各 5 次),再於傳送中直接卸載 `cywfm` 1 次,都沒有 panic 或鎖定順序警告,每次都重新連上。沒有修正的 desktop-14 只在 QEMU 重現過 panic,而且只有除錯核心會 panic,沒有在實機試過。載入 `bcm2712_iommu`(只讀取,IOMMU 仍關閉)後,三個 `pt_pa` 為 `0x3dc89000`、`0x3dc8a000`、`0x3dc8b000`,都低於 4 GiB |
| A/B 更新 desktop-16(`7e22ec529c9`,2027-01-01) | `RPI5-NODEBUG`,含換頁、切換解析度與硬體游標(都預設關閉)。更新後自動確認並成為預設系統,登入畫面與桌面正常,Wi-Fi 開機後有連上。以映像內建的 `rpi_kms` 開啟 `hw.rpi_kms.vblank` 與 `hw.rpi_kms.cursor` 後使用桌面:換頁 489 次、游標改動 375 次,換頁、游標、DMA 的錯誤都是 0,目視正常。HDMI 音訊起初沒有聲音,之後以數聲音的方式確認有聲音,見「HDMI 音訊」;切換解析度時的音訊還沒有確認 |
| HEVC 解碼器與 IOMMU 驅動(`rpi_hevc`、`bcm2712_iommu`,2026-12-30) | `RPI5-NODEBUG`,只測載入、讀取與卸載,**還不能解碼影片**。`rpi_hevc` 預設停用;設 `hw.rpi_hevc.enable=1` 後狀態為 `ready`,韌體回報時脈約 910 MHz,`/dev/hevc0` 出現;兩種設定都能正常卸載。設 `hw.bcm2712_iommu.enable=1` 後讀取三個 IOMMU 的暫存器沒有當機:`CTRL` 都是 0(關閉),`ADDR_CAP` 都是 `0xfff`。沒有寫入 IOMMU,也沒有讀取解碼器與快取控制器的暫存器 |

## 建置

在 macOS 上,於 `tools/rpi/` 執行;第一次請先執行 `./setup.sh`:

```sh
./build-kernel.sh RPI5            # 保留除錯檢查,找驅動的問題時用
./build-kernel.sh RPI5-NODEBUG    # 平常使用,速度較快
```

`RPI5` 是 GENERIC 加上電源鍵(`gpiokeys`)、SPI 的使用者介面(`spigen`)、HDMI 音訊與相機的驅動。GPU 的驅動 `v3d` 是模組,不會自動載入。

腳本會略過 `iwlwifi` 與 `rtw89` 兩個 PCIe 無線網卡模組,因為 Xcode 的 clang 還不支援它們用到的語法。要編譯它們,請在 FreeBSD 上建置。

## 製作 SD 卡映像

不需要 root,也不需要另一台 FreeBSD。平常使用的是 **A/B 映像**:卡上有兩份唯讀的系統,更新時寫到沒在用的那份,新版有問題就自動回到舊版,設定和資料不受影響。

```sh
./build-kernel.sh RPI5
./build-kernel.sh RPI5-NODEBUG
./build-world.sh                  # 使用者空間,約 10 分鐘,之後會快很多
./build-image.sh -A -K RPI5-NODEBUG -k ~/.ssh/id_ed25519.pub
```

產生的檔案在原始碼的上一層目錄:

| 檔案 | 用途 |
|---|---|
| `rpi5-ab.img` | 寫入新的 SD 卡 |
| `rpi5-ab-update.tar` | 更新已經在用 A/B 系統的板子,見「更新」 |

| 選項 | 作用 |
|---|---|
| `-k 公鑰` | 建立使用者 `freebsd` 並啟用 SSH。沒有它就不能從網路登入,也不能用 `update-board.sh` 更新 |
| `-K RPI5-NODEBUG` | 預設用沒有除錯檢查的核心,速度較快。兩個核心都會裝進去 |
| `-S 公鑰` | 系統只接受用這把金鑰簽過的更新檔,見「簽章」 |
| `-P 目錄` | 加入登入畫面與 Wayland 桌面的官方套件,見「登入畫面與桌面」 |

(Pi 4 與 CM4 用 `./build-image.sh -B rpi4`,見 [RPI4.md](RPI4.md)。不加 `-A` 的映像見「只有一份系統的映像」。)

在 Pi 5 上開機需要 `boot-rpi5/` 裡的檔案,已從 FreeBSD 套件 `u-boot-rpi-arm64` 2026.10_2 與 `rpi-firmware` 1.20260521 取出(來源與雜湊見 `boot-rpi5/README.txt`):

| 檔案 | 用途 |
|---|---|
| `u-boot.bin` | 韌體載入它,它再載入 FreeBSD |
| `bcm2712-rpi-5-b.dtb`、`bcm2712d0-rpi-5-b.dtb` | 裝置樹 |
| `overlays/bcm2712d0.dtbo` | 較新的 D0 板子需要,否則除錯序列埠等設定不正確 |
| `overlays/imx219.dtbo` | Camera Module 2,在設定裡啟用後才會用到 |
| `overlays/imx519.dtbo` | IMX519 相機模組,在設定裡啟用後才會用到(原始檔 `imx519.dtso`) |

缺少這些檔案時腳本會警告,做出來的映像只能在 QEMU 開機。

- **卡的大小:** 沒有套件時至少 8 GB,有桌面套件時至少 16 GB。
- **登入:** 主控台用 `root`,沒有密碼。第一次登入後請用 `passwd` 設定。
- **SSH:** 使用者是 `freebsd`,沒有密碼,所以只能用金鑰登入,再用 `su` 取得 root。用 `passwd freebsd` 設定密碼後,SSH 也接受密碼,見「登入畫面與桌面」。
- **第一次開機**會把其餘的空間分給第二份系統、swap 和資料。
- 映像不含編譯器與測試程式。需要編譯器時用 `FULL=1 ./build-world.sh` 重建,時間會長很多(未測試)。

寫入 SD 卡(**會清除整張卡**,請先用 `diskutil list` 確認編號,把 `N` 換掉):

```sh
diskutil unmountDisk /dev/diskN
sudo dd if=../../../rpi5-ab.img of=/dev/rdiskN bs=4m
```

映像含有你的帳號名稱與電腦名稱(寫在核心版本字串裡),要給別人之前請留意。

### 停在 `U-Boot>`

除錯用的序列埠沒接線時,雜訊會被 U-Boot 當成「按任意鍵」而停止開機。這在 Pi 5 實機上發生過。`build-image.sh` 因此會改寫映像裡 `u-boot.bin` 的內建環境變數(不改程式碼,見 `rpi5-u-boot-fix/patch-u-boot.py`):

- 開機時不再等待按鍵,U-Boot 與 FreeBSD loader 也不讀任何輸入,所以**無法從序列埠操作 U-Boot 或 loader 選單**。
- 要換核心,見「可調項目」。
- 只有一份系統的映像找不到系統時,畫面會顯示 `SD check` 與 SD 卡的偵測結果。A/B 系統則會重開,試用中的新版就這樣回到舊版。

## 更新

更新的是整個系統:韌體檔案、U-Boot、核心、FreeBSD 的程式、套件和我們加的檔案。更新過程中隨時斷電,正在用的系統都不受影響。設計與測試結果見 [specs/ab-update.md](specs/ab-update.md)。

### 從 Mac 用一個指令

先做好新的映像,再執行:

```sh
./update-board.sh freebsd@板子的位址 ../../../rpi5-ab-update.tar
```

更新檔要簽章時加上 `-k ~/.ssh/rpi5-update`。它會依序傳送、核對、安裝、重開,然後等新版自己檢查完,最後說明新版已成為預設,或已退回舊版和原因。

- 安裝前,板子的 `su` 會問 root 的密碼。
- 途中斷線或按了 Ctrl-C,再執行一次同一個指令就會接著做。
- 板子需要約兩倍更新檔大小的空間(沒有套件約 450 MB,有桌面套件約 2 GB)。

### 在板子上操作

也可以自己把更新檔放到板子上,以 root 執行:

| 指令 | 作用 |
|---|---|
| `rpi5-ab install 更新檔` | 核對後寫入沒在用的那份 |
| `rpi5-ab try` | 重開並試用新版一次 |
| `rpi5-ab status` | 兩份系統的版本、預設是哪份、上次更新的結果 |
| `rpi5-ab rollback` | 把另一份改回預設,之後要重開 |
| `rpi5-ab confirm` | 試用中不等自動檢查,直接成為預設 |
| `rpi5-ab hold` | 試用中不要自動決定;重開仍會回到舊版 |

試用時會檢查資料分割區、設定、網路和 `sshd`,約半分鐘都正常才成為預設。5 分鐘內做不到,或當機、斷電、重開,都會回到舊版。試用失敗的版本可以再 `try` 一次。

### 簽章

建議使用。先產生一把專用的金鑰,設定密碼並備份:

```sh
ssh-keygen -t ed25519 -f ~/.ssh/rpi5-update
```

做映像時加上 `-S ~/.ssh/rpi5-update.pub`(公鑰),更新時用 `update-board.sh -k ~/.ssh/rpi5-update`(私鑰)。板子的系統裡有公鑰之後,就會拒絕沒有簽過的更新檔。換金鑰、遺失金鑰時怎麼辦,見 [specs/ab-update.md](specs/ab-update.md) 的「簽章」。

### 設定和資料放在哪裡

系統是唯讀的。可以寫的地方和更新後是否保留:

| 位置 | 更新後 |
|---|---|
| `/home`、`/root`、`/var`、`/data` | 保留 |
| `/etc` 的帳號與密碼、`rc.conf`、`wpa_supplicant.conf`、`hosts`、`sysctl.conf.local`、`fstab.local`、SSH 主機金鑰等 | 保留。改完後 5 分鐘內自動存檔,要立刻存用 `rpi5-etc save` |
| `/etc` 與 `/usr/local/etc` 的其他檔案 | **重開後就還原**,除非把路徑寫進 `/etc/keep.list`,一行一個 |
| `/boot/loader.conf.local` | 保留。要改時見「可調項目」 |
| `/boot/efi/config.user.txt` | 保留。取代 `config.txt` 的使用者部分 |
| `/boot/firmware` | 自己加入的檔案保留,例如 Hailo-8 的韌體;系統附的檔案用新系統的版本,改過也不保留。放不下時,更新會停下來指出是哪個檔案,正在執行的系統不受影響 |

`rpi5-etc status` 會列出保留的檔案。不要直接改 `loader.conf` 和 `config.txt`,否則 `rpi5-ab install` 會停下來說明。`pkg install` 不能用。要增減套件,就改 `rpi5-ab/packages.list`,刪掉套件目錄裡的 `packagesite.pkg`(舊的套件目錄清單),再執行一次 `packages.py fetch`,然後用 `-P` 做新的更新檔,見「登入畫面與桌面」;沒有 `-P` 的更新檔不含任何套件。

## 只有一份系統的映像

不加 `-A` 時產生 `rpi5.img`,系統可以寫入,也能用 `pkg install`,但**只能重寫 SD 卡來更新**,設定和資料會一起消失。需要把根目錄放在 NVMe 時才用它。

- 第一次開機把根目錄擴展到整張卡;卡大於 15 GB 時會自動建立 swap。
- 啟動設定直接寫在 `/boot/loader.conf` 和 `/boot/efi/config.txt`。
- 舊的 `rpi5-update`(不換 SD 卡更新核心)已由 A/B 更新取代,2026-12-28 移除。從這種映像換到 A/B 要重寫一次 SD 卡,請先備份。

## 把根目錄放在 NVMe

**只適用於「只有一份系統的映像」**,A/B 系統還不支援。目前的 U-Boot 不能從 NVMe 開機,所以 SD 卡要留著:它負責開機並保存 `/boot`(loader、核心、模組),其他都放在 NVMe。

1. 在 `/boot/efi/config.txt` 啟用 `dtparam=pciex1`,重新開機,確認 `nvmecontrol devlist` 看得到磁碟。
2. 執行下面的指令。它**會清除整顆 NVMe**,動手前會列出磁碟內容並要求輸入磁碟名稱:

   ```sh
   sh /root/rpi5-nvme-root.sh nda0
   ```

3. 重新開機。根目錄在 NVMe,SD 卡掛載在 `/sdcard`,`/boot` 是指向 `/sdcard/boot` 的連結。

- NVMe 不見或連線失敗時,會自動改用 SD 卡上的系統開機。
- 還原:`sh /root/rpi5-nvme-root.sh -u`,再重新開機。
- 32 GB 以上的磁碟會建立 4 GB swap,之後不再使用 SD 卡上的 swap。
- 為了更新而重寫 SD 卡之後,會從 SD 卡上的系統開機,NVMe 還保留舊的系統。再執行一次這個腳本會清除 NVMe,請先備份。
- **不要**把 `rpi5.img` 直接寫到 NVMe 又同時插著 SD 卡。兩邊的檔案系統同名,會用到哪一個無法預期。

這個腳本在 QEMU 用模擬的 NVMe 測過(複製、開機、拔掉 NVMe、還原),實機尚未測試。

## 開機

驅動只支援裝置樹(FDT)開機,用 ACPI 開機時不會載入。以下取自網路上的報告,沒有人回報過完整跑通「U-Boot 從 NVMe 開機」這一整條路:

- 建議順序:Raspberry Pi 韌體 → U-Boot → FreeBSD loader。
- `config.txt` 需要的設定(映像已經有):`device_tree_address=`(留空)、`framebuffer_depth=32`。使用外接 PCIe/NVMe 時加上 `dtparam=pciex1`。
- 從 NVMe 開機需要 2026 年 11 月 20 日之後的 U-Boot。較舊的版本(包括映像裡的這一版)可以從 SD 開機,再把根目錄放在 NVMe,見上一節。
- 使用 EDK2(UEFI)時,把設定選單改成 Device Tree,或在 `loader.conf` 加上 `kern.cfg.order=fdt`。

### 裝置樹的差別

| 功能 | 主線裝置樹(FreeBSD 內附) | Raspberry Pi 官方版 |
|---|---|---|
| 乙太網路、USB、PCIe、I2C、GPIO、電源鍵 | 有 | 有 |
| 風扇、RTC 節點、ADC、SPI、RP1 UART | 沒有 | 有 |

RTC 讀寫時間在兩者都可用,因為它直接透過韌體。

## 第一次開機建議

1. 接上 UART 除錯序列埠(兩個 HDMI 之間的 3-pin 接頭,115200 8N1)。
2. 可調項目保持映像的預設值。要找驅動的問題時,用有除錯檢查的 `RPI5` 核心。
3. 登入後執行檢查腳本:

   ```sh
   sh /root/rpi5-check.sh -t
   ```

   它會列出每個驅動的 `PASS`、`WARN`、`FAIL`,並把完整報告寫到 `/var/tmp`。它不改任何設定;`-t` 會多做讀取磁碟與 ping 閘道的測試。報告會移除 MAC、IP、序號與網路名稱,但公開之前仍請自己看過一遍。
4. 一次只開啟一個可調項目,每次之後再跑一次檢查腳本。

## 可調項目

寫在 `/boot/loader.conf.local`(只有一份系統的映像也可以用這個檔案,或直接改 `loader.conf`)。標示「執行中」的也能用 `sysctl` 修改;要每次開機都生效,寫進 `/etc/sysctl.conf.local`。

A/B 系統的 `/boot` 是唯讀的,以 root 這樣改:

```sh
mount -uw /
vi /boot/loader.conf.local        # 範例:/usr/local/share/rpi5-ab/loader.conf.sample
mount -ur /
```

- 這個檔案只屬於正在執行的這份系統,`rpi5-ab install` 時會複製到新的那份。改錯而不能開機時不會自動退回,所以一次只改一項,**重開確認正常後才安裝更新**,否則錯誤會一起複製到另一份;救回的方法見「改錯設定而不能開機」。
- **換核心:** 加上 `kernel="kernel.RPI5"`(除錯核心),刪掉這行就回到預設。`/boot/kernel` 是做映像時用 `-K` 選的核心,另一個在 `/boot/kernel.<名稱>`。更新後這行會保留,所以下次做映像時 `-K` 要相同;否則新版找不到這個核心,試用會失敗並回到舊版。
- `nextboot` 要寫入 `/boot`,在 A/B 系統上要先 `mount -uw /`,完成後再 `mount -ur /`。
- 韌體的設定(下文的 `dtparam=`、`dtoverlay=`)寫在 `/boot/efi/config.user.txt`;只有一份系統的映像寫在 `/boot/efi/config.txt`。

| 名稱 | 預設 | 作用 |
|---|---|---|
| `hw.gpiokeys.poweroff` | 0 | 設為 1 時,按電源鍵會關機(執行中)。映像已設為 1 |
| `hw.bcm2712_pcie.1.max_link_speed` | 依裝置樹 | 外接 PCIe 的速度上限(1–3)。3 超出官方規格;連線失敗會自動降速重試 |
| `hw.bcm2712_pcie.1.link_retries` | 2 | 外接 PCIe 連線失敗時,每種速度重試的次數 |
| `hw.bcm2712_pcie.1.dma32` | 0 | 設為 1 才能使用只支援 32 位元 DMA 的 PCIe 卡,見下方說明 |
| `hw.bcm2712_pcie.1.max_payload` | 0 | 設為 256 或 512 可能提升 NVMe 速度,未實測 |
| `hw.bcm2712_pcie.2.vdm_qos` | 1 | 套用裝置樹給 RP1 的記憶體優先權。設為 0 恢復以前的做法 |
| `dev.cgem.0.recover` | 1 | 網路傳送卡死時自動重設(執行中) |
| `dev.cgem.0.rx_moderation_us` | 50 | 接收中斷的延遲合併時間,0 為關閉(執行中) |
| `hw.usb.dwc3.auto_retry` | -1 | -1 表示 Pi 5 上關閉;0 關閉;1 開啟 |
| `hw.rpi_throttle.log` | 1 | 發生欠壓時在主控台顯示訊息 |
| `hw.rpi_throttle.critical_poweroff` | 1 | SoC 連續三次(約 6 秒)達到裝置樹的臨界溫度(110 °C)時關機。設為 0 可關閉 |
| `hw.bcm2712_hdmi_audio.enable` | 0 | 設為 1 啟用 HDMI 音訊,見下方說明。映像已設為 1 |
| `hw.bcm2712_hdmi_audio.N.tmds_rate` | 自動偵測 | HDMI 連線時脈(Hz)。只在驅動無法判斷時才需要 |
| `hw.v3d.enable` | 0 | 載入 `v3d` 時是否啟動 GPU,見下方說明 |
| `hw.v3d.userdev` | 0 | 建立 `/dev/v3d0`,讓 root 的程式送出 GPU 運算工作 |
| `hw.v3d.userdev_mem` | 256 | 所有程式合計可配置的 GPU 記憶體(MB) |
| `hw.v3d.render_node` | 0 | 建立 `/dev/dri/renderD128`,只有 root 可用 |
| `hw.v3d.render_mem` | 0 | render node 合計可配置的記憶體(MB),0 表示系統記憶體的一半 |
| `hw.v3d.csd` | 0 | render node 接受運算工作(`SUBMIT_CSD`)。Vulkan 需要,桌面不需要。映像已設為 1 |
| `hw.v3d.multisync` | 0 | render node 的工作可以等待與通知多個 syncobj。Vulkan 需要,桌面不需要。映像已設為 1 |
| `hw.v3d.tfu` | 0 | render node 接受 TFU 工作(複製與轉換圖片、產生 mipmap)。Vulkan 需要;開啟後桌面的 OpenGL 也會使用。映像已設為 1 |
| `hw.v3d.cpu_queue` | 0 | render node 接受 CPU queue 工作(計時查詢與間接運算,2026-12-30 於實機通過;效能查詢仍回傳 `EOPNOTSUPP`)。映像已設為 1 |
| `hw.v3d.boost` | 1 | GPU 有工作時要求最高時脈(960 MHz),閒置 1 秒後降回。設為 0 則只跟著 CPU 升降 |
| `hw.v3d.step_delay` | 50 | 開關 GPU 時每一步之前停多久(ms) |
| `hw.rpi_kms.enable` | 0 | 載入 `rpi_kms` 時建立顯示裝置 `/dev/dri/card1`,只有 root 可用 |
| `hw.rpi_kms.mem` | 256 | 顯示裝置合計可配置的影像記憶體(MB) |
| `hw.rpi_kms.hotplug` | 0 | 設為 1 時每秒檢查一次螢幕是否還接著,有變化就通知桌面(執行中也可改)。2026-12-31 於實機用一台螢幕通過 |
| `hw.rpi_kms.modeset` | 0 | 設為 1 時桌面可以選 1280×720(螢幕要支援),設為 2 則不看螢幕資訊一律提供。需要 `hw.rpi_kms.vblank=1`,載入前設定。2027-01-01 於實機用一台螢幕通過 |
| `hw.rpi_kms.cursor` | 0 | 設為 1 時提供硬體游標。需要 `hw.rpi_kms.vblank=1`,載入前設定。2027-01-01 於實機用一台螢幕通過 |
| `hw.bcm2712_gpio.aon` | 0 | 啟用常開區 GPIO(活動 LED、SD 電源控制),見下方警告 |
| `hw.sdhci_bcm2712.uhs` | 0 | SD 卡 UHS-I 高速模式:1 最高 SDR50,2 最高 SDR104。必須同時設定 `hw.bcm2712_gpio.aon=1` |
| `dev.rpi_rtc.0.charge_uv` | 依裝置樹(官方版為 0,不充電) | RTC 電池充電電壓(µV)。**只能用於可充電電池**(執行中) |
| `dev.rpi_rtc.0.wakealarm` | 0 | 定時喚醒的 Unix 時間(執行中) |

**`hw.bcm2712_gpio.aon=1` 的風險:** 啟用後核心就能控制 SD 卡電源。SD 驅動會認領電源以防止被關掉,模型測試也證實有效,但第一次啟用時請同時設定 `hw.regulator.disable_unused=0` 作為保險。

**`hw.bcm2712_pcie.1.dma32=1` 的影響:** 需要它的驅動有 `re`、`mps`、`mpr`、`mrsas`、`iwm`、`iwx`,以及透過 LinuxKPI 的驅動;少了它,驅動會在載入時回報無法配置 DMA。NVMe、`igc` 與 RTL8125(`rge`)不需要。打開後 2 GB 以上的記憶體要經過複製,速度會變慢,所以預設關閉。

**`hw.sdhci_bcm2712.uhs` 的風險:** 這會切換 SD 卡的電壓。SDR50 在實機用一張卡測過(2026-12-28):讀取約 47 MB/s(一般模式約 22 MB/s),沒有驅動錯誤,也能回到一般模式。SDR104 還沒有測過,那張卡只提供到 SDR50。在高速模式中被 watchdog 重設後,板子能自己開機(SD 卡閒置時和讀取中各試一次)。每張卡都不同,請先用「測試 SD 卡高速模式」的方法試過,再固定使用。

**SPI:** 在韌體的設定啟用 `dtparam=spi=on` 後,程式可使用 `/dev/spigenX.Y`(X 是匯流排,Y 是 CS;看 `dmesg | grep spigen`)。連接開機 EEPROM 的 SPI10 刻意不開放。

**預期會出現的訊息:** `hw.bcm2712_gpio.aon=0` 時會有一行 `<ACT> failed to map pin`,表示活動 LED 沒有啟用,不是故障。

### 測試 SD 卡高速模式

`rpi5-sd-uhs-test` 只讓**下一次開機**使用高速模式。loader 在核心啟動前就把設定標示為已使用,所以之後不管是重開、當機還是斷電,都會回到原來的模式。A/B 系統和只有一份系統的映像都能用。需要 2026-12-28 之後的核心,較早的核心在高速傳輸出錯一次後就不能再讀寫 SD 卡。

先備份重要的資料,並確定可以親手拔電。以 root 執行:

```sh
rpi5-sd-uhs-test start 1    # 1 是 SDR50;寫入 512 MB 對照資料後重開
rpi5-sd-uhs-test check      # 重開後執行:時脈、速度、內容與錯誤
shutdown -r now                         # 回到原來的模式
rpi5-sd-uhs-test check      # 核對高速模式寫入的內容
```

1 全部正常之後,再用 `start 2`(SDR104)做同樣的四步。結束後用 `clean` 刪除測試檔。

- `check` 執行超過 15 分鐘時,板子會自己重開。
- 重開後 3 分鐘內連不上時,拔掉電源、等 5 秒再接上。當機或 `reboot -n` 時驅動會先替 SD 卡斷電,回到 3.3 V;被 watchdog 重設時做不到,但實機測試兩次都能自己開機。
- 高速模式不能用時,驅動會在開機時退回 3.3 V 的一般模式,`check` 會說明。

測試全部正常之後,要每次開機都使用 SDR50,在 `/boot/loader.conf.local` 加上這三行(改法見「可調項目」)。這是測試時用的同一組設定,更新系統時會帶到新的那份:

```sh
hw.sdhci_bcm2712.uhs="1"
hw.bcm2712_gpio.aon="1"
hw.regulator.disable_unused="0"
```

### 改錯設定而不能開機

U-Boot 和 loader 都不讀鍵盤與序列埠,要把 SD 卡接到電腦處理。以下依程式碼整理,還沒有在實機試過。

- **A/B 系統**(已經更新過至少一次,另一份系統完整):改用另一份系統開機。FAT 分割區 `SELECT` 的 `autoboot.txt` 有兩行 `boot_partition=`,把 2 和 3 互換,其他都不能改。在 Mac 上:

  ```sh
  sed -i '' 'y/23/32/' /Volumes/SELECT/autoboot.txt
  ```

  開機後重新安裝一次更新檔,就會修好壞掉的那份。如果 `update-board.sh` 說板子已經在執行這個版本,就把更新檔複製到板子上,以 root 執行 `rpi5-ab install 更新檔` 和 `rpi5-ab try`。
- **只有一份系統的映像:** 把 `boot-rpi5/u-boot.bin`(原版)複製到 FAT 分割區,就能從 UART 除錯序列埠(115200 8N1)操作 loader 選單;USB 鍵盤在這個階段不能用。修好後請換回映像裡改過的 `u-boot.bin`,否則沒接線時可能又停在 `U-Boot>`。

## 平常使用的建議設定

`/etc/rc.conf`:

```sh
powerd_enable="YES"      # 閒置時降低 CPU 時脈;核心開機時會先升到最高時脈。映像已啟用
watchdogd_enable="YES"   # 核心當住時自動重開機。A/B 系統已啟用
```

- **當機紀錄:** panic 時核心會把紀錄寫到 SD 卡的 swap,重開機後存成 `/var/crash/vmcore.N`。原本若 SD 卡當時正在讀寫,紀錄會遺失;2026-12-27 修正後,在實機上持續寫入 SD 卡時觸發 panic,578 MB 的紀錄完整存下。寫入期間請不要拔電。
- `RPI5-NODEBUG` 發生 panic 時會自動重開機。`RPI5` 會停在除錯器,想改成重開機可設定 `sysctl debug.debugger_on_panic=0`;A/B 系統已經這樣設定。
- 要保留當機紀錄,swap 必須夠大,並設定 `dumpdev="AUTO"`。沒有合適的磁碟時,可用 `dumpon -s 伺服器位址 -c 本機位址 cgem0` 改從網路送出,接收端需執行 `netdumpd`。
- 一張轉接板接兩顆 NVMe 時,中斷數量可能不夠,可設定 `hw.nvme.num_io_queues=2`(見「可調項目」)。
- `ifconfig cgem0 rxcsum` 可讓網路卡代為檢查接收封包的總和檢查碼。

## 板載 Wi-Fi(`cywfm`)

移植自 [spagu/freebsd-rpi-drivers](https://github.com/spagu/freebsd-rpi-drivers) 1.0.0(BSD-2-Clause)。原版在 Pi 5 上只支援 ACPI 開機,這裡改成支援裝置樹。實機上已能連線,`ssh` 連續傳輸 60 分鐘通過,更長的時間未測。來源與修改清單在 `src/sys/dev/cywfm/README`。

**用 `build-image.sh` 做的映像**已經有韌體、自動連線服務和下面的加速設定,只要以 `root` 加入網路:

```sh
wpa_passphrase "網路名稱" >> /etc/wpa_supplicant.conf   # 執行後輸入密碼,再按 Enter
service rpi5_wifi start
```

之後每次開機都會自動連線。下面第 1 到 3 步是在其他系統上手動設定的方法。

1. 安裝韌體(授權見同目錄的 `LICENCE.cypress`,只能用於 Cypress 晶片):

   ```sh
   mkdir -p /boot/firmware
   cp firmware-rpi5-wifi/brcmfmac43455-sdio.* /boot/firmware/
   ```

2. 寫入 `/etc/rc.conf`(國碼請自行修改)。**不要**寫在 `loader.conf`,因為開機早期還不能啟動晶片:

   ```sh
   kld_list="cywfm"
   wlans_cywfm0="wlan0"
   create_args_wlan0="country TW"
   ifconfig_wlan0="WPA SYNCDHCP"
   ```

3. 網路名稱與密碼寫在 `/etc/wpa_supplicant.conf`。

第一次測試請先手動執行 `kldload cywfm`。正常的話,`dmesg` 最後會出現 `cywfm: stage net80211`。

| 停在這裡 | 先檢查 |
|---|---|
| 找不到 Wi-Fi 控制器 | `dmesg` 有沒有第二個 `sdhci_fdt`,底下有沒有 `mmc` |
| `stage host` 之後沒有回應 | `sysctl dev.sdhci_fdt.N.slot0.debug.dumpregs`,present state 的 bit 16–18 應為 1 |
| `file missing` | `/boot/firmware` 的檔名 |

需要更多紀錄時,載入前執行 `kenv hw.cywfm.debug=1`。

匯流排在 Pi 5 上預設為 25 MHz、4 位元,傳輸速度有限。確認穩定後,可在載入前執行 `kenv hw.cywfm.bus_hs=1` 嘗試 50 MHz,切換失敗時會自動退回。目前狀態可用 `sysctl hw.cywfm.bus_hs_set` 查詢。

### 開機後在背景自動連線

`rpi5-wifi-boot/` 是一個開機服務。它在背景執行 `rpi5-wifi-up.sh`,不會擋住開機和登入。2026-12-26 之後的映像已經包含並啟用。在其他系統上要另外安裝:

1. 先確認手動執行 `rpi5-wifi-up.sh` 可以連上。
2. 把 `rpi5-wifi-boot/` 和 `rpi5-wifi-up.sh` 複製到 Pi 的同一個目錄。
3. 以 `root` 執行 `sh rpi5-wifi-boot/install.sh`;移除用 `sh rpi5-wifi-boot/install.sh uninstall`。

- 狀態用 `service rpi5_wifi status`,紀錄在 `/var/log/rpi5-wifi.log`。
- 失敗時每 30 秒重試,最多 10 次。
- 如果上次開機在連線途中當掉,這次會跳過,避免一直重複當機。要手動連線時執行 `service rpi5_wifi onestart`。
- `service rpi5_wifi stop` 只停止嘗試,不會中斷已建立的連線。
- 不要和 `rc.conf` 的 `kld_list="cywfm"`、`wlans_cywfm0` 同時使用。

### 傳輸速度

2026-12-25 在 5 GHz(第 44 頻道)以 `nc` 傳 100 MB,對方是第 149 頻道上的 Wi-Fi 電腦。每格測 1 到 2 次:

| 設定(逐項累加) | 接收 | 傳送 |
|---|---|---|
| 預設 | 5.3 MB/s | 7.0 MB/s |
| `hw.cywfm.f2_block=1` | 6.0 MB/s | 8.5 MB/s |
| `hw.cywfm.glom_rx=1` | 6.4 MB/s | 8.2 MB/s |
| `hw.cywfm.bus_hs=1`(50 MHz) | 11.6 MB/s | 8.5 MB/s |
| `hw.cywfm.poll_ms=1` | 14.0 MB/s | 13.1 MB/s |

四項全開後,兩個方向各傳 4 GB 仿隨機資料,SHA-256 都正確,傳送平均 13.4 MB/s。`poll_ms=1` 閒置時約用掉單一核心的 3.5%。另有選用的閒置降頻輪詢 `hw.cywfm.poll_idle_ms`(預設 `0` 關閉,範圍 1–1000 ms;連續約 50 ms 無 TX/RX/事件/等待中控制命令時改睡 `poll_idle_ms`,有工作立刻切回 `poll_ms`,累計次數見 `hw.cywfm.poll_idle_sleeps`)。代價是對方回應超過約 50 ms 時,接收最多會再晚 `poll_idle_ms`。**建議維持 `0`。** 2026-12-30 在實機(5 GHz,映像的預設設定)以 `0` 和 `100` 交替各測 3 次,每次對路由器 ping 30 次:`0` 沒有掉包,最長約 10 ms;`100` 掉 4 個(1、3、0),三次最長都在 30 到 38 ms。只看掉包數,差別還可能是巧合;延遲變長的原因還沒找到,驅動的接收錯誤與丟棄計數都是 0。

2026-12-26 之後的映像已經開啟這四項。在其他系統上要固定使用,在 `/boot/loader.conf.local` 加上這四行。前三項只在載入模組時讀取,`poll_ms` 可以隨時用 `sysctl` 改:

```sh
hw.cywfm.f2_block="1"
hw.cywfm.glom_rx="1"
hw.cywfm.bus_hs="1"
hw.cywfm.poll_ms="1"
```

#### `ssh` 接收很慢

2026-12-31 以前的驅動,`ssh`、`scp` 傳到 Pi 只有約 2 到 5 MB/s,`nc` 卻正常。小的 TCP 封包會在兩個地方遺失:

- **晶片韌體:** 韌體會自己精簡 TCP 的 ACK(變數 `ack_ratio`,預設 2),大約每 3 個只送出 1 個,而且把帶少量資料的封包也當成 ACK。`ssh` 靠這種小封包通知對方可以繼續傳,遺失後對方就停住,直到重傳逾時。
- **驅動的傳送佇列:** 接收很快時 ACK 太多,128 個位置會塞滿,之後連 ping 也會被丟掉。

驅動因此改成載入時把 `ack_ratio` 設為 0,並在佇列中用新的純 ACK 取代同一條連線的舊 ACK。帶資料的封包、重複 ACK 和帶 SACK 的 ACK 都不會被取代。只做其中一項幾乎沒有效果。

2026-12-31 在實機(`RPI5-NODEBUG`)每種各測 2 輪,每次 100 MB,對方是 Wi-Fi 電腦:

| 傳到 Pi,修改前 → 修改後 | `ssh`(MB/s) | `ssh` 的重傳逾時 | `nc`(MB/s) |
|---|---|---|---|
| 第 44 頻道 | 4.0、4.1 → 12.3、14.5 | 47、49 → 1、0 | 17.3、16.8 → 16.1、15.4 |
| 第 149 頻道 | 3.2、5.1 → 12.2、12.2 | 45、45 → 0、0 | 12.7、13.4 → 12.2、12.5 |
| 第 8 頻道(2.4 GHz) | 2.0、1.8 → 5.4、6.1 | 44、45 → 1、0 | 5.9、6.1 → 6.2、5.1 |

- 從 Pi 傳出沒有明顯差別。`ssh` 接收時 ping 的平均延遲變長(約 120 到 290 ms),原因未查。
- 2026-12-31 以 desktop-13 在第 44 頻道連續測 60 分鐘,每輪雙向各傳 100 MB,再 ping 20 次。164 輪的 SHA-256 都正確,沒有斷線、接收錯誤或晶片重啟。測試前後使用中的 mbuf(258)與 cluster(256)相同。更長的時間未測。

    | 60 分鐘 | desktop-12(舊驅動,第 149 頻道) | desktop-13(第 44 頻道) |
    |---|---|---|
    | 完成的輪數 | 65 | 164 |
    | 傳到 Pi,中位數(最低到最高) | 4.2(2.9 到 6.6)MB/s | 13.5(7.2 到 17.7)MB/s |
    | 從 Pi 傳出,中位數(最低到最高) | 7.0(0.5 到 8.7)MB/s | 11.2(8.3 到 13.3)MB/s |
    | 重傳逾時 | 每輪約 51 次 | 每輪約 0.5 次 |
    | ping 遺失,平均(單輪最高) | 2.6%(65%) | 1.7%(10%) |

    兩次的頻道不同,差距不能全部歸因於驅動。desktop-13 仍有 53 輪各遺失 1 到 2 個 ping,原因未查。
- `hw.cywfm.fw_ack_ratio`:載入時寫入的 `ack_ratio`,預設 `0`;`-1` 保留韌體的值。只能在載入模組前設定。
- `hw.cywfm.tx_ack_merge`:預設 `1`;`0` 關閉合併,可以隨時改。取代的次數看 `hw.cywfm.tx_acks_merged`。
- 每收到一批封包就穿插傳送也試過:單獨使用時 `ssh` 沒有改善,`nc` 反而變慢;加在上面兩項之後,`ssh` 再快約一成,但 `nc` 又慢一些,所以沒有採用。

#### 其他量測

- `ifconfig` 顯示的 `63M` 是 FreeBSD `net80211` 舊式 7-bit `dot11rate` 的上限(最大 `127` = `63.5 Mbit/s`,且 `net80211` 目前沒有 kbit/s setter),不是實際連線速率。`hw.cywfm.link_rate` 已改為保留未截斷的 `WLC_GET_RATE` 韌體原始值(單位 500 kbit/s,例如 `866` 代表 433 Mbit/s)。2026-12-30 在實機的 5 GHz 連線讀到 `866`。
- 2.4 GHz(第 8 頻道,20 MHz 頻寬)用同樣四項設定,2026-12-26 測兩輪,每輪雙向各傳 3 次 100 MB,資料量都正確:第一輪平均接收 3.9、傳送 4.9 MB/s,約 8 分鐘後第二輪平均接收 5.5、傳送 5.8 MB/s。
- 2.4 GHz 關掉藍牙共存(`btc_mode` 設為 0)沒有差別:平均接收 5.5、傳送 6.0 MB/s。
- 同一天 5 GHz(第 44 頻道)兩輪接收平均都是 13.6 到 13.7 MB/s,傳送則不穩定,6 次在 6.1 到 10.7 MB/s 之間,比前一天的 13.1 MB/s 慢,兩輪各有 5 次和 3 次重傳逾時。原因未確定,也還沒用舊模組對照。
- `rpi5-wifi-speed.sh` 可以重複這項測試。
- 加入基地台時常先遇到幾次「認證逾時」再成功,原因未確定。驅動會自動重試,通常幾秒內連上;修改前連續失敗時會超過 40 秒。
  - 2026-12-26 指定頻段各連 6 次,有失敗的次數:第 44 頻道 4 次、第 149 頻道 4 次、第 8 頻道(2.4 GHz)2 次。所以固定連某個頻段沒有用。
  - 驅動原作者在 Pi 4 和 Pi 5 上也記錄過同樣的問題,Pi 5 有一組測試是 20 次中 10 次首次加入逾時。
  - `join_seq_burst=1` 和 `join_wait_ms=1000` 都沒有解決。
  - 2026-12-26 用晶片計數器測 20 次加入,14 次有失敗。失敗時晶片幾乎都收得到信標,也收到基地台對認證要求的確認,但沒有等到認證回應。關掉基地台的頻段引導後重測,20 次中仍有 13 次失敗,所以多半不是它造成的。
  - 同一天在第 44 頻道側錄 26 次認證要求:基地台多半在 1 到 2 毫秒內就回應,失敗時還重送到共 4 次,但晶片都沒有確認。要求送出後 25 毫秒內,晶片只確認了 16% 的管理回應;200 毫秒後則是 100%。所以問題在晶片這一端,剛開始加入時有一小段時間幾乎聽不到。原因未知。
  - 關掉藍牙共存(韌體變數 `btc_mode` 設為 0)沒有幫助:10 次中 8 次有失敗,和預設相同。只用 20 MHz 頻寬也沒有幫助(10 次中 6 次)。
  - 讓晶片自己重試(韌體變數 `assoc_retry_max`)有部分幫助:設為 3、7、15 合計 40 次中 16 次有失敗。次數再多沒有差別,因為晶片約 0.78 秒後就會回報逾時(之後其實還會再試,見下面 2026-12-31 的結果)。
  - 驅動因此改成沒有回應時自動重試。2026-12-26 實機連續加入 40 次都連上,平均 5.4 秒、最久 11 秒;修改前用預設設定測 30 次,約有 5 次超過 40 秒沒連上。單次逾時仍然常見(40 次中 26 次,共 73 次逾時),只是會很快重試。設定:`hw.cywfm.join_fw_retry`(晶片自己重試的次數,預設 3)和 `hw.cywfm.join_tries`(驅動最多送出幾次加入,預設 6,設為 1 則不重試)。重試次數看 `hw.cywfm.join_agains`。
  - 驅動重試時會先送出離開。晶片自己的重試常在逾時後幾十毫秒內成功,所以立刻重試會切斷剛建立的連線。2026-12-31 改成先等晶片重試,每次逾時後最多等 `hw.cywfm.join_fw_wait_ms`(預設 1000 ms,範圍 0–3000);晶片回報放棄或等不到結果時,驅動才重新加入。晶片重試一次約 800 ms,設得更短可能來不及;`0` 是舊做法。逾時後由晶片重試成功的次數看 `hw.cywfm.join_fw_saved`。
  - 同一天在實機第 149 頻道,新舊做法交替各加入 20 次:

    | | 舊做法(`0`) | 新做法(`1000`) |
    |---|---|---|
    | 連上 | 19 次 | 20 次 |
    | 剛建立就被切斷的連線 | 19 次 | 0 次 |
    | 平均、最久 | 4.6 秒、8.0 秒 | 3.2 秒、3.6 秒 |
    | 認證逾時 | 31 次 | 13 次,都由晶片重試成功 |

    舊做法沒連上的那次,`wpa_supplicant` 在 40 秒內沒有送出加入要求,和這項修改無關,多半是下一項的原因。其他頻道還沒有用新做法重複測試。
  - 2026-12-31 在 desktop-14 以預設設定連續加入 40 次都連上,平均 3.9 秒、最久 5 秒。其中 27 次有認證逾時,共 29 次,都由晶片重試成功,驅動沒有重新加入(`join_agains` 為 0)。
  - 掃描偶爾會漏掉訊號很強的基地台,之後最多約 60 秒不會送出加入。2026-12-31 在實機第 149 頻道固定連同一個基地台時,第 33 次加入遇到:那次掃描正常結束,但沒有那個基地台。`wpa_supplicant` 每 5 秒再要求掃描,核心在 60 秒內都直接回覆同一份舊結果,晶片沒有真的再掃描;改用 `ifconfig wlan0 scan` 才找到並連上。
    - `rpi5-wifi-up.sh` 因此把保留時間設為核心允許的最小值:`ifconfig wlan0 scanvalid 10`。實機上找一個不存在的基地台 45 秒:設為 60 時,開頭之後沒有再掃描;設為 10 時約每 13 秒掃描一次。還沒有在新設定下遇到自然發生的漏掉。
    - 晶片為什麼漏掉基地台還不知道。平常不固定基地台,漏掉一個時還可以連同名的其他基地台。
  - `join_down=0`(加入前不重設無線電)沒有幫助:10 次中 7 次有失敗,和預設相同。
  - `rpi5-wifi-join-test.sh` 可以重複測試,並列出每次加入時晶片收到的確認、回應和信標數。

已知限制:

- 尚無法使用 WPA3。
- 需要預設的 MMC 架構,不能搭配 `GENERIC-MMCCAM` 核心。

WPA3-SAE、5 GHz TX 不穩定、join 逾時與上游差異的改善盤點見 [specs/wifi-cywfm-improvements.md](specs/wifi-cywfm-improvements.md)。

## 板載藍牙(`rpibt`)

使用者工具同樣移植自 `spagu/freebsd-rpi-drivers`,只保留 Pi 5 的部分。核心端是新的 `brcm,bcm7271-uart` 驅動與 `ng_h4` 模組,並修正了 FreeBSD 原有藍牙架構中會造成 panic、資料遺失與傳輸停住的錯誤。實機上已能載入韌體並掃描 BLE,連線與配對未測。只支援 Pi 5B,啟動腳本會拒絕 CM5。

1. 用 `build-image.sh` 做的映像已經包含工具與晶片韌體,跳到第 3 步。
2. 其他安裝方式:在 Pi 5 上從這份 `src` 安裝工具,再複製韌體(授權見 `firmware-rpi5-bluetooth/LICENCE.cypress`):

   ```sh
   make -C /usr/src/usr.sbin/bluetooth obj all install
   install -m 555 /usr/src/libexec/rc/rc.d/rpibt /etc/rc.d/rpibt
   mkdir -p /boot/firmware/rpibt
   cp firmware-rpi5-bluetooth/BCM4345C0.hcd /boot/firmware/rpibt/
   ```

3. 第一次先手動測試:

   ```sh
   service rpibt onestart
   hccontrol -n ubt8hci inquiry 9e:8b:33 10 20   # 約 13 秒,預設的 6 秒可能不夠
   ```

4. 成功後在 `/etc/rc.conf` 加上 `rpibt_enable="YES"`。
5. 在 `/boot/loader.conf.local` 加大 netgraph 的佇列。序列埠的資料是一次一個位元組送進核心,大量傳輸時可能用完預設的 4096 個:

   ```sh
   net.graph.maxdata=65536
   net.graph.maxalloc=65536
   ```

- 若載入韌體後失去回應,先用 `rpibt_speed="115200"` 排除高速傳輸的問題。
- 連線使用硬體流量控制(RTS/CTS)。若啟動後完全沒有回應,可用 `rpibt_flow="NO"` 搭配較低的速度測試。
- 裝置樹沒有提供藍牙位址時,會用序號推算,可能與 Linux 顯示的不同。可用 `rpibt_bdaddr` 指定。
- FreeBSD 的預設值讓其他裝置**不經認證就能連線**。要關閉請看 `rpibt(8)`。
- 可用的是 FreeBSD 藍牙架構原有的功能:鍵盤滑鼠(`bthidd`)、RFCOMM 序列埠與 PPP。沒有藍牙音訊。

## HDMI 音訊

2027-01-01 在實機確認有聲音(desktop-16、HDMI1、1920×1080):隨機播放 2 到 6 聲短音,由使用者數出聲數,兩次都和實際播放的相同(使用者回報,沒有留下輸出)。同一天稍早在同一台螢幕上沒有聲音,當時的暫存器沒有異常,5 秒的資料在 5.0 秒內播完,underrun 與 DMA 錯誤都是 0;驅動沒有改過,之後為什麼有聲音沒有查明。2027-01-02 在 HDMI0 也確認有聲音(desktop-17)。沒有聲音時,先檢查螢幕的音量、靜音與 3.5 mm 輸出孔,再用同一條線接其他裝置比對。2026-12-26 之後的映像預設啟用,下面是第一次在其他板子或系統上啟用的步驟。支援立體聲播放,取樣率 32、44.1、48 kHz;其他格式由 `sound(4)` 轉換。

1. 先確認板子能從 SSH 或序列埠登入,並且已備份資料。
2. 螢幕要在開機前就接上並打開,而且必須是 HDMI(不是 DVI)。
3. 第一次請不要改 `loader.conf`。用 `nextboot`(A/B 系統不能用,但它的映像已經啟用 HDMI 音訊)只對下一次開機生效(loader 選單不能操作,見「停在 `U-Boot>`」;在 QEMU 用同一支 U-Boot 確認過,loader 會在開機當下就把它清除):

   ```sh
   nextboot -e "hw.bcm2712_hdmi_audio.enable=1"
   shutdown -r now
   ```

4. 開機後檢查並播放 2 秒的單音(**音量請先調小**):

   ```sh
   dmesg | grep -i hdmi
   cat /dev/sndstat
   mixer vol.volume=60%
   beep -F 440 -D 2000 -g 60
   ```

5. 正常後再把 `hw.bcm2712_hdmi_audio.enable=1` 寫進 `/boot/loader.conf.local`。

- 主要風險:讀取沒有時脈的 HDMI 暫存器會讓整台機器當住。驅動會先問韌體並檢查時脈與重設狀態,但無法保證涵蓋所有情況。
- 萬一每次開機都當住(只有一份系統的映像):把 SD 卡接到電腦,在 FAT 分割區建立 `efi/freebsd/loader.env`,內容為 `nextboot_enable=NO`,loader 就會略過一次性設定(依程式碼判斷,未測試)。
- 沒有聲音時,請提供 `sysctl dev.bcm2712_hdmi_audio.0.regs` 的輸出。
- 開機後才接上的螢幕不支援。之後改變解析度,只支援由 `rpi_kms` 切換(`hw.rpi_kms.modeset`)。
- 不要使用 `vc4-kms-v3d-pi5` 覆蓋檔,它會關掉韌體提供的畫面。

## 相機(Camera Module 2、IMX519)

支援 IMX219(Camera Module 2)與 IMX519(例如 Arducam 的 1600 萬像素模組)。IMX519 已在實機拍到正確的彩條與實景(2026-12-29,`RPI5-NODEBUG`,CAM/DISP 1,兩種解析度,各連續 300 張都維持每秒 30 張);**IMX219 從未在實機上執行。** 不支援 Camera Module 3、HQ 或其他相機。

1. 關機並拔掉電源後接上相機,在 `/boot/efi/config.user.txt`(只有一份系統的映像是 `config.txt`)取消其中一行的註解:

   ```
   # Camera Module 2,接在 CAM/DISP 1 或 CAM/DISP 0
   dtoverlay=imx219
   dtoverlay=imx219,cam0
   # IMX519,接在 CAM/DISP 1 或 CAM/DISP 0
   dtoverlay=imx519
   dtoverlay=imx519,cam0
   ```

2. 開機後,先拍感光元件自己產生的彩條,再拍真正的畫面:

   ```sh
   dmesg | grep -E 'rp1_csi|imx[25]19'
   rp1cam -l                      # 列出格式
   rp1cam -t 2 -o bars.ppm        # 彩條
   rp1cam -o picture.ppm          # 照片
   ```

- IMX219 的解析度為 1920x1080(8 或 10 位元)與 1640x1232(10 位元),IMX519 為 1920x1080 與 2328x1748(都是 10 位元),全部是每秒 30 張。用 `rp1cam -s 2328x1748` 選擇。
- 輸出是感光元件的原始資料(Bayer)。沒有使用 ISP,所以沒有自動曝光與白平衡;`rp1cam` 用軟體做簡單的亮度調整、白平衡與轉換,輸出的長寬是一半。
- 一般的 webcam 程式多半不認得這種格式,不能直接使用。
- 相機必須在開機時就接好。

IMX519 的限制:

- 驅動只設定有公開標準意義的暫存器。Linux 的驅動另外寫入兩百多個沒有說明的原廠暫存器,這裡沒有。沒有它們也有正常的畫面,但沒有和 Linux 比較過畫質。
- 對焦:`rp1cam -a` 自動對焦一次(以畫面中央為準,2026-12-29 在實機測過遠處與約 20 公分的近處),`rp1cam -f 位置` 手動指定,0 到 4095;驅動會記住上次的位置。拍攝中不會持續對焦。鏡頭的驅動 `ak7375` 假設模組使用 AK7375(Raspberry Pi 官方的 overlay 也是)。2026-12-29 在實機確認鏡頭會移動,數字越小對得越遠:拍天花板時 512 附近最清楚,拍近處的紙張(約 20 公分)時 1536 附近最清楚。鏡頭沒有回應時相機照常可用。
- 畫面上下顛倒時用 `rp1cam -F hv`(轉 180 度);`-F h` 只左右相反,`-F v` 只上下相反,`-F none` 復原。驅動會記住,之後其他程式拿到的也是翻轉後的畫面,拍攝中不能改。要每次開機都轉 180 度,在 `/boot/loader.conf.local` 加上 `hw.imx519.rotation=180`。翻轉後 Bayer 的順序與格式代碼會跟著變(例如 `pRAA` 變成 `pBAA`),自己寫的程式要看格式決定顏色。2026-12-29 在實機確認了兩種解析度的翻轉,方向與顏色都正確。上下翻轉時,1920x1080 讀取感光元件的範圍會上移 8 行(否則會有錯行),所以畫面內容和不翻轉時差幾行。
- 不支援轉 90 度與完整的 4656x3496。

### 即時畫面(`rp1view`)

用 `-P` 做的映像有 `rp1view`,在桌面的視窗裡顯示相機的即時畫面。在桌面按滑鼠右鍵選 Camera,或在桌面的終端機執行:

```sh
rp1view                        # 1920x1080,顯示 960x540
rp1view -a                     # 開始時先對焦一次(選單的 Camera 就是這樣)
rp1view -s 2328x1748 -F hv     # 較大的範圍,轉 180 度
rp1view -f                     # 全螢幕
```

按鍵:`A` 對焦一次,`S` 存照片,`F` 切換全螢幕,`Q` 結束;`Esc` 先離開全螢幕,再按一次結束。按鍵依鍵盤上的位置判斷,不受輸入法或鍵盤配置影響。

- 亮度與白平衡會持續跟著光線調整;對焦只在按 `A` 時做一次,期間畫面不會停。
- 照片存在家目錄,檔名是 `camera-日期-時間.png`(`-D 目錄` 改變位置)。長寬是解析度的一半,和視窗大小無關。
- 帳號要在 `video` 群組(`rpi5-desktop enable` 會加入)。相機同時只能給一個程式使用。
- 轉換由 CPU 做,放大縮小由桌面做,不需要 OpenGL。結束時會印出每秒張數與 CPU 用量。切到文字畫面時不轉換。
- 右鍵選單是 `/usr/local/share/rpi5-desktop/xdg/labwc/menu.xml`;有自己的 `~/.config/labwc/menu.xml` 時用自己的。
- 2026-12-29 在實機的桌面執行 20.7 秒(1920x1080):收到 616 張,顯示 614 張(每秒 29.6 張),用掉一個 CPU 核心的 17%;對焦三次都停在 512,存了兩張照片,一張正常,另一張有一條橫線(感光元件的第 878 到 880 列有部分資料錯位,接收時遺失了資料,`overflow` 是 61,見下一項)。2026-12-30 用 A/B 更新裝上含這些修改的系統後再測:2328x1748 加 `-F hv` 執行 20 秒,收到 600 張,顯示 599 張(每秒 29.9 張),用掉一個 CPU 核心的 33%,`damaged` 與 `overflow` 都是 0;翻轉的方向與選單的 Camera(含對焦)也正常。
- 記憶體來不及寫入時,接收器(RP1)會丟掉一列中的幾塊資料。驅動會把這種畫面標成錯誤,`rp1cam` 與 `rp1view` 會略過;`sysctl dev.rp1_csi.0.damaged` 是累計張數,`overflow` 是最近一次使用時丟掉的量。為了減少遺失,PCIe 驅動會套用裝置樹給 RP1 的記憶體優先權(`hw.bcm2712_pcie.2.vdm_qos`)。2026-12-29 在實機比較(1920x1080,同時有三個 `dd` 不停寫入記憶體,各執行三次 120 秒):不套用時 10813 張中有 3127 張遺失資料(29%),套用時 10814 張中沒有任何一張。沒有 `dd` 時,不套用的兩次是 0 張與 7 張,套用的一次是 0 張。記憶體這麼忙時,兩種設定都只顯示每秒約 15 張(平常是 30 張),其餘的畫面有收到但來不及顯示。

## GPU 啟動測試(`v3d`)

**這不是 3D 加速。** 它只確認能不能在 FreeBSD 上替 GPU 供電、設定 MMU、接收中斷與重設,沒有任何程式能透過它繪圖。這是以後做 3D 加速的第一步。

第一次存取 GPU 可能會當機,請接上序列埠,先 `sync`,並且只手動載入:

```sh
kldload v3d                       # 不碰 GPU,只顯示狀態
sysctl dev.v3d.0
kldunload v3d
sync
kenv hw.v3d.enable=1
kldload v3d                       # 啟動 GPU,每一步之前會顯示訊息
sysctl dev.v3d.0.selftest=1
sysctl dev.v3d.0.selftest         # 0 表示通過
sysctl dev.v3d.0.computetest=1    # GPU 核心執行小程式,CPU 逐一核對結果
sysctl dev.v3d.0.computetest      # 0 表示通過
sysctl dev.v3d.0.rendertest=1     # GPU 用一個顏色填滿影像,CPU 核對每個像素
sysctl dev.v3d.0.rendertest       # 0 表示通過
sysctl dev.v3d.0.triangletest=1   # GPU 用 shader 畫三角形,CPU 核對每個像素
sysctl dev.v3d.0.triangletest     # 0 表示通過
dmesg | grep v3d
```

若當住,主控台最後一行 `v3d` 訊息就是停住的步驟。

`computetest` 送出三個運算工作:寫入 16 個值、寫入 16384 個值、讀取 16384 個輸入再計算寫回。預期值每次都不同,輸出之後的記憶體也會檢查。失敗時會重設 GPU。2026-12-26 在實機(V3D 7.1.10,`RPI5-NODEBUG`)執行三輪,全部通過:16384 個值約 0.22 ms,含讀取約 0.33 ms。

`rendertest` 讓 GPU 的繪圖部分填滿三張影像:一個 64×64 的 tile、多個 tile、邊緣只用到一部分的 tile。顏色每次隨機,影像周圍的記憶體也會檢查。它不畫三角形,也不執行 shader。失敗時會重設 GPU。2026-12-26 在實機(V3D 7.1.10,`RPI5-NODEBUG`)執行三輪,全部通過:128×128 個像素約 9 µs,分配 tile 約 4 µs。封包格式取自 Mesa 26.3.3 的 `v3d_packet.xml`,在 `v3d_cl.h`。

`triangletest` 在十張影像上各畫一個三角形,其中八個的頂點是隨機的。GPU 會執行 coordinate、vertex、fragment 三種 shader。CPU 自行計算每個像素的中心是否在三角形內,再核對顏色與影像周圍的記憶體;中心剛好落在邊上的像素,兩種顏色都接受。失敗時會顯示頂點座標並重設 GPU。2026-12-26 在實機(V3D 7.1.10,`RPI5-NODEBUG`)執行三輪共 30 張,全部通過:128×128 的影像繪圖約 13 到 16 µs,分配 tile 約 5 µs。

### 給程式用的 `/dev/v3d0`

預設關閉。載入前設定 `hw.v3d.userdev=1`(同時需要 `hw.v3d.enable=1`)才會建立,權限是只有 root 可讀寫。程式可以配置 GPU 記憶體、用 `mmap` 存取、送出運算工作並等待結果;介面定義在 `sys/arm64/broadcom/bcm2712/v3d_ioctl.h`,說明見 `v3d(4)`。這不是 Linux 的 DRM 介面,Mesa 不能使用。

- 工作只能存取自己那個開啟檔案的緩衝區,其他位址會產生 MMU 錯誤,工作失敗並重設 GPU。
- 工作一次執行一個,最長 10 秒。
- 測試與範例程式:`src/tools/tools/v3dtest`。
- 2026-12-26 在實機(`RPI5-NODEBUG`)全部通過;約 105 萬個值的工作需 13.9 ms。

### DRM render node(`/dev/dri/renderD128`)

給 Mesa 使用的介面:版本、功能與參數查詢,緩衝區,繪圖工作(`SUBMIT_CL`),以及 syncobj 與 sync file。呼叫的號碼與資料格式和 Linux 的 `v3d` 驅動相同。Mesa 26.3.3(`mesa-rpi5/build.sh`)於 2026-12-27 在實機用 GPU 畫出 OpenGL ES 測試的全部 11 個場景,修正測試後 11 個都和軟體繪圖相符。**同一天有四次在畫圖、卸載後重新載入驅動時整台卡死(停在 GPU 重新上電;已改成卸載時不斷電,實機連續 70 輪通過,見規格第 12 節)。第一次在載入驅動前後整台卡死,必須拔電源,原因還不明;之後兩種核心合計載入 49 次沒有再發生,重做當時的順序也沒有。原因仍然不明。登入畫面(`rpi5-desktop enable`)與 `rpi5_gpu_enable` 會在每次開機載入 `v3d.ko`,萬一再卡死要拔電源;登入畫面連續兩次開機沒有成功後就不再載入,`rpi5_gpu_enable` 沒有這個保護。**

預設關閉。載入前設定 `hw.v3d.render_node=1`(同時需要 `hw.v3d.enable=1`)才會建立,權限是只有 root 可讀寫。

- 提交後立刻返回,驅動排隊執行。同一個檔案的工作照順序,GPU 一次只執行一個。
- binner 記憶體不足時,每次補 256 KB 後繼續。
- 工作停住(0.5 到 1 秒沒有進展)或存取錯誤位址時,重設 GPU,把錯誤記在該工作的 sync file,然後執行下一個。
- 緩衝區可以用描述子(PRIME)分享給其他程式與 `rpi_kms`,已在實機搭配 `rpi_kms` 使用。
- 運算工作(`SUBMIT_CSD`)與 multisync 已實作,驅動預設關閉(新 Pi 5 映像已在 `loader.conf` 設為 1)。載入 `v3d` 前設定 `hw.v3d.csd=1`、`hw.v3d.multisync=1` 才會開啟;Mesa 的 OpenGL 驅動偵測到後也可能使用它們。
- TFU 已實作,驅動預設關閉(新 Pi 5 映像已在 `loader.conf` 設為 1),載入前設定 `hw.v3d.tfu=1` 才會開啟。
- CPU queue(`hw.v3d.cpu_queue`):驅動預設關閉(新 Pi 5 映像已在 `loader.conf` 設為 1);計時查詢(`TIMESTAMP_QUERY`、`RESET_TIMESTAMP_QUERY`、`COPY_TIMESTAMP_QUERY`)與間接運算(`INDIRECT_CSD`)已實作,2026-12-30 於實機通過,連續執行 60 分鐘也通過;效能查詢仍回傳 `EOPNOTSUPP`。
- Vulkan(Mesa `v3dv`,以 `WITH_VULKAN=1` 建置)需要上述四個設定都開啟。桌面映像裡有 Vulkan loader;建置出的 `rpi5-vulkan-test.txz` 含驅動與 `vkgfxtest`、`vkwsi` 兩個測試,執行方式見程式開頭的說明;映像建置時若 `rpi5-test-kernel/rpi5-vulkan-test.txz` 存在,會將驅動與 ICD JSON 裝進映像(`/usr/local/rpi5-vulkan` 與 `/usr/local/share/vulkan/icd.d/broadcom_icd.aarch64.json`),沒有時則不含。desktop-14 起的映像含 `v3dv` 驅動,已在實機測過;desktop-13 以前的都不含。
- 還沒有的功能會如實回報為不支援:timeline syncobj。
- libdrm 在 FreeBSD 上只認 PCI 裝置,需要套用 `libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch`。它讀取 `hw.dri.0.busid` 與 `hw.dri.0.compatible`。
- 測試程式:`src/tools/tools/v3dtest/` 的 `drmtest.c`(緩衝區)、`drmjob.c`(工作與同步)、`drmcsd.c`(運算工作與 multisync)、`drmtfu.c`(TFU、CPU queue 與 syncobj 描述子的介面)、`drmcpu.c`(CPU 計時查詢與間接運算),以及 `libdrm-rpi5/drm-check.c`(libdrm)。
- 緩衝區部分於 2026-12-26 在實機(`RPI5-NODEBUG`)全部通過;修補後的 libdrm 找到 `/axi/v3d@2000000`。
- 工作與同步部分於 2026-12-26 在實機(`RPI5-NODEBUG`)全部通過,包括 binner 補記憶體、工作停住與存取錯誤位址;40 個小工作平均各 36 µs。
- 運算工作與 multisync 於 2026-12-30 在實機(`RPI5-NODEBUG`,兩個設定都開啟)全部通過:100 輪運算的結果都正確,存取錯誤位址後能恢復,繪圖與運算工作各等待 3 個、通知 3 個 syncobj。
- TFU 與 Vulkan 於 2026-12-30 在實機(`RPI5-NODEBUG`,四個設定都開啟)通過基本測試,見「實機測試結果」的 desktop-11 與 desktop-12。比對輸出用的四個小程式沒有放進原始碼。清除畫面與視窗顯示同日以 `vkgfxtest`、`vkwsi` 通過。
- 2026-12-26 的測試中,`/dev/v3d0` 有一次讀取被 MMU 擋下,工作卻回報成功:推測是 hub 的中斷比工作結束晚處理。現在工作結束時會直接讀取 hub 的狀態,次數在 `dev.v3d.0.late_faults`。2026-12-27 在實機重測三輪全部通過(含 150 次連續的錯誤讀取),但 `late_faults` 都是 0,所以推測的原因還沒有在實機得到證實。
- 規劃與介面細節:[specs/v3d-mesa-interface.md](specs/v3d-mesa-interface.md)。

### 顯示裝置(`/dev/dri/card1`,`rpi_kms`)

**2026-12-27 修正版在實機全部通過:** 1920×1080,Mesa 用 GPU 畫的旋轉方塊 1200 張、每秒 60 張,沒有漏掉更新,畫面 0 個錯誤像素;複製一張影像 5.1 ms。第一版在實機測試時當機:它對 Device 記憶體做 `memset()`(`dc zva`),核心 panic,而 console 當時已停止繪圖,看不到訊息。已改用自己的 write-combining 對應;在真實 arm64 CPU 的 VM(HVF)重現舊版的 panic,修正版通過。 讓程式不經視窗系統,直接在 HDMI 螢幕上顯示影像;搭配 render node,Mesa 可以把 GPU 畫的 3D 顯示出來。它把影像複製到韌體的 framebuffer,預設不碰顯示硬體。

預設關閉。載入前設定 `hw.rpi_kms.enable=1` 才會建立,需要先載入 `v3d`。

用 `build-image.sh` 做的映像已經有服務和 OpenGL ES(`/usr/local/rpi5-gpu`),以 root 執行:

```sh
service rpi5_gpu onestart     # 載入 v3d 與 rpi_kms;onestop 卸載,onestatus 看狀態
rpi5-gpu-run /usr/local/rpi5-gpu/kmsgles -r V3D -s 10    # 在螢幕上畫 10 秒的方塊
sh /usr/local/rpi5-gpu/test.sh                           # 完整測試
```

也可以在 `rc.conf` 設定 `rpi5_gpu_enable="YES"` 每次開機載入。`rc.conf` 是兩份系統共用的,萬一因此開不了機,換到另一份系統也沒有用。要用桌面時不必設定,登入畫面會自己載入,而且連續兩次開機失敗後就不再啟動,見「登入畫面與桌面」。

- 解析度預設固定為開機時的設定,最多每秒 60 張,預設可能有撕裂。預設沒有硬體游標,也沒有 atomic。
- 換頁(`hw.rpi_kms.vblank=1`,預設關閉,載入前用 `kenv` 設定):用兩塊 framebuffer 輪流顯示,由螢幕真正的更新中斷決定時間,不會撕裂。多用一塊 framebuffer 的記憶體;只支援 D0 版的處理器。硬體狀態不符或中斷停止時,`dmesg` 會顯示原因,並改回複製,直到重新載入。`hw.rpi_kms.hw_flips` 是換頁次數,`hw.rpi_kms.hw_errors` 應為 0。
- 換頁於 2027-01-01 在實機測過(`RPI5-NODEBUG`、一台螢幕、HDMI1、1920×1080):`kmstest` 87 項通過;連續 600 張為每秒 60.0 張,沒有漏掉更新;移動的白線沒有斷裂;桌面正常;結束後文字畫面會回來。插拔偵測關閉與開啟時,拔插、關閉螢幕電源、切換輸入來源後畫面都自己回來,`hw_errors` 為 0,開啟時 `labwc` 沒有重開。除錯器、panic 與各種故障的退回只在 VM 以模擬的硬體測過。
- 切換解析度(`hw.rpi_kms.modeset=1`,預設關閉,需要 `hw.rpi_kms.vblank=1`,載入前用 `kenv` 設定):開機時是 1920×1080、60 Hz 才能用,程式可以在 1920×1080 與 1280×720 之間選。由韌體切換,驅動再讀硬體狀態確認;每次一秒多,螢幕另外會黑幾秒。失敗時回到 1920×1080,並回報錯誤。程式結束後文字畫面一定回到 1920×1080。在 1280×720 時 panic 或進入除錯器,只看得到文字畫面最下面的部分,右邊也會被切掉。`hw.rpi_kms.mode_changes` 是切換次數,`hw.rpi_kms.mode_errors` 應為 0。桌面沒有內附切換工具,要另外安裝 `wlr-randr`。
- 切換解析度時 HDMI 音訊會暫停,換好後用新的時脈繼續播放,需要同時更新核心(音訊驅動在核心裡)。**舊核心搭配新的 `rpi_kms` 模組時,切換期間不要播放聲音。**
- 切換解析度於 2027-01-01 在實機測過(desktop-15 的 `RPI5-NODEBUG` 核心加上測試模組、一台螢幕、HDMI1):切換 68 次沒有失敗,每次 1.3 到 1.4 秒;兩種解析度的 `kmstest` 各 87 項通過,連續 900 張都是每秒 60.0 張,沒有漏掉更新;移動的白線正常;在 1280×720 強制結束程式後,文字畫面完整回來,登入畫面正常。測試模組和原始碼只差一處:卸載時用固定的等待代替舊核心沒有的函式。切換失敗的退回、在 1280×720 時的除錯器與 panic 只在 VM 以模擬的硬體測過;在桌面裡切換還沒有在實機測過。
- 硬體游標(`hw.rpi_kms.cursor=1`,預設關閉,需要 `hw.rpi_kms.vblank=1`,載入前用 `kenv` 設定):最大 64×64,由顯示硬體疊在畫面上,移動時不必重畫影像。驅動使用韌體顯示清單裡的空格;找不到空格或格式不同時不提供游標,桌面會照舊自己畫。使用中失效時改把游標畫進每張影像,桌面不會停住。wlroots 每次移動游標仍會送出一張影像,所以影像複製的次數不會減少。`hw.rpi_kms.cursor_writes` 是改動次數,`hw.rpi_kms.cursor_errors` 應為 0。
- 硬體游標於 2027-01-01 在實機測過(desktop-15 的 `RPI5-NODEBUG` 核心加上測試模組、一台螢幕、HDMI1、1920×1080):`kmstest` 95 項通過;游標移動時連續 900 張與 1800 張都是每秒 60.0 張,沒有漏掉更新,游標錯誤為 0;肉眼看畫面正常。桌面(SDDM 登入後的 labwc)使用 120 秒,游標改動 908 次、換頁 1015 次,錯誤都是 0,移到螢幕邊緣、游標形狀改變與拖動視窗都正常。失效後改畫進影像,以及除錯器中斷時隱藏游標,只在 VM 以模擬的硬體測過。
- 換頁、切換解析度、硬體游標與切換時的 HDMI 音訊,於 2027-01-01 與 01-02 在實機的 desktop-17 用同一台螢幕一起測過,錯誤次數都是 0:

  | 核心與接孔 | `kmstest`(1920×1080、1280×720) | 切換 52 次 | 游標在兩種解析度移動 1627 次 | 播放聲音時切換 2 次 |
  |---|---|---|---|---|
  | `RPI5-NODEBUG`、HDMI1 | 各 95 項通過 | 通過 | 每秒 60.0 張 | 切換後都有聲音 |
  | `RPI5`、HDMI1 | 各 95 項通過 | 通過 | 每秒 60.0 張 | 通過,聲音沒有另外確認 |
  | `RPI5-NODEBUG`、HDMI0 | 各 95 項通過 | 通過 | 每秒 60.0 張,肉眼看正常 | 切換後都有聲音 |

  `RPI5` 核心沒有出現鎖順序或記憶體的警告。HDMI0 測完後桌面操作正常。
- 螢幕資訊:載入時請韌體讀 EDID,提供型號與實際尺寸給桌面;`dmesg` 只顯示接孔、廠商與型號代碼、尺寸,不顯示序號。讀不到時尺寸為 0,其他功能不變。
- 插拔偵測(`hw.rpi_kms.hotplug=1`,預設關閉):只看韌體開機時選的那個接孔,換到另一個接孔仍然沒有畫面。有些螢幕關機或切換輸入來源時也會像是被拔掉。無法安全讀取暫存器時視為一直接著。
- 螢幕資訊與插拔偵測於 2026-12-31 在實機測過(`RPI5-NODEBUG`、一台螢幕、HDMI1):型號與尺寸正確,`kmstest` 87 項通過;拔掉與插回各偵測到一次,插回後約 5 秒畫面自己恢復,`labwc` 沒有重開,視窗還在。關閉螢幕電源與切換輸入來源於 2027-01-01 和換頁一起測過。插拔偵測還沒有在 HDMI0 與 `RPI5` 核心測過。
- 程式使用螢幕時,console 不會更新,請用 SSH 登入操作;程式結束後 console 會自動重畫。核心 panic 或進入除錯器(DDB)時,螢幕會改為顯示文字(2026-12-27 加入;panic 已在實機的桌面執行中確認,DDB 只在 VM 測過)。
- 測試程式:`src/tools/tools/v3dtest/kmstest.c`,以及 `mesa-rpi5/` 的 `kmsgles.c`(Mesa)與 `kms-test.sh`。說明:`man 4 rpi_kms`。

### 登入畫面與桌面(`rpi5-desktop`)

用 `-P` 做的映像有圖形登入畫面(官方套件 `sddm`)。選帳號、輸入密碼後進入 `labwc` 桌面,登出後回到登入畫面。2026-12-28 在板子上用 GPU 測過,正常;失敗時的處理於 2026-12-31 在板子上以模擬的失敗測過(見「實機測試結果」的 desktop-13)。預設不啟動。

套件在做映像時加入(需要 QEMU,見 [specs/ab-update.md](specs/ab-update.md) 的「官方套件」):

```sh
rpi5-ab/packages.py fetch ../../../packages-desktop     # 約 470 MB;改過 packages.list 要再執行
./build-image.sh -A -P ../../../packages-desktop -K RPI5-NODEBUG -k ~/.ssh/id_ed25519.pub
```

在板子上以 root 執行(`freebsd` 換成你的帳號):

```sh
passwd freebsd                  # 用金鑰登入的帳號沒有密碼,要先設定
rpi5-desktop enable freebsd     # 允許這個帳號,並在每次開機時啟動
rpi5-desktop try                # 現在就啟動一次
rpi5-desktop status             # 狀態與最後的訊息,記錄在 /var/log/rpi5-login.log
rpi5-desktop stop               # 結束登入畫面和桌面裡的所有程式
rpi5-desktop disable            # 開機時不再啟動
```

第一次請從 SSH 操作,先只用 `try`,正常後再重新開機。只想試一次而不在開機時啟動,用 `pw groupmod video -m freebsd` 代替 `enable`。

- **帳號:** 登入畫面只列出 `video` 群組裡的一般使用者,沒有 root。這個群組可以使用螢幕與 GPU,也能經由 `seatd` 使用鍵盤,從 SSH 登入時也一樣,所以可能讀到別人在螢幕前輸入的內容,只加入信任的帳號。空密碼的帳號任何人都能登入,`enable` 會提出警告。顯示的名稱用 `pw usermod 帳號 -c "名稱"` 修改。
- **SSH 也會接受這個密碼。** 請設定不容易猜的密碼。要維持只能用金鑰,在 `/etc/ssh/sshd_config` 加一行 `KbdInteractiveAuthentication no`,在 `/etc/keep.list` 加一行 `/etc/ssh/sshd_config`,再執行 `rpi5-etc save` 與 `service sshd restart`。之後更新系統時會一直沿用這份檔案。
- **GPU:** 啟動時會載入 `v3d` 與 `rpi_kms`(載入時曾經卡死過,見「DRM render node」)。登入畫面用 GPU 失敗一次後改用 CPU 繪圖;要一開始就用 CPU,在 `rc.conf` 加上 `rpi5_desktop_greeter="software"`。登入後的桌面仍然用 GPU,沒有 GPU 時才用 CPU。
- **失敗時:** 登入畫面消失 20 秒後會重新啟動,失敗三次就停止並回到文字畫面。開機後畫面維持 30 秒才算成功;連續兩次開機沒有成功(例如當機),第三次就不再啟動,用 `rpi5-desktop try` 可以重試。
- **文字畫面:** 仍然可以使用,`Ctrl+Alt+F1` 切換過去,`Ctrl+Alt+F9` 回到登入畫面,`Ctrl+Alt+F10` 回到桌面。SSH 不受影響。
- **電源:** 登入畫面右上角可以重開機和關機,不需要密碼。
- **桌面設定:** `labwc` 用使用者自己的 `~/.config/labwc/`。沒有 `autostart` 時會開一個終端機。在桌面按滑鼠右鍵開啟選單(終端機、相機),選 Exit 登出。
- **中文輸入(desktop-17 起放進映像):** 登入後自動執行 `gcin` 與 `gcin-wayland`,登出時一起結束。Ctrl+空白鍵切換中英文,右鍵選單的 Chinese Input 開啟設定。不要自動執行時,建立空檔案 `~/.config/rpi5-desktop/no-input-method` 後重新登入。Wayland 程式經 `gcin-wayland`,X11 的 GTK3、GTK4、Qt5、Qt6 程式經 gcin 的模組(等於 port `gcin-gtk3`、`gcin-gtk4`、`gcin-qt5`、`gcin-qt6`),其他 X11 程式經 XIM。環境變數由 `rpi5-desktop-session` 設定。
  - 製作:在 Mac 執行 `rpi5-desktop/build-gcin.sh`,再到 FreeBSD arm64 執行它做出的 `gcin/tables.sh`,得到 `gcin.txz`。Qt 模組要先在 FreeBSD 執行 `moc`,見腳本開頭的說明;沒有做這一步時,`gcin.txz` 不含 Qt 模組。GTK4 與 Qt5 模組另外需要官方套件 `gtk4`、`qt5-gui`、`qt5-core`、`qt5-buildtools` 與相依套件(22 個,41 MB),只用來編譯,不放進映像,目錄是腳本的第四個參數。放在 `rpi5-test-kernel/gcin.txz` 時,`build-image.sh -P` 會放進映像;沒有這個檔案時,映像沒有中文輸入。字型是套件 `noto-sans-tc`。
  - gcin `e10af1fe828` 要先修九處才能用:
    - `set_no_focus()` 沒有設定視窗類型,`labwc` 把鍵盤焦點交給 gcin 的組字視窗,打第一個注音後按鍵就不再進入程式。
    - `gcin-wayland.c` 的 `TI_HINT_SENSITIVE_DATA`、`TI_PURPOSE_PASSWORD`、`TI_PURPOSE_PIN` 應為 `0x80`、8、9,否則密碼欄的按鍵也會送到 gcin。
    - `gcin-endian.h` 在 FreeBSD 誤判為大端序,程式設定的旗標傳不到 gcin,組字與候選字因此在螢幕左上角再出現一次。
    - `gcin-wayland` 比 gcin 早啟動時,把還沒連上當成已經連上,旗標也會遺失。
    - `gcin-tools.cpp` 少了 `<sys/wait.h>`,不能編譯。
    - GTK3 模組在 FreeBSD 上略過把按鍵轉成文字的步驟,X11 程式的英文字母會不見。
    - Qt 模組只認得標示「隱藏文字」的密碼欄,Qt Quick 的密碼欄只標示「敏感資料」,因此仍會輸入中文。
    - GTK4 模組沒有檢查密碼欄。
    - `gcin-user-setup` 複製詞庫給使用者時保留唯讀的權限,映像裡的檔案是 `0444`,gcin 因此改用空的詞庫,「工程」會變成「工成」。
  - 不要設定 `GTK_IM_MODULE`:GTK3 在 X11 也會照清單選到 `wayland`,連英文都不能輸入。GTK3 改用我們的模組清單 `/usr/local/lib/gcin/immodules.cache`,X11 程式預設用 gcin。
  - 2027-01-01 在 VM 以修好的 gcin 測過:在 `foot`、GTK3、GTK4、Qt6 程式(各有 X11 與 Wayland)與 Qt5 程式(只有 X11)輸入「工程」、密碼欄不經過 gcin、倉頡、選字、長按按鍵、XIM(`C.UTF-8` 與 `zh_TW.UTF-8`)、關閉自動執行、gcin 結束後仍能輸入英文、登出後沒有留下程式。
  - 2027-01-01 在實機的 desktop-16 以測試包測過:GTK3 與 Qt6 程式(各有 X11 與 Wayland)輸入中文、X11 的密碼欄不經過 gcin、候選字的位置正常。GTK4 與 Qt5 只在 VM 測過。
  - 2027-01-01 在實機的 desktop-17 測過:更新成功並自動確認。Xwayland 用 GPU 繪圖時,`gcin-tools` 的視窗有黑色區塊,切換中英文會卡;改用 CPU 繪圖(`XWAYLAND_NO_GLAMOR=1`)後兩者都正常。當時 `dev.v3d.0` 沒有失敗的工作、位址錯誤或重設,原因還不明;VM 沒有 GPU,測不到。
  - 因此 `rpi5-desktop-session` 與 `desktop.sh` 預設讓 X11 程式用 CPU 繪圖,Wayland 程式不受影響。desktop-17 還沒有這個預設,要自己在 `~/.config/labwc/environment` 寫入 `XWAYLAND_NO_GLAMOR=1` 再重新登入。
  - 更新到 desktop-17 之前,先在 desktop-16 以測試包的 `test.sh remove` 還原。不要在 desktop-17 執行它:檔案清單在兩份系統共用的 `/data`,它會刪掉映像裡的中文輸入。
  - 沒有測過 Wayland 的 Qt5 程式,那需要套件 `qt5-wayland`。
- 啟動後才用 `enable` 加入的帳號,要 `stop` 再 `try`,或重新開機後才會列出。
- 登入畫面不能和下面的 `desktop.sh` 同時使用,也不要設定 `sddm_enable`。
- 其他 SDDM 設定寫在 `/usr/local/etc/sddm.conf`。`/usr/local/etc` 在記憶體裡,要保留的檔案請加到 `/etc/keep.list`。

### 手動啟動桌面(`mesa-rpi5/desktop.sh`)

合成器用官方套件(`cage` 0.3.1 是一個全螢幕終端機,`labwc` 0.20.3 是有視窗的桌面),但用環境變數換成我們的 Mesa 與 libdrm,因為官方的 Mesa 沒有 `v3d` 驅動。不取代任何檔案,也不啟用服務。需要螢幕與 USB 鍵盤。

A/B 系統的映像已經有這些套件。只有一份系統的映像則在板子上安裝:

```sh
sh /usr/local/rpi5-gpu/desktop.sh list    # 只列出要安裝的套件(145 個,下載 411 MiB,安裝後約 3 GiB)
pkg install -r FreeBSD-ports cage labwc foot seatd dejavu
```

然後從 SSH 以 root 執行:

```sh
cd /usr/local/rpi5-gpu
sh desktop.sh check freebsd      # 應為 0 missing
sh desktop.sh cage freebsd       # 最多 120 秒
sh desktop.sh labwc freebsd      # 最多 600 秒;TIME=0 不限時間
sh desktop.sh stop
```

核心 `RPI5` 有除錯檢查,會比較慢;要順暢請用 `RPI5-NODEBUG`。

- 有寫使用者名稱時,合成器與桌面裡的程式都以該使用者執行,只有 `seatd` 是 root。兩個 `/dev/dri` 裝置在執行期間屬於該使用者,結束後還給 root。不寫名稱就全部以 root 執行。
- 合成器結束時,從桌面啟動的程式也會一起結束。
- 桌面裡使用 EGL 的程式會自動用 GPU,OpenGL 與 OpenGL ES 都行,從終端機或選單啟動都一樣,例如 `wlgl`(桌面版 OpenGL)或 `wlgles`(OpenGL ES)。做法是 `desktop.sh` 讓合成器和它啟動的程式共用同一組環境變數,由套件 `libglvnd`(桌面套件已包含)載入我們的 Mesa;系統檔案不變,離開桌面就沒有作用。最高到 OpenGL 3.1 與 OpenGL ES 3.0。
- 需要 OpenGL 3.2 以上、OpenGL ES 1,或在 X11 上使用 EGL 的程式會無法啟動,請用 `cpu-run 程式` 啟動,它就只用官方的 Mesa。X11 不支援 GPU,請讓程式改用 Wayland(例如 `SDL_VIDEODRIVER=wayland`、`QT_QPA_PLATFORM=wayland`)。
- 桌面之外(例如從 ssh)仍要用 `bin/gpu-run 程式`。
- 桌面在 `ttyv8` 執行,執行期間主控台不繪圖。核心 panic 或進入除錯器(DDB)時,螢幕會改為顯示文字(2026-12-27 加入;panic 已在實機的桌面執行中確認,DDB 只在 VM 測過)。
- 記錄在腳本旁的 `desktop-log/`;唯讀的 A/B 系統則在 `/var/log/rpi5-desktop/`。

## Hailo-8 AI 加速卡(`hailo`)

驅動可以載入韌體、讀取晶片資訊與溫度,並提供 `/dev/hailo0` 給 Hailo 的工具 `hailortcli` 與函式庫 HailoRT 查詢晶片和執行模型(DMA)。載入、重新載入韌體、卸載驅動與 sysctl 已在實機測過。`hailortcli` 在實機能找到卡片,並透過 `/dev/hailo0` 與韌體來回通訊(2026-12-28,`measure-power`);其他子命令與錯誤處理只在 QEMU 用模擬的裝置測過。

韌體不是自由軟體,授權限制再散布,所以映像和原始碼都不包含,也**不要放進公開的映像或 repo**。請先看過[授權](https://hailo-hailort.s3.eu-west-2.amazonaws.com/Hailo8/4.24.0/FW/LICENSE),再自行下載 [`hailo8_fw.4.24.0.bin`](https://hailo-hailort.s3.eu-west-2.amazonaws.com/Hailo8/4.24.0/FW/hailo8_fw.4.24.0.bin)(156,080 位元組)。驅動依 4.24.0 版的 Linux 驅動寫成;更舊的韌體訊息格式不同,會被拒絕,更新的版本未確認。

以 root 在板子上安裝並載入(韌體檔已在目前的目錄):

```sh
mount -uw /                        # 只有 A/B 系統需要
mkdir -p /boot/firmware
cp hailo8_fw.4.24.0.bin /boot/firmware/hailo8_fw.bin
mount -ur /                        # 只有 A/B 系統需要
kldload hailo
sysctl dev.hailo.0
```

- 不會自動載入,開機後要自己執行 `kldload hailo`。等實機確認穩定後再改。
- A/B 系統更新時會把這個韌體檔帶到新的系統。執行更新的是板子上原有的 `rpi5-ab`,所以要從有 `/usr/local/share/rpi5-ab/firmware.list` 的系統開始更新才有效;從更早的系統更新過來時,還要再放一次。
- 沒有韌體或載入失敗時驅動仍會留著,訊息在 `dmesg | grep hailo`。放好檔案後用 `sysctl dev.hailo.0.load=1` 重試。
- 核心會把讀過的韌體檔留在記憶體,所以**換掉已讀過的檔案後要重新開機**才會用新的。
- 韌體載入中不能卸載驅動(`Device busy`),等它完成再試。
- `kldunload hailo` 之後韌體仍在晶片裡執行;再次載入時會先重設晶片。
- 驅動會開啟這張卡的 bus mastering(MSI 中斷需要)。Pi 5 沒有給它用的 IOMMU,所以卡上的韌體理論上能存取全部記憶體。

| sysctl(`dev.hailo.0.`) | 說明 |
|---|---|
| `chip`、`firmware`、`firmware_core` | 晶片型號、兩顆 CPU 的韌體版本。韌體沒有執行時是空的 |
| `board`、`product`、`part_number`、`serial_number` | 卡片資訊,有些卡片的欄位是空的。公開輸出前請移除序號 |
| `temperature`、`temperature1` | 兩個溫度感測器 |
| `load` | 寫入 1 重新載入韌體 |
| `interrupts`、`lost_msi` | 中斷次數;`lost_msi` 不是 0 表示晶片有回應但 MSI 沒送到,是 PCIe 中斷的問題 |
| `fw_timeouts`、`fw_errors`、`reset_count` | 韌體等待逾時次數、韌體回傳錯誤次數、對晶片發送軟重設的次數(2026-12-30 新增)。同日在實機寫入 `load=1` 後,`reset_count` 從 0 變成 1,另外兩項維持 0;逾時與錯誤的計數還沒有在實機觸發過 |
| `notifications` | 韌體送出的通知數。驅動保留最後一則,給開啟 `/dev/hailo0` 的程式讀取 |
| `channels` | 晶片上正在執行的 DMA 通道,每個位元代表一個;沒有模型在執行時應為 0 |
| `transfers` | 程式啟動過的 DMA 傳輸數 |
| `pinned`、`buffers`、`lists` | 目前借給卡片使用的記憶體分頁數、緩衝區數與描述子清單數。沒有程式使用時應為 0 |
| `network_resets` | 韌體回報已停止、但仍有通道在執行,驅動請韌體再停一次的次數 |
| `forced_stops` | 程式結束後 DMA 沒有正常停止、驅動只好重設晶片的次數 |
| `channel_stops` | 重設晶片後仍有通道在執行,驅動直接停止那些通道的次數 |

`/boot/loader.conf.local` 的 `hw.hailo.load=0` 會讓驅動載入時不碰韌體。

### `/dev/hailo0` 與 `hailortcli`

`/dev/hailo0` 只有 `root` 能開啟,ioctl 介面和 HailoRT 4.24.0 相同,定義在 `sys/dev/hailo/hailo_ioctl.h`。HailoRT(MIT,部分標頭檔是 GPL-2.0)不在這個 repo 裡,`hailortcli` 與 `libhailort` 要另外修改與編譯。函式庫要求驅動版本和自己完全相同。

```sh
hailortcli scan
hailortcli fw-control identify             # 加上 --extended 顯示更多
hailortcli measure-power                   # 單次量測,卡片要有電流感測器,否則顯示 UNSUPPORTED_DEVICE
hailortcli fw-logger /tmp/hailo.log.bin    # 韌體的記錄檔,是二進位格式
```

- 驅動只放行查詢與執行模型需要的請求。更新韌體、寫入快閃記憶體、直接存取晶片的記憶體與重設都會得到 `HAILO_NOT_SUPPORTED`。要重設請用 `sysctl dev.hailo.0.load=1`。
- 連續功耗量測(`measure-power --duration`)也不放行:依 Hailo 的說明,量測期間會關閉卡片的過電流保護,程式若中途被結束就不會恢復。
- 有程式開啟 `/dev/hailo0` 時不能卸載驅動(`Device busy`)。
- `hailortcli` 會在目前的目錄寫 `hailort.log`;設定環境變數 `HAILORT_LOGGER_PATH=NONE` 可關閉。

### 執行模型(DMA)

2026-12-28 在實機(`RPI5-NODEBUG`)測過 `shortcut_net`(輸出等於輸入,逐位元組比對)與 `resnet_v1_18`(影像辨識,答案正確)。錯誤處理(韌體不回應、強制重設、記憶體上限等)只在 QEMU 用模擬的裝置測過。兩個模型交替執行 60 分鐘也通過,期間讀取的檔案內容不變;更長的時間、兩個以上的模型未測。

2026-12-30 在實機反覆以 `kill -9` 結束交替執行兩個模型的程式,第 3 次後卡片停用:韌體回報已停止,但第 2 與第 16 號通道仍在執行(兩者都還沒有傳輸),重設晶片也沒有清掉。第二次測試在第 48 次出現相同情況,當時的驅動試了 PCIe 功能重設(FLR),結果卡片從 PCIe 上消失(設定空間全部讀到 `ffffffff`),所以不使用 FLR。現在的做法是重設晶片讓韌體停下,再直接停止殘留的通道,最後自動重新載入韌體。同日在實機以 `kill -9` 結束程式 200 次,其中 2 次(第 127 與 164 次)碰到這個情況:請韌體重設網路與重設晶片都不夠,直接停止通道後恢復,`network_resets`、`forced_stops`、`channel_stops` 各為 2。200 次之後模型的輸出全部正確,沒有殘留的記憶體。2026-12-31 在 desktop-14 再測 200 次,其中 3 次碰到這個情況,晶片每次都回應重設,之後模型的輸出正確,三個計數各為 3,`fw_timeouts` 為 0。「重設沒有回應時停用卡片」與計數繞回的處理只以模擬測過,實機還沒有遇到。

2026-12-31 加上「傳輸沒做完就不算停止」後,在實機再測 200 次:第 164 次碰到相同情況(三個計數各為 1),直接停止通道後恢復,模型的輸出全部正確,沒有殘留的記憶體。停止時傳輸沒做完、以及自動重新載入韌體時剛好休眠或手動載入,只在虛擬機以模擬卡測過。同日以修改前的模組(正常傳輸的程式相同)交替執行兩個模型 180 分鐘,同時反覆讀取檔案:影格全部正確,沒有逾時、錯誤或漏掉的中斷,驅動的記憶體全部歸還,溫度約 44 到 48 °C。2027-01-02 在 desktop-17 用同樣的方式執行 240 分鐘,結果相同:影格全部正確,沒有漏掉的中斷或強制重設,結束後沒有殘留的鎖定記憶體,可用記憶體沒有持續減少,溫度最高 47.2 °C。

**第一次執行前請先備份。** 這張卡能以 DMA 存取全部記憶體,而 Pi 5 沒有給它用的 IOMMU:驅動有錯、韌體有錯或模型有惡意時,都可能寫壞別的程式或檔案系統的資料。只執行信任來源的模型檔(HEF)。

```sh
hailortcli run model.hef --frames-count 100   # 送出亂數資料,不檢查結果是否正確
```

- 一次只有一個程式能使用 DMA;第二個會得到「裝置使用中」的錯誤。查詢類的命令仍可同時使用。
- 有程式使用 DMA 時,不能用 `sysctl dev.hailo.0.load=1` 重新載入韌體(`Device busy`)。
- 程式結束(包括被 `kill -9`)時,驅動先通知韌體停止,確認後才把記憶體還給系統。韌體回報已停止、但仍有通道在執行時,驅動請韌體重設網路後再停一次(`network_resets`)。仍停不下來或韌體沒有回應時,先重設晶片(`forced_stops`),通道還在執行就由驅動直接停止(`channel_stops`),之後自動重新載入韌體。重設期間其他程式會得到「裝置使用中」的錯誤。
- 連重設也無法確認停止,或卡住的通道還有沒做完的傳輸時,驅動會保留那些記憶體、關閉卡片的 bus mastering,並拒絕再使用這張卡,直到重新開機。
- 借給卡片的記憶體上限是全部記憶體的一半,用 `sysctl hw.hailo.max_pinned`(單位是分頁,0 為預設)調整。
- 還沒有:時間戳記(延遲量測)、dma-buf、程式由驅動配置的連續記憶體。
- 卡片輸出期間,它寫入的每個記憶體分頁整頁都屬於卡片;程式同時在同一頁寫別的資料可能會遺失。

## 監控

```sh
sysctl dev.rpi_throttle.0    # 欠壓、降頻、實測時脈、板號
sysctl dev.rpi_pmic.0        # 各路電壓、電流(溫度需要夠新的韌體)
sysctl dev.rpi_fan.0         # 風扇轉速與溫度門檻
sysctl dev.cpu.0.freq        # 設定的 CPU 時脈
sysctl dev.rp1_adc.0         # RP1 類比輸入與晶片溫度(未校正)
sysctl dev.pcib | grep link  # PCIe 連線速度與寬度
```

`rpi5-stress.sh`(以 `root` 執行)會讓 4 核心滿載 90 秒,每 10 秒列出時脈、溫度、風扇與供電狀態。

`rpi5-gpu-temp.sh`(以 `root` 執行,約 30 分鐘)讓 GPU 長時間滿載,最後加上 4 顆 CPU,記錄溫度、風扇、時脈與降頻狀態;達到 85 °C 會自動停止。

`dev.cpu.0.freq` 是要求的時脈,實際值看 `dev.rpi_throttle.0.clock.arm`。

手動固定風扇轉速時,若溫度到達最高門檻或讀不到溫度,驅動仍會強制全速。

## 更新到新的 freebsd-src

1. 用 merge 併入官方的 `main`,見 [README.md](../README.md)。即使沒有文字衝突,也要看兩邊都改過的檔案。
2. 最可能衝突的檔案:`dev/cadence/if_cgem.c`、`dev/usb/controller/dwc3/dwc3.c`、`arm64/arm64/busdma_bounce.c`、`conf/files.arm64`。
3. 重新編譯 `RPI5`、`LINT` 和 armv7 `GENERIC`,因為部分驅動與 Pi 3/4 共用。

## I2S 音訊與 bhyve

### RP1 I2S 音訊(`rp1_i2s`、`rp1_clk`)

- 立體聲播放,適合不需要另外設定的 DAC(例如 PCM5102A)。還不支援需要 I2C 設定的 DAC、錄音與 DMA。
- 取樣率 32、44.1、48、88.2、96 kHz,16 或 32 位元。位元時脈來自 RP1 的音訊 PLL,48 kHz 和 44.1 kHz 兩個系列都是準確值。
- 預設關閉。把 `boot-rpi5/overlays/rpi5-i2s.dtbo`(原始檔 `rpi5-i2s.dtso`)放進 FAT 分割區的 `overlays/`,並在韌體的設定加上 `dtoverlay=rpi5-i2s`(見「可調項目」)。A/B 系統的 FAT 分割區在更新時會重寫,所以做映像前就要把 `.dtbo` 放進 `boot-rpi5/overlays/`。這份韌體的裝置樹沒有 `dtparam=i2s`。腳位是 GPIO 18(BCLK)、19(LRCLK)、21(DOUT)。
- `dmesg` 應出現 `RP1 DesignWare I2S controller` 與新的 `pcm` 裝置。`dev.rp1_i2s.0.overruns` 應維持 0。
- **尚未實機測試。** 只用依暫存器規格寫的模型,逐一比對送出的每個取樣。

### bhyve 虛擬機(`vgic_v2`)

- 讓 `vmm` 可以在 Pi 5 的 GIC-400 上執行虛擬機,每台最多 8 個 vCPU。載入方式是 `kldload vmm`,`dmesg` 應出現 `Virtual GIC v2`。
- 需要用同一份原始碼編譯的核心、`vmm.ko`、`libvmmapi` 與 `bhyve`;舊的 `bhyve` 不認得 GICv2。
- 只支援 4 KB 分頁的核心。
- 已在 Pi 5 實機測試,見「實機測試結果」。
- 虛擬機需要自己的開機韌體(`bootrom`),映像裡沒有附。測試用的是直接啟動核心的小型啟動碼。
- 另外在 QEMU 測過:GICv2 主機(Cortex-A76 與 A72)裡執行 FreeBSD 虛擬機,包含 1、4、8 個 vCPU、重新開機、強制銷毀、重複載入 `vmm`,並用一個專門的測試程式檢查中斷行為。GICv3 主機也重測過。

## 還沒有的功能

- **顯示與 3D 加速的其他部分:** 1920×1080 與 1280×720 以外的解析度(例如 4K)、插拔後換接孔或換解析度、atomic、Vulkan 的效能查詢(Vulkan 的清除畫面、視窗顯示與三角形繪圖已通過),以及 X11(GLX)程式的 OpenGL。
- **相機的其他部分:** ISP、其他型號的感光元件。
- **Hailo-8 的運算:** 韌體不回應、停止時仍有沒做完的傳輸,以及超過 240 分鐘的執行,尚未在實機測過。
- **USB-C 裝置模式(gadget)。** 尚未確認硬體路徑可行。
- **CM5 的 eMMC HS200、RP1 PIO。** 需要實機才能開發。
