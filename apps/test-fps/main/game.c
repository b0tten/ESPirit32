// FPS test: a white circle ping-pongs left/right on a black background.
// UP/DOWN change the target FPS. Motion is integrated with the measured
// frame time (dt), so on-screen speed in px/s is the same at any FPS.
// Velocity ramps toward its target at a fixed acceleration (px/s^2), and the
// circle starts braking in time to come to rest at each wall, so turnarounds
// are smooth.

#include "bios.h"

#define FPS_MIN      5
#define FPS_MAX      60
#define FPS_STEP     5
#define FPS_DEFAULT  30

#define CRUISE_SPEED_PX_S  160.0f
#define ACCEL_PX_S2        240.0f
#define RADIUS_DIV         6     // radius = display height / this
#define MAX_DT_S           0.25f // clamp so a stall doesn't teleport the circle

static void draw_fps(const bios_api_t *api, int fps, uint16_t color)
{
    char num[12];
    char text[24] = "FPS: ";
    if (api->int_to_string(fps, num, sizeof(num)) < 0) return;
    int i = 5;
    for (int j = 0; num[j] && i < (int)sizeof(text) - 1; j++) text[i++] = num[j];
    text[i] = '\0';
    api->gfx_draw_text(2, 2, text, color);
}

void game_entry(const bios_api_t *api)
{
    int w = 0, h = 0;
    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("gfx_size failed (display not ready?)");
        return;
    }

    const uint16_t BLACK = bios_rgb565(0, 0, 0);
    const uint16_t WHITE = bios_rgb565(255, 255, 255);

    int radius = h / RADIUS_DIV;
    if (radius < 4) radius = 4;

    float min_x = (float)radius;
    float max_x = (float)(w - radius);
    float x = w / 2.0f;
    float v = 0.0f;
    float dir = 1.0f;

    int fps = FPS_DEFAULT;
    bool up_was = false, down_was = false;

    uint32_t last = api->ticks_ms();

    while (!api->button_pressed("btn_back")) {
        uint32_t frame_start = api->ticks_ms();
        float dt = (frame_start - last) / 1000.0f;
        last = frame_start;
        if (dt > MAX_DT_S) dt = MAX_DT_S;

        // FPS adjust on button press edges.
        bool up = api->button_pressed("btn_up");
        bool down = api->button_pressed("btn_down");
        if (up && !up_was && fps < FPS_MAX) fps += FPS_STEP;
        if (down && !down_was && fps > FPS_MIN) fps -= FPS_STEP;
        up_was = up;
        down_was = down;

        // Start braking once the distance left to the wall equals the stopping
        // distance v^2 / (2a); the circle then arrives at the wall almost at rest.
        float dist_left = (dir > 0.0f) ? (max_x - x) : (x - min_x);
        float stop_dist = (v * v) / (2.0f * ACCEL_PX_S2);
        if (dir * v > 0.0f && dist_left <= stop_dist) dir = -dir;

        // Ramp velocity toward the target; never overshoot it within one step.
        float target = dir * CRUISE_SPEED_PX_S;
        float dv = ACCEL_PX_S2 * dt;
        if (v < target - dv) v += dv;
        else if (v > target + dv) v -= dv;
        else v = target;

        x += v * dt;
        if (x < min_x) { x = min_x; v = 0.0f; dir = 1.0f; }
        if (x > max_x) { x = max_x; v = 0.0f; dir = -1.0f; }

        api->gfx_clear(BLACK);
        api->gfx_fill_circle((int)(x + 0.5f), h / 2, radius, WHITE);
        draw_fps(api, fps, WHITE);
        api->gfx_present();

        // Frame limiter: sleep off the rest of this frame's time budget.
        uint32_t budget = 1000u / (uint32_t)fps;
        uint32_t spent = api->ticks_ms() - frame_start;
        api->sleep_ms(spent < budget ? budget - spent : 1);
    }
}
