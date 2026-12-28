# 整套系統的 A/B 線上更新

狀態:已開立(2026-12-27),第 1 階段完成(2026-12-28,`tryboot` 在板子上成立),第 2、3 階段在虛擬機完成,並在板子上更新、退回成功(2026-12-28)。參考 [Nerves](https://github.com/nerves-project/nerves_system_rpi5) 在 Pi 5 上的做法(2026-12-27 查閱)。標示「待證實」的項目都還沒有在板子上試過。

## 問題

- 更新 FreeBSD 本身的程式、U-Boot、loader 或韌體檔案,目前只能重寫 SD 卡,設定和資料也跟著消失。
- `rpi5-update` 用 `nextboot` 試用新核心,但其他檔案只有一份,要在原地替換。所以替換後第一次開機失敗時,得靠 `rc` 裡的服務把檔案換回來;早於 `rc` 的問題救不了。

根本原因是系統只有一份,正在用的和要更新的是同一份。

## 目標

- 更新整個系統:韌體檔案、U-Boot、loader、核心、FreeBSD 的程式,以及我們加的檔案。
- 更新時寫到沒有在用的那一份,任何時候斷電都不影響正在用的那一份。
- 新版只試用一次;沒有被確認,下一次重開就回到舊版。
- 設定和資料不隨更新改變。

現有的 `rpi5-update` 做到了第三點,但只更新核心、模組和附加檔案,而且其他檔案是在原地替換。它先繼續使用,A/B 完成後取代它。

## 不做什麼

- 不做更新伺服器、多台裝置的管理。
- 不更新 EEPROM 裡的開機程式。
- 不支援 Pi 4 / CM4 與 NVMe 根目錄,完成 SD 卡的版本後再評估。
- 不在這個 change 裡改動 `rpi5-update` 的行為。
- 不移植 `fwup`;只參考它的流程。

## Nerves 在 Pi 5 上怎麼做

- 不用 U-Boot,用 Raspberry Pi 開機程式本身的 `autoboot.txt` 和一次性的 `tryboot` 旗標。
- `autoboot.txt` 在一個小的共用 FAT 分割區,內容是 `[all]` 的 `tryboot_a_b=1`、`boot_partition=2`,以及 `[tryboot]` 的 `boot_partition=3`。
- 更新程式(`fwup`)寫入另一份,以 `reboot "0 tryboot"` 重開。旗標在韌體啟動前就被清除,所以當機或斷電後會回到預設的那一份。
- 新版正常後,應用程式呼叫 `validate`,這時才改寫 `autoboot.txt`。沒有確認以前拒絕下一次更新。
- 根目錄唯讀,資料在另外的分割區。更新檔可以用 Ed25519 簽章,可以經由 SSH 或 NervesHub 傳送。

## 在 FreeBSD 上的設計

### 分割區(MBR)

| 分割區 | 內容 | 更新時 |
|---|---|---|
| 1,FAT,64 MiB | 只有 `autoboot.txt` | 只在確認時改這一個檔案 |
| 2,FAT,128 MiB | 開機檔案 A:`config.txt`、裝置樹、U-Boot、`bootaa64.efi`、`loader.env` | 寫入沒在用的那份 |
| 3,FAT,128 MiB | 開機檔案 B | 同上 |
| 4,FreeBSD slice | `a` 系統 A、`b` 交換空間(也放當機記錄)、`d` 系統 B、`e` 資料 | 系統 A、B 輪流;資料不動 |

- 映像只含 1 到 3 和 `a`。第一次開機時把 slice 擴大到整張卡,再建立 `b`、`d`、`e`。
- `a` 和 `d` 各 6 GiB,小卡則各佔 slice 的 35%(2026-12-28 前做的映像是 40%)。有桌面套件的系統約 3.9 GiB。檔案系統只做到內容的大小,因為唯讀,不需要擴大。
- 交換空間為卡的 10%,最多 4 GiB。

### 每一份怎麼找到自己的系統

- 每份 FAT 都有兩個 U-Boot:`u-boot-a.bin` 只從 `mmc 0:2`、`u-boot-b.bin` 只從 `mmc 0:3` 載入 `bootaa64.efi`,不掃描,也不啟動 USB。`config.txt` 的 `kernel=` 選其中一個。兩份 FAT 只差這一行和 `loader.env`。
- `efi/freebsd/loader.env` 設定:`rootdev`(loader 讀核心的分割區)、`vfs.root.mountfrom`(核心掛載的根目錄)、`rpi_slot`(`a` 或 `b`)。只能寫 `名稱=值`,不能有註解或空白。
- 用分割區名稱(`mmcsd0s4a`、`mmcsd0s4d`),不用檔案系統標籤:同一份映像寫到兩邊時標籤會相同。

### 試用失敗一定要重開

旗標在開機一開始就清除,所以只要重開就會回到舊版。板子上不能打字,停在任何提示符都等於當住:

| 停住的地方 | 做法 |
|---|---|
| U-Boot 找不到 loader | `bootcmd` 最後是 `reset` |
| loader 找不到核心,停在 `OK` | `boot_fail_reset=10`(新增,`stand/common/interp.c`) |
| 核心找不到根目錄,停在 `mountroot>` | `vfs.mountroot.noask=1`(新增,`sys/kern/vfs_mountroot.c`),改成 panic |
| 除錯核心 panic 後停在除錯器 | `debug.debugger_on_panic=0` |
| panic 後的倒數被空接序列埠的雜訊中斷 | `kern.panic_reboot_wait_time=0`,不等按鍵 |
| 核心當住 | 硬體 watchdog(`vendor.conf`) |
| 關機途中當住 | `watchdogd -x 180`。這個選項在 FreeBSD 沒有作用,已修正 `watchdogd` 和 `bcm2835_wdog.c`;還沒有在板子上試 |
| `rc` 停在某個服務 | 試用開始 15 分鐘後重開(`rpi5-ab deadline`,由 `early` 啟動) |

### 唯讀系統、設定與資料

沿用 NanoBSD 的做法,用 FreeBSD 內建的 `rc.initdiskless`(檔案在 `rpi5-ab/`):

- 根目錄唯讀,不寫進 `/etc/fstab`。`/firstboot` 和 `growfs` 都不用,因為它們會把根目錄改成可寫。
- `/etc` 是記憶體檔案系統,每次開機從 `/conf/base/etc` 產生,再由 `early` 套用保留的設定。`/usr/local/etc` 是指向 `/etc/local` 的連結。
- `early` 在第一次開機時建立其餘的分割區。資料分割區完成前用另一種類型標示,所以斷電後可以重做,而已經完成的資料分割區**絕不會**被重新格式化,壞掉也不會。
- 資料分割區掛在 `/data`,`/var`、`/home`、`/root` 用 nullfs 指到裡面,平常可寫,更新時不動。
- 系統本身的設定放在 `/etc/defaults/vendor.conf`,不放在 `rc.conf`,因為 `rc.conf` 是使用者的,會保留。
- 保留的清單:`rc.conf`、`rc.conf.local`、`fstab.local`、`wpa_supplicant.conf`、`hosts`、`resolvconf.conf`、手寫的 `resolv.conf`、`hostid`、`machine-id`、`localtime`、`sysctl.conf.local`、SSH 主機金鑰,以及 `/etc/keep.list` 裡使用者自己加的檔案或目錄。自己的掛載點寫在 `fstab.local`,磁碟不在時不會擋住開機。目錄裡的符號連結會保留;檔名有空白的不保留,`rpi5-etc` 會說明。
- 帳號用合併的:root 的密碼、UID 與 GID 1000 到 65532 的帳號和群組,以及這些使用者在系統群組(例如 `wheel`)的成員資格來自保留的檔案,其餘來自新版。
- `rpi5-etc` 把有改變的檔案存到 `/data/etc`:開機完成後、關機時、每 5 分鐘,以及手動執行 `rpi5-etc save`。每個檔案留兩版。
- 不會用壞的內容蓋掉好的:開機時沒有完整還原就完全不存;`rc.conf` 有語法錯誤不存;正在改的檔案等下一次;試用中的系統不存。
- `/root` 裡我們的說明和腳本(`RPI5.md`、`rpi5-*.sh`)會跟著系統更新,自己的檔案不動。
- 資料分割區壞掉或不存在時仍然能開機,用系統的預設設定,`/home` 和 `/root` 唯讀,並在主控台說明。

### 官方套件

`build-image.sh -A -P 目錄` 把 `rpi5-ab/packages.list` 列的官方套件(`labwc`、`cage`、`foot`、`seatd`、`dejavu`)和它們需要的全部放進系統,2026-12-28 時是 146 個,下載 417 MiB。

```sh
rpi5-ab/packages.py list  ../../../packages-desktop   # 只列出要下載的套件與大小
rpi5-ab/packages.py fetch ../../../packages-desktop
./build-image.sh -A -P ../../../packages-desktop -K RPI5-NODEBUG -k ~/.ssh/id_ed25519.pub
```

- **核對:** 套件目錄的簽章用原始碼裡 `share/keys/pkg` 的金鑰檢查,每個套件再和目錄比對。目錄檔留在同一個資料夾,所以之後會做出同樣的內容;刪掉 `packagesite.pkg` 再 `fetch` 就換成新版。
- **安裝:** 在拋棄式的 QEMU 虛擬機裡,由官方的 `pkg` 裝進映像自己的系統,因為套件的安裝程序是 FreeBSD 的程式。只取新增的檔案,不會改到系統原本的檔案,否則建置會停止。結果存成 `installed-*.tar.zst`,套件不變就重用。
- 有些檔名只差大小寫,Mac 的磁碟分不出來,所以檔案以編號存放,由 `makefs` 的 `contents=` 對應。
- **資料庫**在 `/usr/local/share/pkgdb`,唯讀掛在 `/var/db/pkg`。`pkg info`、`pkg check -s` 可以用,`pkg install` 會拒絕。
- 套件在 `/var` 的目錄和字型快取在每次開機時補上(`rpi5_sys`),所以從沒有套件的舊系統更新過來也有。
- 每日檢查裡的 `pkg audit` 要寫入資料庫,因此關掉。要查已知漏洞:`pkg audit -F -f /var/tmp/vuln.xml`。
- **設定:** `/usr/local/etc` 每次開機重新產生。改過的檔案要寫進 `/etc/keep.list` 才會保留,例如 `/usr/local/etc/cups`。
- **卡的大小:** 需要 16 GB 以上的卡;8 GB 只夠沒有套件的系統。安裝更新時 `/data` 要放得下更新檔和解開的內容,約 1.9 GB;不夠時把更新檔放在 USB 磁碟再安裝。
- 套件的服務(`dbus`、`cupsd`、`avahi-daemon` 等)都沒有啟用。

### 試用、確認與退回

`build-image.sh -A` 同時產生更新檔 `<映像>-update.tar`(約 200 MB,有桌面套件時約 920 MB)。放到板子的 `/data` 之後,用 `rpi5-ab`:

| 指令 | 作用 |
|---|---|
| `rpi5-ab install 更新檔` | 核對後寫入沒在用的那份,再從磁碟讀回比對 |
| `rpi5-ab try` | 存好設定,設定一次性旗標後重開 |
| `rpi5-ab status` | 兩份各是什麼、預設是哪份、上次更新的結果 |
| `rpi5-ab rollback` | 把另一份改回預設 |
| `rpi5-ab confirm` / `hold` | 試用中手動確認 / 不要自動決定 |

- **自動檢查:** `/data` 可寫、設定已還原、路由器有回應(沒有路由器時,原本的介面仍有位址)、啟用的 `sshd` 在執行。連續四次通過(約 30 秒)才確認;5 分鐘內做不到就記下原因,重開回舊版。
- **確認之前**核對 `rpi_slot`、`/chosen/bootloader/partition` 與實際掛載的根目錄一致。
- **`autoboot.txt`** 兩種內容長度相同,在一個磁區裡原地改寫;不用改名取代,因為 FAT 會先刪除舊檔。內容不是預期的樣子就拒絕動作。
- **開機設定:** 使用者的內容放在 `config.user.txt` 和 `/boot/loader.conf.local`,更新時帶到新的那份。直接改過 `config.txt` 或 `loader.conf` 時,`install` 會停下來說明。
- 試用失敗的版本保留著,可以再 `try` 一次;從來沒有確認過的版本不能用 `rollback` 變成預設。

## 已決定(2026-12-28)

| 問題 | 決定 |
|---|---|
| 官方套件放哪裡 | 跟著系統一起更新。要增減套件就重做更新檔 |
| `/etc` 怎麼保留 | 固定清單 |
| 系統是否唯讀 | 唯讀 |
| 什麼情況算正常 | 自動檢查後確認,項目見上 |
| 每份系統的大小 | 6 GiB,小卡為 slice 的 35% |

## 需要先證實的事

依順序,前一項不成立就不必做後面的:

1. FreeBSD 能設定 `tryboot`:送出韌體 mailbox 屬性 `0x00038064`,值為 1。核心目前沒有這個功能;`/dev/vcio` 可以從程式送出屬性。
2. 旗標在重開後仍然有效。Pi 5 由 PSCI 重設,旗標存在哪裡沒有公開說明,只能在板子上試。
3. 板子上的 EEPROM 版本夠新,認得 `autoboot.txt` 和 `[tryboot]`。
4. U-Boot 能固定讀取指定的分割區。

### 實測結果(2026-12-28)

Pi 5 Model B Rev 1.1,EEPROM 2026-04-14,核心 `9b02c3917b7`(`RPI5-NODEBUG`),用 [`rpi5-tryboot/`](../../rpi5-tryboot/) 測試,一次:

| 開機 | `tryboot` | 開機後的旗標 |
|---|---|---|
| 設定旗標之前 | 0 | `0x0` |
| 設定旗標(讀回 `0x1`)後,一般的 `shutdown -r now` | 1 | `0x0` |
| 清除測試檔案後再重開 | 0 | `0x0` |

- 第 1、2 項成立:旗標撐過 PSCI 重設,而且只生效一次。不需要先送 Linux 重開前送的 `NOTIFY_REBOOT`(`0x00030048`)。
- 第 3 項成立一部分:`capabilities` 為 127,包含 `tryboot` 和 `tryboot_a_b`。這次測的是 `tryboot.txt`,還沒有測 `autoboot.txt` 和 `[tryboot]`。
- 第 4 項在 QEMU 成立(見下),還沒有在板子上試。

設計時要注意(查閱來源於 2026-12-28,沒有在我們的板子上試):

- 沒有 `autoboot.txt` 時,旗標生效的那次開機一定要有 `tryboot.txt`。[SLM-OS](https://github.com/SLM-OS/SLM-Operating-System/blob/main/docs/archive/test-runs/pi5-tryboot-verification.md) 有一次少了這個檔案,Pi 5 斷電數次仍開不了機,原因不明。
- 旗標在選擇開機方式之前就清除,但開機程式找不到檔案時會在同一次開機裡一直重試,要斷電才會離開([firmware #2017](https://github.com/raspberrypi/firmware/issues/2017))。所以要先寫好並核對另一份,最後才設定旗標。

### 第 2 階段的虛擬機測試(2026-12-28)

B 由測試腳本從 A 複製出來,「只用一次」用 UEFI 的 `BootNext` 模擬。

| 測試 | 結果 |
|---|---|
| 設定、帳號、密碼、群組、主機金鑰在重開後保留;壞掉的設定不會蓋掉好的 | 19 項通過 |
| B 開機一次後回到 A;B panic、沒有核心、沒有 `init`、檔案系統損壞時回到 A | 10 項通過 |
| 資料分割區損壞仍能開機,而且不會被重新格式化 | 5 項通過 |
| 第一次開機建立分割區時斷電 | 8 個時間點通過 |
| 帶 SSH 金鑰的映像可以登入,重開後主機金鑰與檔案不變 | 2 項通過 |

U-Boot 另外在 QEMU 的 `raspi3b` 上測,用要放在 Pi 5 上的同一個檔案:A 和 B 各自只讀自己的分割區,找不到 loader 或核心時重設,最終映像能走到核心啟動。那個模型的 SD 控制器不能讓 FreeBSD 掛載根目錄。

### 第 3 階段的虛擬機測試(2026-12-28)

用兩次建置的映像,新舊兩份的程式內容相同,只有版本編號不同。一次性旗標與預設系統由測試程式用 UEFI 變數代替韌體。

| 測試 | 結果 |
|---|---|
| A 更新到 B、自動確認、退回、再從 B 更新到 A、手動確認 | 通過 |
| 試用時檢查失敗、`rc` 停住、沒有核心、斷電、使用者自己重開、沒有 `/data`、網路位址消失:都回到舊版 | 通過 |
| 截斷、改過、缺檔、多檔、含連結、大小或核對碼錯誤的更新檔;`/data` 已滿:都拒絕 | 通過 |
| `install` 在 8 個步驟、`try` 在設定旗標前、確認在 4 個步驟、`rollback` 在 2 個步驟斷電 | 通過 |

斷電以重設虛擬機模擬,已經交給磁碟的資料都會寫入,所以沒有涵蓋 SD 卡在寫一個磁區的途中斷電。

### 官方套件的虛擬機測試(2026-12-28)

| 測試 | 結果 |
|---|---|
| 146 個套件的檔案和資料庫的核對碼相同(`pkg check -s`),字型與 Python 的快取有效 | 通過 |
| `labwc` 以一般使用者在沒有螢幕的模式執行,`foot` 與 Xwayland 啟動;`cpu-run wlgl` 由官方 Mesa(`llvmpipe`)繪圖,像素正確 | 通過 |
| `desktop.sh check`:`cage`、`labwc` 能使用我們的 Mesa 與 libdrm | 通過 |
| 從沒有套件的系統更新過來,設定與使用者保留,再退回沒有套件的系統 | 通過 |
| 設定、更新、退回的原有測試,改用有套件的系統 | 46 項通過 |
| 改過的 `/usr/local/etc` 檔案和使用者在 `cups` 群組的成員資格,經過退回再換回來仍保留 | 通過 |
| 16 GB 的卡:更新檔放在 `/data` 並安裝 | 通過 |

虛擬機沒有 V3D,用 GPU 顯示的桌面在板子上看過,見下。

### 板子上的測試(2026-12-28)

Pi 5 Model B Rev 1.1,EEPROM 2026-04-14,32 GB SD 卡,Wi-Fi,`368a376f907`(`RPI5-NODEBUG`)。前八項的兩份內容相同,只有版本編號不同。每項各做一次。

| 測試 | 結果 |
|---|---|
| 第一次開機建立分割區,從分割區 2 啟動 | 通過 |
| `install`、`try`:從分割區 3 啟動,`tryboot` 為 1,自動確認 | 通過,重開到確認 2 分 11 秒 |
| 確認後普通重開 | 仍是 B,`tryboot` 為 0 |
| `rollback` 回 A,在 B 改的設定與檔案還在 | 通過 |
| 試用中普通重開 | 回到 A,記錄失敗 |
| 試用中暫停 `watchdogd`(`pkill -STOP`),模擬當住 | 自己重開,回到 A |
| 試用開機途中拔電 | 回到 A,設定與檔案完好 |
| 寫入 B 的途中拔電 | A 不受影響,B 標示為不完整,`try` 拒絕 |
| 之後安裝含時間修正的另一版(內容不同)並試用 | 自動確認,B 成為預設 |
| 在新版拔電再開機 | 時鐘接回最後記錄的時間,沒有倒退 |
| 更新到有桌面套件的版本,執行 `labwc` 與 `wlgl` | 桌面正常,方塊順暢 |

所以 `autoboot.txt` 的 `[tryboot]`、每份固定的 U-Boot 和 `mmcsd0` 的名稱在板子上都成立。拔電後時鐘倒退到做映像的時間,已改成由 `early` 從資料分割區上最近的時間接續,虛擬機和板子都驗證過。

還沒有在板子上試:`config.user.txt` 的 `include`、關機途中當住。

## 已知的限制

- 試用時 SD 卡完全沒有回應而核心還活著,可能不會自動重開,要斷電一次。
- 試用開始後路由器剛好沒有回應,正常的新版也會被退回,再 `rpi5-ab try` 即可。
- 沒有確認過韌體支援 `config.txt` 的 `include`(用於 `config.user.txt`),要在板子上看。

- `autoboot.txt` 只有一份,改寫時斷電的結果要另外測試。檔案損壞時,開機程式會找第一個可以開機的分割區,不一定是最新的那份。
- 在 U-Boot、loader 或核心最早期當住時,watchdog 還沒啟動,要手動斷電一次。之後會回到舊版。
- EEPROM 裡的開機程式不在 A/B 範圍內。
- 從現在的配置換過去要重新分割,需要**重寫一次 SD 卡**。

## 階段

| 階段 | 內容 | 需要 |
|---|---|---|
| 1 | 證實 `tryboot`:小程式讀寫旗標,在板子上重開兩次 | 板子,不重寫 SD 卡 |
| 2 | 新的分割區配置與映像,A 和 B 都能開機,資料分開 | 虛擬機;之後重寫一次 SD 卡 |
| 3 | 更新、試用、確認、退回;每個寫入點都斷電測試 | 虛擬機,再到板子 |
| 4 | 更新檔簽章,從 Mac 用一個指令經 SSH 更新 | |
| 5 | 自動檢查後確認、只傳差異、多台裝置的伺服器 | 有需要才做 |

## 任務

- [x] 1.1 寫小程式,經由 `/dev/vcio` 讀取和設定 `tryboot` 旗標,並顯示 EEPROM 版本與 `/chosen/bootloader`
- [x] 1.2 板子:設定旗標後重開,確認 `tryboot` 為 1;再重開一次,確認回到 0
- [x] 1.3 依結果決定是否繼續:`tryboot` 成立,不需要由 U-Boot 記錄試用次數
- [x] 1.4 證實 `autoboot.txt` 的 `[tryboot]` 能換到另一個分割區
- [x] 2.1 決定套件、`/etc`、唯讀、確認方式與大小五項
- [x] 2.2 讓每份 `u-boot.bin` 固定讀自己的分割區,用 `loader.env` 指定系統
- [x] 2.3 `build-image.sh -A` 產生新的分割區配置,第一次開機時建立其餘分割區
- [x] 2.4 唯讀系統、資料分割區與 `/etc` 清單
- [x] 2.5 虛擬機:A 和 B 分別開機,設定在兩份之間保留
- [x] 2.6 把官方套件放進映像,包括套件資料庫(`/usr/local/share/pkgdb`)
- [x] 2.7 使用者的開機設定放在 `loader.conf.local` 和 `config.user.txt`,更新時帶到新的那份
- [x] 2.8 開啟 watchdog,並決定自動檢查的項目;「沒有資料分割區」和「設定沒有還原」要算失敗
- [x] 3.1 寫入另一份、讀回核對、試用、確認、退回、狀態
- [x] 3.2 虛擬機:每個寫入點都斷電,包括改寫 `autoboot.txt`;試用時當機、當住
- [ ] 3.3 板子:同樣的情況各做一次(主要情況已通過,還差 `config.user.txt` 的 `include` 與關機途中當住)
- [ ] 4.1 簽章與檢查,公鑰放在映像裡
- [ ] 4.2 從 Mac 用一個指令經 SSH 更新
- [ ] 4.3 更新 `RPI5.md`,移除 `rpi5-update`

## 完成條件

- 在板子上完整更新一次並退回一次,`/etc` 清單和資料分割區的內容不變。
- 試用的系統當機、當住或沒有確認時,都會回到舊版(最早期當住可以多一次手動斷電)。
- 任何寫入點斷電後,板子都能開機。
