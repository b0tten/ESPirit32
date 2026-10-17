# 1. Build the hardware

## Parts

| Part | Notes |
| --- | --- |
| ESP32-S3 board with 8 MB flash and 8 MB PSRAM | For example an ESP32-S3-DevKitC-1 **N8R8**. Boards without PSRAM will not work. |
| ST7789 display, SPI, 320x240 | Other ST7789 sizes work too, see [Configuration](2-install.md#configuration). |
| microSD card module, SPI | Any SPI breakout. |
| 6 push buttons | Up, down, left, right, select, back. |
| microSD card | Any size, formatted as FAT32. |
| Breadboard and jumper wires | |

## Wiring

All parts run on 3.3 V. Connect every **GND** together and every **VCC** to the board's **3V3** pin. If your SD module has a 5 V regulator on it, power it from **5V** instead.

The display and the SD card share the same data and clock lines.

### SD card

| SD module | ESP32-S3 |
| --- | --- |
| MOSI | GPIO 11 |
| MISO | GPIO 13 |
| SCK | GPIO 12 |
| CS | GPIO 10 |

These four pins are fixed in the BIOS.

### Display

| Display pin | ESP32-S3 |
| --- | --- |
| SDA (or MOSI) | GPIO 11 |
| SCL (or SCK) | GPIO 12 |
| CS | GPIO 9 |
| DC | GPIO 8 |
| RES (or RST) | GPIO 16 |
| BL (or LED) | GPIO 15 |

Leave the display's MISO (or SDO) pin unconnected.

### Buttons

Connect one leg of each button to the GPIO below and the other leg to **GND**. No resistors are needed.

| Button | ESP32-S3 |
| --- | --- |
| Up | GPIO 6 |
| Down | GPIO 7 |
| Left | GPIO 1 |
| Right | GPIO 2 |
| Select | GPIO 4 |
| Back | GPIO 5 |

## Using other pins

The display and button pins above are set in `CONFIG.TXT` on the SD card, so you can move them. Avoid these ESP32-S3 pins:

* GPIO 0, 3, 45, 46: used when the chip starts up.
* GPIO 19, 20: USB.
* GPIO 26 to 37: used by the flash and PSRAM inside the module.
* GPIO 43, 44: serial log.
* GPIO 10 to 13: SD card (except MOSI and SCK, which the display shares).
* GPIO 38 or 48: the RGB LED on DevKitC boards.

Next: [2. Install](2-install.md)
