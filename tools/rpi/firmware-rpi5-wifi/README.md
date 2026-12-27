# Wi-Fi 晶片(CYW43455)韌體

Pi 5 與 Pi 4 / CM4 共用。檔案本身不在這個 repository,放在原始碼上一層目錄的 `firmware-rpi5-wifi/`,雜湊見 `../external.sha256`。

複製自 [spagu/freebsd-rpi-drivers](https://github.com/spagu/freebsd-rpi-drivers),commit `fd82f267143596ead90a2985a34438abae93ecaf`,內容未修改,只改了檔名:

| 檔案 | 該處的檔案 |
|---|---|
| `brcmfmac43455-sdio.bin` | `firmware/cypress/cyfmac43455-sdio-standard.bin` |
| `brcmfmac43455-sdio.clm_blob` | `firmware/cypress/cyfmac43455-sdio.clm_blob` |
| `brcmfmac43455-sdio.txt` | `firmware/brcm/brcmfmac43455-sdio.txt` |
| `LICENCE.cypress` | `firmware/LICENCE.cypress` |

授權是 `LICENCE.cypress`,不是 BSD:只能用於 Cypress 的晶片,不得修改。所以不放進來。
