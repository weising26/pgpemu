# pgpemu on the Seeed XIAO ESP32-S3

This copy of pgpemu also builds for the ESP32-S3. The original ESP32 build is unchanged.

## What is different on the S3

| | ESP32 (upstream) | XIAO ESP32-S3 |
|---|---|---|
| Serial menu and `secrets_upload.py` | UART0 | USB-C (USB Serial/JTAG) |
| Button | GPIO14 | on-board **BOOT** button (GPIO0) |
| RGB LED (active-low) | GPIO27 / 26 / 25 | D8 / D9 / D10 = GPIO7 / 8 / 9 |
| Status LED | - | on-board orange LED (GPIO21), on whenever any colour is on |
| Flash | 4 MB | 8 MB |

Pins are set in `pgpemu-esp32/main/board_pins.h`. The alert hub (OLED on
D4/D5, vibration motor on D3, Plus+ alert inputs on D1/D2) is described in
[ALERT-HUB.md](ALERT-HUB.md). Chip settings are in
`sdkconfig.defaults` (shared), `sdkconfig.defaults.esp32` and
`sdkconfig.defaults.esp32s3`.

The button and LED are off until you turn them on in the serial menu: `B`, `O`,
`S`, then `R`.

## Phone settings page

Open https://weising26.github.io/plus-settings/pgp.html in Chrome on Android
and tap Connect. It changes the same settings as the serial menu, plus the
secrets slot, and can restart the device. It finds the device only while it is
advertising: if every phone slot is in use, press the BOOT button.

The firmware side is `pgpemu-esp32/main/pgp_settings_service.c`: an extra
Bluetooth service (`5c3a0001-7e2d-4b8f-a1c9-3f6e8d2b4a10`). It is added after
the GO Plus services and is not advertised. The page's connection is not counted
as a GO Plus client. It never sends keys or blobs, only slot names and the
address. Anyone nearby can use it while the device is advertising; there is no
PIN.

## Tools

- ESP-IDF v4.4.8 in `C:\Users\WSPAI\esp\esp-idf` (tools in `%USERPROFILE%\.espressif`)
- Python 3.10 in `C:\Users\WSPAI\esp\python310`. It is not on PATH. The
  Microsoft Store Python cannot create the virtual environments that ESP-IDF
  and Poetry need.

## Build and flash (PowerShell)

```powershell
$env:PATH = "C:\Users\WSPAI\esp\python310;C:\Users\WSPAI\esp\python310\Scripts;$env:PATH"
. C:\Users\WSPAI\esp\esp-idf\export.ps1
cd C:\Users\WSPAI\Downloads\pgpemu\pgpemu-esp32
idf.py set-target esp32s3   # only the first time, or after switching targets
idf.py build
```

`idf.py flash` drops the USB connection on this board, because the flasher stub
loses USB. Flash with the ROM loader instead (replace COM13 with your port):

```powershell
cd build
python $env:IDF_PATH\components\esptool_py\esptool\esptool.py --chip esp32s3 -p COM13 -b 115200 --before default_reset --after hard_reset --no-stub write_flash "@flash_args"
```

To open the serial monitor: `idf.py -p COM13 monitor` (exit with Ctrl+]).

## Upload secrets

Put your dumped secrets in `secrets/secrets.yaml`. The file is git-ignored and
must never be committed. Close any serial monitor, then:

```powershell
cd C:\Users\WSPAI\Downloads\pgpemu\secrets
python -m poetry run python secrets_upload.py secrets.yaml COM13
```

Restart the board afterwards (`R` in the menu, or the RESET button). The boot
log should show `BT MAC matches the PGP clone address` and `Ready.`
