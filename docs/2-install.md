# 2. Install

There are two parts: flash the BIOS onto the ESP32-S3 once, then copy the menu and apps onto the SD card.

## Flash the BIOS

1. Install [Python](https://www.python.org/downloads/), then install esptool:

   ```
   pip install esptool
   ```

2. Connect the board to your computer. On a DevKitC board, use the USB port labelled **UART**.

3. Find the board's port. On Windows, open Device Manager and look under **Ports (COM & LPT)**, for example `COM5`. On Linux it is usually `/dev/ttyUSB0` or `/dev/ttyACM0`.

4. Open a terminal in the `firmware` folder of this repository and run, with your port:

   ```
   python -m esptool --chip esp32s3 -p COM5 -b 460800 write_flash "@flash_args"
   ```

If flashing fails to connect, hold the board's **BOOT** button, press and release **RESET**, then release **BOOT** and try again.

To build the BIOS from source instead, install [ESP-IDF v5.5.2](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/index.html), open an ESP-IDF terminal in the `bios` folder and run:

```
idf.py build
idf.py -p COM5 flash
```

## Prepare the SD card

1. Format the SD card as **FAT32**.
2. Copy everything inside this repository's `sdcard` folder to the root of the SD card.

The SD card should look like this:

```
config.txt
MENU/
    menu.elf
GAMES/
    circles-demo/
        circles-demo.elf
    test-flappy/
        test-flappy.elf
    ...
```

If you used different pins than [the wiring guide](1-hardware.md), edit `config.txt` first. See [Configuration](#configuration).

## Turn it on

Insert the SD card and power the board. The menu lists every folder in `GAMES`.

* **Up** and **down** pick an app.
* **Select** starts it.
* **Back** leaves most apps and returns to the menu.

To show your own logo at startup, put an image named `logo.eimg` in the root of the SD card. See [Images](3-make-an-app.md#images) for how to make one.

## Configuration

`config.txt` sets the display and button pins. Each line is a name, a comma, and a value. Lines starting with `#` are ignored.

```
disp_cs, 9
btn_up, 6
```

Display settings:

| Name | Meaning | Default |
| --- | --- | --- |
| `disp_cs` | Display CS pin. Required. | |
| `disp_dc` | Display DC pin. Required. | |
| `disp_rst` | Display reset pin. | not used |
| `disp_led` | Display backlight pin. | not used |
| `disp_width`, `disp_height` | Display size in pixels. | 320, 240 |
| `disp_x_gap`, `disp_y_gap` | Image offset, if the picture is shifted. | 0 |
| `disp_invert` | `1` if colors look inverted. | 0 |
| `disp_bgr` | `1` if red and blue are swapped. | 0 |
| `disp_swap_xy`, `disp_mirror_x`, `disp_mirror_y` | `1` to rotate or flip the picture. | 0 |
| `disp_fps` | Frame rate limit. | 20 |
| `disp_pclk_hz` | Pixel clock speed in Hz. | 80000000 |

Every other line is a button: a name of your choice and its GPIO number. Apps read buttons by name, and all apps need atleast `btn_up`, `btn_down`, `btn_left`, `btn_right`, `btn_back` and `btn_select`. Up to 32 buttons are supported.

Display sizes note: OS supports every size but all apps are made for 320 by 240, even the default menu, want other size - make your own apps.

The BIOS saves the configuration in the board's flash. If you remove `config.txt`, the last saved configuration stays in use.

## Troubleshooting

To see what the BIOS is doing, open a serial monitor on the board's port at 115200 baud:

```
python -m serial.tools.miniterm COM5 115200
```

| Problem | Fix |
| --- | --- |
| Screen stays dark | Check `disp_cs`, `disp_dc` and `disp_led` in `CONFIG.TXT`, and the display wiring. |
| Colors are wrong | Try `disp_invert, 1` or `disp_bgr, 1`. |
| Picture is shifted or rotated | Adjust `disp_x_gap`, `disp_y_gap`, `disp_swap_xy`, `disp_mirror_x`, `disp_mirror_y`. |
| "Failed to load menu" | Check the SD card wiring and that `MENU/MENU.ELF` is on the card. |
| "No loadable games found" | Check that each app is in its own folder inside `GAMES`. |
| A bad setting is stuck | Create an empty file named `RESET_NVS` in the root of the SD card and restart. The BIOS erases its saved configuration, deletes the file, and restarts. |

Next: [3. Make an app](3-make-an-app.md)
