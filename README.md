# ESPirit32

ESPirit32 turns an ESP32-S3, a small display, an SD card and a few buttons into a handheld that runs apps from the SD card. The BIOS handles the display, buttons and files. Apps are small C programs that use the BIOS through one API.

## Get started

1. [Build the hardware](docs/1-hardware.md): parts list and wiring.
2. [Install](docs/2-install.md): flash the BIOS and set up the SD card.
3. [Make an app](docs/3-make-an-app.md): write, build and run your own app.

## What you need

* ESP32-S3 board with 8 MB flash and 8 MB PSRAM, such as an ESP32-S3-DevKitC-1 N8R8
* ST7789 SPI display, 320x240
* microSD card module (SPI) and a microSD card
* 6 push buttons

## Repository layout

| Folder | Contents |
| --- | --- |
| `firmware/` | Prebuilt BIOS, ready to flash. |
| `sdcard/` | Menu, demo apps and configuration. Copy onto the SD card. |
| `docs/` | Guides and the [API reference](docs/API.md). |
| `bios/` | BIOS source code. |
| `apps/` | Source code of the menu, the demos, and `template` for new apps. |
| `tools/image-converter/` | Converts PNG images to the `.eimg` format apps use. |

## License

The ESPirit32 BIOS is licensed under the **GNU General Public License v3.0 (GPLv3)**. See [LICENSE](LICENSE) for details.

Applications, games, and libraries linking to the BIOS strictly via its public API (`bios_api_t`) are **not** considered derivative works and may be licensed independently under any license (open or proprietary).

## Notes

(Partially made with ai, see [AI excuse](AI%20excuse.md))