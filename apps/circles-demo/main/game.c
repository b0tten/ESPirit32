// Circles demo: a charge-and-launch blob that bounces around, swapping
// black/white every bounce. Manual mode charges on btn_select in a random
// direction; pressing any D-pad button switches to auto mode, which charges
// and releases itself after random pauses.

#include "bios.h"
#include <math.h>

#define GAME_PI 3.14159265358979323846f

#define BASE_RADIUS_DIV      5      // base radius = min(w,h) / this
#define BASE_RADIUS_MIN      8

#define MANUAL_CHARGE_MS     1800.0f  // time to reach full charge holding select
#define AUTO_WAIT_MIN_MS     50
#define AUTO_WAIT_MAX_MS     1800
#define AUTO_CHARGE_MIN_MS   100
#define AUTO_CHARGE_MAX_MS   1050

#define MAX_SPEED_PX_S       520.0f
#define MIN_LAUNCH_FRACTION  0.15f   // even a tiny charge still launches a bit
#define DRAG_COEFF           0.72f   // exponential drag per second
#define STOP_SPEED_PX_S      8.0f

#define BOUNCE_RESTITUTION   0.72f   // normal-component energy kept per bounce
#define BOUNCE_TANGENT_LOSS  0.35f   // extra tangential loss, scaled by impact angle

#define BLOB_MAX_STRETCH     2.2f    // in units of base radius
#define BLOB_SEGMENTS        12

typedef enum { STATE_IDLE, STATE_CHARGING, STATE_FLYING } game_state_t;
typedef enum { MODE_MANUAL, MODE_AUTO } game_mode_t;

static void draw_blob(const bios_api_t *api, float cx, float cy,
                       float dirx, float diry, float charge,
                       int base_radius, uint16_t color)
{
    float max_len = base_radius * BLOB_MAX_STRETCH * charge;
    for (int i = 0; i <= BLOB_SEGMENTS; i++) {
        float t = (float)i / (float)BLOB_SEGMENTS;
        float px = cx + dirx * max_len * t;
        float py = cy + diry * max_len * t;
        float r = base_radius * (1.0f - 0.65f * t);
        if (r < 2.0f) r = 2.0f;
        api->gfx_fill_circle((int)(px + 0.5f), (int)(py + 0.5f), (int)(r + 0.5f), color);
    }
}

// Reflects the velocity off a vertical (left/right) wall. The tangential
// (vy) loss scales with how "direct" the hit was, so grazing bounces keep
// most of their speed while head-on bounces slow down a lot more.
static void bounce_x(float *vx, float *vy)
{
    float speed = sqrtf((*vx) * (*vx) + (*vy) * (*vy));
    float impact = (speed > 0.0001f) ? fabsf(*vx) / speed : 0.0f;
    *vx = -(*vx) * BOUNCE_RESTITUTION;
    *vy = (*vy) * (1.0f - BOUNCE_TANGENT_LOSS * impact);
}

static void bounce_y(float *vx, float *vy)
{
    float speed = sqrtf((*vx) * (*vx) + (*vy) * (*vy));
    float impact = (speed > 0.0001f) ? fabsf(*vy) / speed : 0.0f;
    *vy = -(*vy) * BOUNCE_RESTITUTION;
    *vx = (*vx) * (1.0f - BOUNCE_TANGENT_LOSS * impact);
}

void game_entry(const bios_api_t *api)
{
    int w = 0, h = 0;
    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("gfx_size failed (display not ready?)");
        return;
    }

    int base_radius = (w < h ? w : h) / BASE_RADIUS_DIV;
    if (base_radius < BASE_RADIUS_MIN) base_radius = BASE_RADIUS_MIN;

    uint16_t COLOR_BLACK = bios_rgb565(0, 0, 0);
    uint16_t COLOR_WHITE = bios_rgb565(255, 255, 255);

    float x = w / 2.0f, y = h / 2.0f;
    float vx = 0.0f, vy = 0.0f;
    float charge_dirx = 1.0f, charge_diry = 0.0f;
    float charge = 0.0f;

    bool swapped = false; // false: black bg / white circle, true: inverted

    game_state_t state = STATE_IDLE;
    game_mode_t mode = MODE_MANUAL;

    uint32_t auto_wait_until = 0;
    bool auto_wait_armed = false;
    uint32_t auto_charge_start = 0;
    uint32_t auto_charge_duration = 0;

    uint32_t last = api->ticks_ms();

    while (!api->button_pressed("btn_back")) {
        uint32_t now = api->ticks_ms();
        float dt = (now - last) / 1000.0f;
        last = now;
        if (dt > 0.1f) dt = 0.1f;
        if (dt < 0.0f) dt = 0.0f;

        if (vx + vy <= 0.001f) {
        if (api->button_pressed("btn_up") || api->button_pressed("btn_down") ||
            api->button_pressed("btn_left") || api->button_pressed("btn_right")) {
                if (mode != MODE_AUTO){
                mode = MODE_AUTO;
                }
                else {
                    mode = MODE_MANUAL;
                }
            while (api->button_pressed("btn_up") || api->button_pressed("btn_down") ||
                   api->button_pressed("btn_left") || api->button_pressed("btn_right")) {
                api->sleep_ms(10);
            }
        }
        }

        bool select_held = api->button_pressed("btn_select");

        switch (state) {
        case STATE_IDLE: {
            vx = 0.0f; vy = 0.0f; charge = 0.0f;

            if (mode == MODE_MANUAL) {
                auto_wait_armed = false;
                if (select_held) {
                    float angle = (float)api->rng_range(0, 359) * (GAME_PI / 180.0f);
                    charge_dirx = cosf(angle);
                    charge_diry = sinf(angle);
                    state = STATE_CHARGING;
                }
            } else {
                if (!auto_wait_armed) {
                    auto_wait_until = now + (uint32_t)api->rng_range(AUTO_WAIT_MIN_MS, AUTO_WAIT_MAX_MS);
                    auto_wait_armed = true;
                } else if (now >= auto_wait_until) {
                    float angle = (float)api->rng_range(0, 359) * (GAME_PI / 180.0f);
                    charge_dirx = cosf(angle);
                    charge_diry = sinf(angle);
                    auto_charge_start = now;
                    auto_charge_duration = (uint32_t)api->rng_range(AUTO_CHARGE_MIN_MS, AUTO_CHARGE_MAX_MS);
                    auto_wait_armed = false;
                    state = STATE_CHARGING;
                }
            }
            break;
        }

        case STATE_CHARGING: {
            bool release = false;

            if (mode == MODE_MANUAL) {
                if (select_held) {
                    charge += dt * 1000.0f / MANUAL_CHARGE_MS;
                    if (charge > 1.0f) charge = 1.0f;
                } else {
                    release = true;
                }
            } else {
                uint32_t elapsed = now - auto_charge_start;
                charge = (auto_charge_duration > 0)
                             ? (float)elapsed / (float)auto_charge_duration
                             : 1.0f;
                if (charge > 1.0f) charge = 1.0f;
                if (elapsed >= auto_charge_duration) {
                    release = true;
                }
            }

            if (release) {
                float fraction = MIN_LAUNCH_FRACTION + (1.0f - MIN_LAUNCH_FRACTION) * charge;
                float speed = MAX_SPEED_PX_S * fraction;
                vx = -charge_dirx * speed;
                vy = -charge_diry * speed;
                charge = 0.0f;
                state = STATE_FLYING;
            }
            break;
        }

        case STATE_FLYING: {
            float decay = expf(-DRAG_COEFF * dt);
            vx *= decay;
            vy *= decay;

            x += vx * dt;
            y += vy * dt;

            bool bounced = false;

            if (x - base_radius < 0.0f) {
                x = base_radius;
                bounce_x(&vx, &vy);
                bounced = true;
            } else if (x + base_radius > w) {
                x = w - base_radius;
                bounce_x(&vx, &vy);
                bounced = true;
            }

            if (y - base_radius < 0.0f) {
                y = base_radius;
                bounce_y(&vx, &vy);
                bounced = true;
            } else if (y + base_radius > h) {
                y = h - base_radius;
                bounce_y(&vx, &vy);
                bounced = true;
            }

            if (bounced) {
                swapped = !swapped;
            }

            float speed = sqrtf(vx * vx + vy * vy);
            if (speed < STOP_SPEED_PX_S) {
                vx = 0.0f; vy = 0.0f;
                state = STATE_IDLE;
            }
            break;
        }
        }

        uint16_t bg = swapped ? COLOR_WHITE : COLOR_BLACK;
        uint16_t fg = swapped ? COLOR_BLACK : COLOR_WHITE;

        api->gfx_clear(bg);
        if (state == STATE_CHARGING && charge > 0.001f) {
            draw_blob(api, x, y, charge_dirx, charge_diry, charge, base_radius, fg);
        } else {
            api->gfx_fill_circle((int)(x + 0.5f), (int)(y + 0.5f), base_radius, fg);
        }
        api->gfx_present();

        api->sleep_ms(40); //20fps, acocunting for lag
    }
}

// Keep empty so the ELF is "just the game".
void app_main(void) {}
