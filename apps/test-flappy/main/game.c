#include "bios.h"


static void draw_centered_text(const bios_api_t *api, int x_anchor, int y_anchor, const char *text, uint16_t color)
{
    int text_w = api->gfx_text_width(text);
    int text_h = api->gfx_text_height();
    int x = x_anchor - (text_w / 2);
    int y = y_anchor - (text_h / 2);

    if (x < 0) {
        x = 0;
    }
    if (y < 0) {
        y = 0;
    }

    api->gfx_draw_text(x, y, text, color);
}

void game_entry(const bios_api_t *api)
{
    int w = 0;
    int h = 0;

    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("gfx_size failed (display not ready?)");
        return;
    }

    const int ground_h = 28;
    const int bird_w = 18;
    const int bird_h = 14;
    const int bird_base_x = 60;
    const int bird_drift_limit = 6;
    const int pipe_w = 34;
    const int pipe_gap = 72;
    const int pipe_speed = 4;
    const int flap_force = -7;

    int bird_x = bird_base_x;
    int bird_y = h / 2;
    int bird_vy = 0;
    int pipe_x = w + 30;
    int pipe_gap_y = 70;
    int score = 0;
    int state = 0; // 0 = start screen, 1 = paused, 2 = game over
    int playing = 0;
    int running = 1;
    int drift_cooldown = 0;

    while (running) {
        if (playing) {
            if (drift_cooldown <= 0) {
                int drift_roll = api->rng_range(0, 2);
                int drift_step = 0;

                if (drift_roll == 0) {
                    if (bird_x <= bird_base_x - bird_drift_limit) {
                        drift_step = 1;
                    } else {
                        drift_step = -1;
                    }
                } else if (drift_roll == 2) {
                    if (bird_x >= bird_base_x + bird_drift_limit) {
                        drift_step = -1;
                    } else {
                        drift_step = 1;
                    }
                }

                bird_x += drift_step;
                drift_cooldown = 12;
            } else {
                drift_cooldown -= 1;
            }

            if (api->button_pressed("btn_back")) {
                while (api->button_pressed("btn_back")) {
                    api->sleep_ms(10);
                }
                playing = 0;
                state = 1;
            }

            if (api->button_pressed("btn_select") || api->button_pressed("btn_up") || api->button_pressed("btn_right")) {
                bird_vy = flap_force;
            }

            bird_vy += 1;
            bird_y += bird_vy;

            pipe_x -= pipe_speed;
            if (pipe_x + pipe_w < 0) {
                pipe_x = w + 30;
                pipe_gap_y = 35 + api->rng_range(35, h - ground_h - pipe_gap - 35);
                score += 1;
            }

            if (bird_y < 0) {
                bird_y = 0;
                bird_vy = 0;
            }

            if (bird_y + bird_h >= h - ground_h) {
                bird_y = h - ground_h - bird_h;
                playing = 0;
                state = 2;
            }

            if (pipe_x < bird_x + bird_w && pipe_x + pipe_w > bird_x) {
                int top_hit = bird_y < pipe_gap_y;
                int bottom_hit = bird_y + bird_h > pipe_gap_y + pipe_gap;

                if (top_hit || bottom_hit) {
                    playing = 0;
                    state = 2;
                }
            }
        } else {
            if (state == 0) {
                if (api->button_pressed("btn_select") || api->button_pressed("btn_up") || api->button_pressed("btn_right")) {
                    playing = 1;
                    state = 0;
                    bird_vy = flap_force;
                }
                if (api->button_pressed("btn_back")) {
                    while (api->button_pressed("btn_back")) {
                        api->sleep_ms(10);
                    }
                    running = 0;
                }
            } else if (state == 1) {
                if (api->button_pressed("btn_select") || api->button_pressed("btn_up") || api->button_pressed("btn_right")) {
                    playing = 1;
                    state = 0;
                    bird_vy = flap_force;
                }
                if (api->button_pressed("btn_back")) {
                    while (api->button_pressed("btn_back")) {
                        api->sleep_ms(10);
                    }
                    running = 0;
                }
            } else if (state == 2) {
                if (api->button_pressed("btn_select") || api->button_pressed("btn_up") || api->button_pressed("btn_right")) {
                    playing = 1;
                    state = 0;
                    bird_x = bird_base_x;
                    bird_y = h / 2;
                    bird_vy = flap_force;
                    pipe_x = w + 30;
                    score = 0;
                }
                if (api->button_pressed("btn_back")) {
                    while (api->button_pressed("btn_back")) {
                        api->sleep_ms(10);
                    }
                    running = 0;
                }
            }
        }

        api->gfx_clear(bios_rgb565(18, 30, 54));

        int sky_strip = 0;
        while (sky_strip < w) {
            api->gfx_fill_rect(sky_strip, 0, 14, h - ground_h, bios_rgb565(26, 44, 74));
            sky_strip += 18;
        }

        if (playing) {
            api->gfx_fill_rect(pipe_x, 0, pipe_w, pipe_gap_y, bios_rgb565(34, 134, 58));
            api->gfx_fill_rect(pipe_x, pipe_gap_y + pipe_gap, pipe_w, h - ground_h - (pipe_gap_y + pipe_gap), bios_rgb565(34, 134, 58));
            api->gfx_fill_rect(0, h - ground_h, w, ground_h, bios_rgb565(104, 78, 36));
            api->gfx_fill_rect(0, h - ground_h + 4, w, 3, bios_rgb565(180, 140, 80));
        } else {
            api->gfx_fill_rect(0, h - ground_h, w, ground_h, bios_rgb565(104, 78, 36));
            api->gfx_fill_rect(0, h - ground_h + 4, w, 3, bios_rgb565(180, 140, 80));
        }

        api->gfx_fill_rect(bird_x, bird_y, bird_w, bird_h, bios_rgb565(245, 210, 66));
        api->gfx_fill_rect(bird_x + bird_w - 5, bird_y + 4, 4, 4, bios_rgb565(255, 255, 255));
        api->gfx_fill_rect(bird_x + bird_w - 3, bird_y + 5, 3, 3, bios_rgb565(0, 0, 0));
        api->gfx_fill_rect(bird_x + bird_w, bird_y + 4, 4, 3, bios_rgb565(255, 130, 60));

        char score_text[16];
        api->int_to_string(score, score_text, sizeof(score_text));
        int score_x = (w - api->gfx_text_width(score_text)) / 2;
        api->gfx_draw_text(score_x, 12, score_text, bios_rgb565(255, 255, 255));

        if (state == 0 && !playing) {
            const char *prompt = "PRESS SELECT";
            draw_centered_text(api, w / 2, h / 2, prompt, bios_rgb565(255, 255, 255));
        } else if (state == 1 && !playing) {
            const char *title = "PAUSED";
            const char *resume = "PRESS SELECT TO PLAY";
            const char *exit = "PRESS BACK TO EXIT";
            draw_centered_text(api, w / 2, h / 2 - 14, title, bios_rgb565(255, 255, 255));
            draw_centered_text(api, w / 2, h / 2 + 18, resume, bios_rgb565(255, 255, 255));
            draw_centered_text(api, w / 2, h / 2 + 42, exit, bios_rgb565(255, 255, 255));
        } else if (state == 2 && !playing) {
            const char *game_over = "GAME OVER";
            const char *resume = "PRESS SELECT TO PLAY";
            const char *exit = "PRESS BACK TO EXIT";
            draw_centered_text(api, w / 2, h / 2 - 14, game_over, bios_rgb565(255, 255, 255));
            draw_centered_text(api, w / 2, h / 2 + 18, resume, bios_rgb565(255, 255, 255));
            draw_centered_text(api, w / 2, h / 2 + 42, exit, bios_rgb565(255, 255, 255));
        }

        api->gfx_present();
        api->sleep_ms(42); //frame time = 20fps
    }

    api->print("Flappy finished.");
}

void app_main(void) {}
