#include "bios.h"

#define MAX_GAMES 64
#define GAMES_BUF_SIZE 2048

static int parse_games(char *buf, char *games[], int max_games)
{
    int count = 0;
    char *p = buf;

    while (*p && count < max_games) {
        while (*p == '\r' || *p == '\n') {
            *p = 0;
            p++;
        }
        if (!*p) break;

        games[count++] = p;

        while (*p && *p != '\r' && *p != '\n') p++;
        while (*p == '\r' || *p == '\n') {
            *p = 0;
            p++;
        }
    }

    return count;
}

static void draw_menu(const bios_api_t *api, int w, int h, char *games[], int game_count, int selected)
{
    const uint16_t black = bios_rgb565(0, 0, 0);
    const uint16_t dark_grey = bios_rgb565(48, 48, 48);
    const uint16_t white = bios_rgb565(255, 255, 255);
    const uint16_t grey = bios_rgb565(120, 120, 120);

    const int title_scale = 2;
    const int title_h = api->gfx_text_height() * title_scale;
    const int title_w = api->gfx_text_width("Menu") * title_scale;
    const int title_y = 8;
    const int bar_h = title_h + 16;
    const int center_x = (w - title_w) / 2;

    const int row_y0 = bar_h + 18;
    const int row_step = api->gfx_text_height() + 14;

    api->gfx_clear(black);
    api->gfx_fill_rect(0, 0, w, bar_h, dark_grey);
    api->gfx_draw_text_scaled(center_x, title_y, "Menu", white, title_scale);

    if (game_count <= 0) {
        const char *msg = "No games found";
        int msg_x = (w - api->gfx_text_width(msg)) / 2;
        int msg_y = row_y0 + row_step;
        api->gfx_draw_text(msg_x, msg_y, msg, grey);
        api->gfx_present();
        return;
    }

    for (int row = 0; row < 4; row++) {
        const int idx = selected + row - 1;
        if (idx < 0 || idx >= game_count) continue;

        const char *name = games[idx];
        const uint16_t color = (idx == selected) ? white : grey;
        const int text_x = (w - api->gfx_text_width(name)) / 2;
        const int text_y = row_y0 + row * row_step;
        api->gfx_draw_text(text_x, text_y, name, color);
    }

    api->gfx_present();
}

void game_entry(const bios_api_t *api)
{
    int w = 0, h = 0;
    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("menu: gfx_size failed");
        return;
    }

    api->gfx_backlight(100);

    char games_buf[GAMES_BUF_SIZE];
    char *games[MAX_GAMES];
    int game_count = 0;

    int list_ret = api->list_games(games_buf, sizeof(games_buf));
    if (list_ret >= 0) {
        game_count = parse_games(games_buf, games, MAX_GAMES);
    } else {
        games_buf[0] = 0;
        game_count = 0;
    }

    int selected = 0;
    bool prev_up = false;
    bool prev_down = false;
    bool prev_select = false;
    bool redraw = true;

    while (1) {
        const bool down = api->button_pressed("btn_down");
        const bool up = api->button_pressed("btn_up");
        const bool select = api->button_pressed("btn_select");

        if (down && !prev_down && game_count > 0) {
            selected++;
            if (selected >= game_count) selected = 0;
            redraw = true;
        }

        if (up && !prev_up && game_count > 0) {
            selected--;
            if (selected < 0) selected = game_count - 1;
            redraw = true;
        }

        if (select && !prev_select && game_count > 0) {
            api->select_game(games[selected]);
            return;
        }

        if (redraw) {
            draw_menu(api, w, h, games, game_count, selected);
            redraw = false;
        }

        prev_down = down;
        prev_up = up;
        prev_select = select;
        api->sleep_ms(10);
    }
}

void app_main(void) {}
