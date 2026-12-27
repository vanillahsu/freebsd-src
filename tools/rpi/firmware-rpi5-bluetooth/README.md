# Raspberry Pi 5 藍牙韌體

| 檔案 | 大小 | SHA-256 |
| --- | --- | --- |
| `BCM4345C0.hcd` | 63806 | `51c45e77ddad91a19e96dc8fb75295b2087c279940df2634b23baf71b6dea42c` |
| `LICENCE.cypress` | 8906 | `7c10c8adaf18bb5b00a7f518fe52213bc70e56bcff1ddbfc991d6968ce530881` |

`BCM4345C0.hcd` 是 CYW43455 藍牙部分(LMP subversion 0x6119)的修補檔,由 `rpibtfw(8)` 在每次上電後載入。

## 來源

- `RPi-Distro/bluez-firmware`,commit `924fde7d1f0613d796e4512ac44ac33e4b91c4e3`,`debian/firmware/broadcom/BCM4345C0.hcd`。
- 實際複製自 `spagu/freebsd-rpi-drivers`,commit `fd82f267143596ead90a2985a34438abae93ecaf` 的 `firmware/`,內容未修改。SHA-256 與該處 `drivers/bluetooth/tools/firmware.list` 相符。

## 授權

Cypress 使用者授權合約,全文見 `LICENCE.cypress`,不是 BSD 授權。重點(以全文為準):只能以目的碼形式散布、只能用於 Cypress 的晶片、不得修改或逆向工程,並受出口管制規範。因此不放進這個 repository,請放在原始碼上一層目錄的 `firmware-rpi5-bluetooth/`。

## 安裝

在 Pi 5 上以 root 執行:

```sh
mkdir -p /boot/firmware/rpibt
install -m 0444 BCM4345C0.hcd LICENCE.cypress /boot/firmware/rpibt/
sha256 /boot/firmware/rpibt/BCM4345C0.hcd
rpibtfw -n -f /boot/firmware/rpibt/BCM4345C0.hcd
```

最後一行只檢查檔案,不會碰到晶片,應顯示 323 records、63806 bytes。

`/boot/firmware/rpibt` 是預設目錄,可用 `rc.conf` 的 `rpibt_firmware_dir` 更改。設定 `rpibt_enable="YES"` 後開機時啟動,詳見 `rpibt(8)`。
