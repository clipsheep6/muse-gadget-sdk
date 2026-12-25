# PDTECH AIDOL badge (ESP32-P4 + C6)

Board support added by this fork. Hardware: the AIDOL badge by PDTECH — a
round-screen AI companion badge. This page describes the public hardware
platform; the fork's product behavior on it is in
[`docs/boards/aidol.md`](../../docs/boards/aidol.md).

## Hardware

| Part | Detail |
|---|---|
| Main SoC | ESP32-P4 (runs at 360 MHz on this board's silicon revision), 32 MB PSRAM (200 MHz) |
| Radio | ESP32-C6 companion: Wi-Fi + BLE over ESP-Hosted (SDIO) |
| Flash | 32 MB; custom partition table `partitions_aidol_p4.csv` (two 8 MiB OTA slots, `apps`/`files` LittleFS) |
| Display | Round 1.8″ 360×360 AMOLED, JD9855 controller, single-lane MIPI-DSI; reset GPIO24, backlight PWM GPIO26 |
| Touch | CST816S capacitive touch (I2C) |
| Speaker | ES8311 codec + amplifier (PA_EN GPIO21) |
| Microphones | ES7210 ADC; MIC3 wired as the hardware echo reference for AEC |
| Audio bus | One shared I2S: MCLK GPIO13, BCLK GPIO12, WS GPIO10, DOUT GPIO9 (ES8311), DIN GPIO11 (ES7210 SDOUT1) |
| Battery gauge | CW2015 @ 0x62 on LP_I2C0 (SDA GPIO2 / SCL GPIO3); voltage + SOC only |
| Charger | TP4057 standalone linear charger — autonomous; **no CHRG/VBUS line to the P4**, so charge state is not software-readable |
| Motor | Coin vibration motor on GPIO46 (SS8050 low-side switch, active high, on/off only) |
| Keys | One software-readable key: BOOT (GPIO47), used as the talk key |

Power consequences of the wiring: no "charging" indicator and no plug-in
detection; the "keep screen on while charging" setting and the charge-limit
feature are hidden on this board (the charger cannot be stopped in software).
Low battery = deep sleep with periodic re-check; see
[`docs/boards/aidol.md`](../../docs/boards/aidol.md).

## Build

```sh
cd esp32
tools/muse/board.sh build aidol-p4        # target esp32p4, overlay devices/sdkconfig.muse-aidol-p4
tools/muse/board.sh flash aidol-p4 PORT   # human-supervised; back up the flash first
```

`aidol-p4-localtest` builds the offline `MUSE_LOCAL_TEST` variant. The SDK
token stays out of the tree (`~/.config/muse-gadgets/sdkconfig.sdk_token`, see
[`README.md`](../README.md)); it can also be set over the serial console with
`>sdk_token=mgst_...`.

Serial console is the USB serial port (CH340); only one reader at a time.

## Provenance

Hardware platform by PDTECH (AIDOL badge). Board support, drivers and product
integration in this repository are this fork's own implementation against the
public hardware; no vendor firmware source is used or redistributed here.