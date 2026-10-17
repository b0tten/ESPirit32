# 3. Make an app

Apps are written in C. Each app is built into one `.elf` file that goes on the SD card.

## Set up

Install [ESP-IDF v5.5.2](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/index.html). All commands below run in an ESP-IDF terminal.

## Create the app

1. Copy the `apps/template` folder and rename the copy, for example to `apps/my-game`. Keep it inside `apps`, because the build uses files from `bios`. 

2. Open `main/game.c` and replace the `game_entry` function with:

   ```c
   void game_entry(const bios_api_t *api)
   {
       int w = 0, h = 0;
       api->gfx_size(&w, &h);

       const char *text = "Hello World!";
       int x = (w - api->gfx_text_width(text)) / 2;
       int y = (h - api->gfx_text_height()) / 2;

       api->gfx_clear(bios_rgb565(0, 0, 0));
       api->gfx_draw_text(x, y, text, bios_rgb565(255, 255, 255));
       api->gfx_present();

       while (!api->button_pressed("btn_back")) {
           api->sleep_ms(10);
       }
   }
   ```

3. Build it from the app's folder:

   ```
   cd apps/my-game
   idf.py build
   ```

   The app is `build/ram_game/game_ram.elf`.

4. Copy it to the SD card as `GAMES/my-game/my-game.elf`. It shows up in the menu.

## How apps work

* The BIOS calls `game_entry(api)` when the app starts. When `game_entry` returns, the BIOS goes back to the menu.
* Everything the app can do goes through `api`. See [API.md](API.md) for the full list.
* Drawing happens off screen. Call `api->gfx_present()` to show it.
* Text is drawn in uppercase only.
* Apps can only read files in their own folders: `GAMES/<app>/` and `ASSETS/<app>/`.

## Limits

* No standard C library: no `printf`, `malloc` or `string.h` functions. Use `api->print` for logging and fixed-size arrays instead of `malloc`. Math functions from `math.h` (like `sqrtf`) do work.
* Code: 32 KB. Data and variables: 256 KB.
* Loaded images: 2 MB in total.

## Images

Images use the `.eimg` format. To make one from a PNG:

1. Install the converter's requirements, then start it:

   ```
   cd tools/image-converter
   pip install -r requirements.txt
   python main.py
   ```

2. Pick a PNG and click **Save as .eimg**. The file is saved next to the PNG. Images larger than 320x240 are scaled down.

Put the `.eimg` file in your app's folder on the SD card, for example `GAMES/my-game/picture.eimg`, and draw it:

```c
int image = api->asset_load_self("picture.eimg");
if (image < 0) {
    api->print("Failed to load image");
    return;
}

api->gfx_clear(bios_rgb565(0, 0, 0));
api->gfx_draw_image(0, 0, image);
api->gfx_present();
```

`asset_load_data` does the same but reads from `ASSETS/<app>/` instead of `GAMES/<app>/`.

## Examples

The other folders in `apps` are working apps to learn from:

| App | What it shows |
| --- | --- |
| `menu` | The menu itself: listing and starting apps. |
| `circles-demo` | Movement, bouncing, and button input. |
| `test-flappy` | A small complete game. |
| `test-fps` | Smooth movement using the time between frames. |
