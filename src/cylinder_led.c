/**
 * @file cylinder_led.c
 * @brief 96-LED WS2812 strip as a cylindrical pixel screen (17 columns x 5 rows + 11 bottom LEDs)
 *
 * Hardware:
 *   96 WS2812 RGB LEDs, DIN -> T5AI-Core header pin 4 (P4 = GPIO4 = SPI1 MOSI)
 *
 * Screen layout (LED index i goes from top to bottom along the helix):
 *   row  = i / 17   (0..4 full turns + 11 extra LEDs as bottom bar)
 *   slot = i % 17   (physical angular position around one turn)
 *   screen_col = (8 + 5 - slot) mod 17  (LED #1 slot 0 .. LED #96 slot 10)
 *
 * Display modes (selected from the web page):
 *   0 = full-ring 17-band music spectrum (each band has its own AGC)
 *   1 = beat-driven rhythm animation: comet / ripple / rain / kaleidoscope / VU
 *       scenes auto-rotate every ~8 s with a wipe transition
 *   2 = display off
 *   3 = scrolling text with cycling rainbow colours
 *   4 = custom 5x17 pixel art uploaded from the web page
 *   5 = HH:MM clock (3x5 digits on a seamless 17-column scrolling ring)
 *
 * WS2812 expects GRB wire order; SDK's RGB_ORDER sends R,G,B and swaps
 * red/green on the strip, so GRB_ORDER is required.
 */
#include "tal_api.h"
#include "tkl_output.h"
#include "tkl_gpio.h"
#include "tdd_pixel_ws2812.h"
#include "tdl_pixel_dev_manage.h"
#include "tdl_pixel_color_manage.h"
#include "cylinder_led.h"
#include "wifi_portal.h"
#include "music_player.h"
#include "bt_audio.h"

#define PIXEL_DEVICE_NAME   "cylinder_pixel"
#define PIXEL_NUM           96
#define RING_PIXELS         17
#define SCREEN_W            17
#define SCREEN_H            5
#define BOTTOM_LEDS         11
#define CENTER_SLOT         5   /* midpoint between LED #1 (slot 0) and LED #96 (slot 10) */
#define COLOR_MAX           255
#define FRAME_DELAY_MS      35
#define HEARTBEAT_LED_PIN   TUYA_GPIO_NUM_9   /* P9 on-board LED, active high */
#define HEARTBEAT_MS        500

/* 5x5 font: each row is a 5-bit mask (bit4 = leftmost column) */
typedef struct {
    char key;
    uint8_t rows[5];
} FONT_5X5_T;

/* Full printable ASCII 32..126, 5x5 pixel glyphs (bit4 = leftmost column) */
static const FONT_5X5_T sg_font[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'!', {0x04, 0x04, 0x04, 0x00, 0x04}},
    {'"', {0x0A, 0x0A, 0x00, 0x00, 0x00}},
    {'#', {0x0A, 0x1F, 0x0A, 0x1F, 0x0A}},
    {'$', {0x04, 0x1F, 0x14, 0x1F, 0x04}},
    {'%', {0x19, 0x1A, 0x02, 0x0B, 0x13}},
    {'&', {0x0C, 0x12, 0x14, 0x08, 0x15}},
    {'\'',{0x04, 0x04, 0x00, 0x00, 0x00}},
    {'(', {0x02, 0x04, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x04, 0x08}},
    {'*', {0x00, 0x0A, 0x04, 0x0A, 0x00}},
    {'+', {0x00, 0x04, 0x1F, 0x04, 0x00}},
    {',', {0x00, 0x00, 0x00, 0x04, 0x08}},
    {'-', {0x00, 0x00, 0x1F, 0x00, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x04}},
    {'/', {0x01, 0x02, 0x04, 0x08, 0x10}},
    {'0', {0x0E, 0x11, 0x11, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x02, 0x04, 0x1F}},
    {'3', {0x1E, 0x01, 0x0E, 0x01, 0x1E}},
    {'4', {0x02, 0x06, 0x0A, 0x1F, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x1E}},
    {'6', {0x0E, 0x10, 0x1E, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x04}},
    {'8', {0x0E, 0x11, 0x0E, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x0F, 0x01, 0x0E}},
    {':', {0x00, 0x04, 0x00, 0x04, 0x00}},
    {';', {0x00, 0x04, 0x00, 0x04, 0x08}},
    {'<', {0x02, 0x04, 0x08, 0x04, 0x02}},
    {'=', {0x00, 0x1F, 0x00, 0x1F, 0x00}},
    {'>', {0x08, 0x04, 0x02, 0x04, 0x08}},
    {'?', {0x0E, 0x11, 0x02, 0x00, 0x04}},
    {'@', {0x0E, 0x11, 0x17, 0x10, 0x0E}},
    {'A', {0x0E, 0x11, 0x1F, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x1E, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x1E, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x1E, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x17, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x1F, 0x11, 0x11}},
    {'I', {0x1F, 0x04, 0x04, 0x04, 0x1F}},
    {'J', {0x07, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x1C, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x1E, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x15, 0x0F}},
    {'R', {0x1E, 0x11, 0x1E, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x0E, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'Y', {0x11, 0x0A, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x02, 0x04, 0x08, 0x1F}},
    {'[', {0x0E, 0x08, 0x08, 0x08, 0x0E}},
    {'\\',{0x10, 0x08, 0x04, 0x02, 0x01}},
    {']', {0x0E, 0x02, 0x02, 0x02, 0x0E}},
    {'^', {0x04, 0x0A, 0x11, 0x00, 0x00}},
    {'_', {0x00, 0x00, 0x00, 0x00, 0x1F}},
    {'`', {0x08, 0x04, 0x00, 0x00, 0x00}},
    {'a', {0x0E, 0x02, 0x0F, 0x11, 0x0F}},
    {'b', {0x10, 0x10, 0x1E, 0x11, 0x1E}},
    {'c', {0x00, 0x0E, 0x10, 0x10, 0x0E}},
    {'d', {0x01, 0x01, 0x0F, 0x11, 0x0F}},
    {'e', {0x00, 0x0E, 0x1F, 0x10, 0x0E}},
    {'f', {0x0E, 0x08, 0x1C, 0x08, 0x08}},
    {'g', {0x00, 0x0F, 0x11, 0x0F, 0x01}},
    {'h', {0x10, 0x10, 0x1E, 0x11, 0x11}},
    {'i', {0x04, 0x00, 0x0C, 0x04, 0x0E}},
    {'j', {0x02, 0x00, 0x06, 0x02, 0x0C}},
    {'k', {0x10, 0x10, 0x12, 0x1C, 0x12}},
    {'l', {0x0C, 0x04, 0x04, 0x04, 0x0E}},
    {'m', {0x00, 0x1A, 0x15, 0x15, 0x15}},
    {'n', {0x00, 0x1E, 0x11, 0x11, 0x11}},
    {'o', {0x00, 0x0E, 0x11, 0x11, 0x0E}},
    {'p', {0x00, 0x1E, 0x11, 0x1E, 0x10}},
    {'q', {0x00, 0x0F, 0x11, 0x0F, 0x10}},
    {'r', {0x00, 0x16, 0x19, 0x10, 0x10}},
    {'s', {0x00, 0x0F, 0x10, 0x0E, 0x01}},
    {'t', {0x08, 0x1C, 0x08, 0x08, 0x06}},
    {'u', {0x00, 0x11, 0x11, 0x13, 0x0D}},
    {'v', {0x00, 0x11, 0x11, 0x0A, 0x04}},
    {'w', {0x00, 0x11, 0x15, 0x15, 0x0A}},
    {'x', {0x00, 0x11, 0x0A, 0x04, 0x0A}},
    {'y', {0x00, 0x11, 0x11, 0x0F, 0x01}},
    {'z', {0x00, 0x1F, 0x02, 0x04, 0x1F}},
    {'{', {0x02, 0x04, 0x0C, 0x04, 0x02}},
    {'|', {0x04, 0x04, 0x04, 0x04, 0x04}},
    {'}', {0x08, 0x04, 0x06, 0x04, 0x08}},
    {'~', {0x00, 0x00, 0x08, 0x15, 0x02}},
};

/* 11 x 5 Wi-Fi icon shown while the device has no internet:
 *   top dot, 3 symmetric arcs widening downward, 3-pixel base dot.
 *   bit10 = leftmost column, bit0 = rightmost column. */
static const uint16_t sg_wifi_icon[5] = {
    0x0020, /* ....#.....  */
    0x00A8, /* ...#.#.#... */
    0x0154, /* ..#.#.#.#.. */
    0x02AA, /* .#.#.#.#.#. */
    0x0070, /* ....###.... */
};

/* Palette: index 0 = off */
static const uint8_t sg_palette[][3] = {
    {0,   0,   0},   /* 0 off */
    {255, 70,  70},  /* 1 red */
    {70,  255, 110}, /* 2 green */
    {70,  150, 255}, /* 3 blue */
    {255, 220, 60},  /* 4 yellow */
    {60,  255, 255}, /* 5 cyan */
    {255, 90,  255}, /* 6 magenta */
    {255, 255, 255}, /* 7 white */
};
#define PALETTE_CNT (sizeof(sg_palette) / sizeof(sg_palette[0]))

static PIXEL_HANDLE_T sg_pixel = NULL;
static PIXEL_COLOR_T sg_frame[PIXEL_NUM];
/* RGB frame buffer for the 17 x 5 pixel screen */
static uint8_t sg_fb_r[SCREEN_W * SCREEN_H];
static uint8_t sg_fb_g[SCREEN_W * SCREEN_H];
static uint8_t sg_fb_b[SCREEN_W * SCREEN_H];
/* 5x17 custom pixel-art canvas, row-major RGB triplets */
static uint8_t sg_draw_rgb[CYLINDER_DRAW_BYTES];
static BOOL_T sg_draw_valid = FALSE;
static int s_draw_scroll = 0;   /* rotate the 17-column canvas seamlessly */
#define DRAW_STEP_FRAMES 18     /* ~0.63 s per column, ~10.7 s per lap */

void cylinder_led_set_draw(const uint8_t *rgb)
{
    if (rgb == NULL) {
        return;
    }
    memcpy(sg_draw_rgb, rgb, sizeof(sg_draw_rgb));
    sg_draw_valid = TRUE;
}

void cylinder_led_get_draw(uint8_t *rgb)
{
    if (rgb != NULL) {
        memcpy(rgb, sg_draw_rgb, sizeof(sg_draw_rgb));
    }
}

BOOL_T cylinder_led_has_draw(void)
{
    return sg_draw_valid;
}

int cylinder_led_draw_scroll(void)
{
    return s_draw_scroll;
}

void cylinder_led_set_draw_scroll(int on)
{
    s_draw_scroll = on ? 1 : 0;
}

static const FONT_5X5_T *font_find(char c)
{
    for (uint32_t i = 0; i < sizeof(sg_font) / sizeof(sg_font[0]); i++) {
        if (sg_font[i].key == c) {
            return &sg_font[i];
        }
    }
    return NULL;
}

/** HSV (h 0..255 wheel, s/v 0..255) -> RGB */
static void hsv_to_rgb(uint8_t h, uint8_t s, uint8_t v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (s == 0) {
        *r = v;
        *g = v;
        *b = v;
        return;
    }
    uint8_t region = (uint8_t)(h / 43);
    uint8_t rem = (uint8_t)((h - region * 43) * 6);
    uint8_t p = (uint8_t)((v * (255 - s)) >> 8);
    uint8_t q = (uint8_t)((v * (255 - ((s * rem) >> 8))) >> 8);
    uint8_t t = (uint8_t)((v * (255 - ((s * (255 - rem)) >> 8))) >> 8);
    switch (region) {
    case 0: *r = v; *g = t; *b = p; break;
    case 1: *r = q; *g = v; *b = p; break;
    case 2: *r = p; *g = v; *b = t; break;
    case 3: *r = p; *g = q; *b = v; break;
    case 4: *r = t; *g = p; *b = v; break;
    default: *r = v; *g = p; *b = q; break;
    }
}

static void screen_clear(void)
{
    memset(sg_fb_r, 0, sizeof(sg_fb_r));
    memset(sg_fb_g, 0, sizeof(sg_fb_g));
    memset(sg_fb_b, 0, sizeof(sg_fb_b));
}

static void screen_set_rgb(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b)
{
    if (x < SCREEN_W && y < SCREEN_H) {
        uint32_t i = y * SCREEN_W + x;
        sg_fb_r[i] = r;
        sg_fb_g[i] = g;
        sg_fb_b[i] = b;
    }
}

/** Set pixel from the fixed palette */
static void screen_set(uint32_t x, uint32_t y, uint8_t color)
{
    const uint8_t *rgb = sg_palette[color % PALETTE_CNT];
    screen_set_rgb(x, y, rgb[0], rgb[1], rgb[2]);
}

/** Draw a 5x5 character at (x, y) in screen coordinates using palette color */
static void screen_draw_char(char c, int32_t x, uint32_t y, uint8_t color)
{
    const FONT_5X5_T *f = font_find(c);
    if (NULL == f) {
        return;
    }
    for (uint32_t r = 0; r < 5; r++) {
        for (uint32_t col = 0; col < 5; col++) {
            if (f->rows[r] & (1 << (4 - col))) {
                int32_t px = x + (int32_t)col;
                if (px >= 0 && px < (int32_t)SCREEN_W) {
                    screen_set((uint32_t)px, y + r, color);
                }
            }
        }
    }
}

/** Render scrolling text, shifted left by 'shift' pixel columns */
static void screen_scroll_text(const char *text, uint32_t shift, uint8_t color)
{
    int32_t x = (int32_t)SCREEN_W - (int32_t)shift;
    for (const char *p = text; *p != '\0'; p++) {
        screen_draw_char(*p, x, 0, color);
        x += 6; /* 5 columns + 1 column spacing */
    }
}

/** Draw an 11x5 bitmap centered in the 17x5 display */
static void screen_draw_icon_bits(const uint16_t *icon, uint8_t color, uint8_t level)
{
    const uint8_t *rgb = sg_palette[color % PALETTE_CNT];
    uint32_t x0 = (SCREEN_W - 11) / 2;
    for (uint32_t r = 0; r < 5; r++) {
        for (uint32_t c = 0; c < 11; c++) {
            if (icon[r] & (1 << (10 - c))) {
                screen_set_rgb(x0 + c, r,
                               (uint8_t)((rgb[0] * level) / 255),
                               (uint8_t)((rgb[1] * level) / 255),
                               (uint8_t)((rgb[2] * level) / 255));
            }
        }
    }
}

/* Continuous bar heights in Q16 (0..SCREEN_H<<16) for smooth peak dimming */
static uint32_t sg_bar_q16[SCREEN_W] = {0};

/** Draw 17-band real-time audio spectrum with 5 rows x 255 brightness levels.
 *  The topmost (peak) LED fades smoothly from dark to full instead of popping. */
static void screen_draw_spectrum(void)
{
    /* Palette by height: blue -> cyan -> green -> yellow -> red */
    static const uint8_t bar_color[SCREEN_H] = {3, 5, 2, 4, 1};
    for (uint32_t col = 0; col < SCREEN_W; col++) {
        int v = music_spectrum_get((int)col);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        uint32_t target = (uint32_t)(((uint64_t)v * SCREEN_H * 65536) / 100);
        uint32_t cur = sg_bar_q16[col];
        /* Instant attack for snappy response, gentle release for smooth fade */
        if (target > cur) {
            cur = target;
        } else if (target < cur) {
            cur -= (cur - target) / 3;
        }
        sg_bar_q16[col] = cur;

        for (uint32_t row = 0; row < SCREEN_H; row++) {
            /* row 0 = bottom row, row 4 = top row */
            int32_t fill = (int32_t)cur - (int32_t)(row << 16);
            if (fill <= 0) {
                continue;
            }
            uint32_t level = (fill >= 65536) ? 255
                                             : (uint32_t)(((uint64_t)fill * 255) >> 16);
            if (level == 0) level = 1;
            const uint8_t *pal = sg_palette[bar_color[row]];
            screen_set_rgb(col, SCREEN_H - 1 - row,
                           (uint8_t)((pal[0] * level) / 255),
                           (uint8_t)((pal[1] * level) / 255),
                           (uint8_t)((pal[2] * level) / 255));
        }
    }
}

/** Scrolling text with a cycling rainbow colour gradient */
static void screen_draw_text_rainbow(const char *text, uint32_t frame)
{
    size_t len = (text != NULL) ? strlen(text) : 0;
    if (len == 0) {
        return;
    }
    uint32_t width = (uint32_t)len * 6;
    uint32_t total = width + SCREEN_W;
    uint32_t shift = (frame / 2) % total;
    int32_t x0 = (int32_t)SCREEN_W - (int32_t)shift;

    for (const char *p = text; *p != '\0'; p++, x0 += 6) {
        const FONT_5X5_T *f = font_find(*p);
        if (NULL == f) {
            continue;
        }
        for (uint32_t r = 0; r < 5; r++) {
            for (uint32_t col = 0; col < 5; col++) {
                if ((f->rows[r] & (1 << (4 - col))) == 0) {
                    continue;
                }
                int32_t px = x0 + (int32_t)col;
                if (px < 0 || px >= (int32_t)SCREEN_W) {
                    continue;
                }
                /* Colour moves with both time and position -> flowing rainbow */
                uint8_t hue = (uint8_t)(frame * 3 + (uint32_t)px * 9 + r * 22);
                uint8_t rr, gg, bb;
                hsv_to_rgb(hue, 225, 255, &rr, &gg, &bb);
                screen_set_rgb((uint32_t)px, r, rr, gg, bb);
            }
        }
    }
}

/* ---- Rhythm animation engine: beat-driven, auto-rotating scenes -----------
 * Five animation scenes are composited into an additive light buffer
 * (17x5 screen + 11 bottom LEDs acting as a 6th row). Column 0 and column
 * 16 are neighbours on the cylinder, so horizontal motion wraps seamlessly.
 */
#define FX_PX          (SCREEN_W * SCREEN_H)
#define SCENE_CNT      5
#define SCENE_FRAMES   240   /* ~8.4 s @ 35 ms per frame */
#define TRANS_FRAMES   12    /* ~0.42 s wipe on scene change */

/* 64-entry sine wheel: 128 + 127*sin(2*pi*i/64), value 1..255 */
static const uint8_t sg_sin8[64] = {
    128, 140, 152, 164, 176, 187, 198, 208, 217, 226, 233, 240, 245, 249, 252, 254,
    255, 254, 252, 249, 245, 240, 233, 226, 217, 208, 198, 187, 176, 164, 152, 140,
    128, 115, 103,  91,  79,  68,  57,  47,  38,  29,  22,  15,  10,   6,   3,   1,
      1,   1,   3,   6,  10,  15,  22,  29,  38,  47,  57,  68,  79,  91, 103, 115,
};

static uint8_t s_fx_r[FX_PX], s_fx_g[FX_PX], s_fx_b[FX_PX];
static uint8_t s_bot_r[BOTTOM_LEDS], s_bot_g[BOTTOM_LEDS], s_bot_b[BOTTOM_LEDS];

typedef struct {
    int      scene;
    uint32_t scene_frame;
    uint32_t trans;
    int      bass_env;         /* 0..100 smoothed low-end intensity */
    int      beat_strength;    /* 0..100 strength of the last kick */
    uint32_t beat_tick;        /* last seen music_beat_tick() */
    uint32_t beat_col;         /* origin column of the global beat shock wave */
    uint32_t idle_beat;        /* frame of the last synthetic idle beat */
    int      beat_no;
    int      beat_pulse;
    int      beat_pulse_max;   /* initial pulse of the current kick */
    uint32_t rng;
    int32_t  comet_x[3];       /* Q8 ring position */
    int32_t  comet_v[3];       /* Q8 speed, signed */
    int32_t  rip_x[4];
    int32_t  rip_y[4];
    uint32_t rip_born[4];      /* 0 = free slot */
    uint8_t  rip_hue[4];
    int32_t  drop_y[SCREEN_W]; /* Q8 head position, may start above screen */
    int32_t  drop_v[SCREEN_W];
    int32_t  peak_q8[SCREEN_W];
} DISCO_T;
static DISCO_T s_d;
static int s_disco_last_mode = -1;
static int s_rhythm_auto = 1;   /* 1 = rotate scenes, 0 = locked to one scene */

static uint8_t fx_sin(uint32_t phase)
{
    return sg_sin8[phase & 63];
}

static int32_t fx_abs(int32_t v)
{
    return (v < 0) ? -v : v;
}

/** Shortest signed distance around the 17-column ring */
static int32_t fx_wrap_dx(int32_t dx)
{
    if (dx > 8) dx -= SCREEN_W;
    if (dx < -8) dx += SCREEN_W;
    return dx;
}

static uint32_t fx_wrap_col(int32_t x)
{
    x %= SCREEN_W;
    if (x < 0) x += SCREEN_W;
    return (uint32_t)x;
}

static uint32_t fx_rand(void)
{
    s_d.rng = s_d.rng * 1103515245u + 12345u;
    return s_d.rng >> 16;
}

static uint8_t fx_add8(uint8_t a, uint8_t b)
{
    uint16_t s = (uint16_t)a + (uint16_t)b;
    return (s > 255) ? 255 : (uint8_t)s;
}

static void fx_clear(void)
{
    memset(s_fx_r, 0, sizeof(s_fx_r));
    memset(s_fx_g, 0, sizeof(s_fx_g));
    memset(s_fx_b, 0, sizeof(s_fx_b));
    memset(s_bot_r, 0, sizeof(s_bot_r));
    memset(s_bot_g, 0, sizeof(s_bot_g));
    memset(s_bot_b, 0, sizeof(s_bot_b));
}

static void fx_add(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b)
{
    if (x >= SCREEN_W || y >= SCREEN_H) {
        return;
    }
    uint32_t i = y * SCREEN_W + x;
    s_fx_r[i] = fx_add8(s_fx_r[i], r);
    s_fx_g[i] = fx_add8(s_fx_g[i], g);
    s_fx_b[i] = fx_add8(s_fx_b[i], b);
}

/** Accumulate an HSV pixel (additive blending makes overlaps glow white) */
static void fx_hsv(uint32_t x, uint32_t y, int hue, int sat, int val)
{
    if (val <= 0) {
        return;
    }
    if (val > 255) val = 255;
    uint8_t r, g, b;
    hsv_to_rgb((uint8_t)hue, (uint8_t)sat, (uint8_t)val, &r, &g, &b);
    fx_add(x, y, r, g, b);
}

/** Bottom slot 0..10 = screen columns 3..13, left to right */
static void fx_bot_add(uint32_t slot, uint8_t r, uint8_t g, uint8_t b)
{
    if (slot >= BOTTOM_LEDS) {
        return;
    }
    s_bot_r[slot] = fx_add8(s_bot_r[slot], r);
    s_bot_g[slot] = fx_add8(s_bot_g[slot], g);
    s_bot_b[slot] = fx_add8(s_bot_b[slot], b);
}

static void fx_bot_hsv(uint32_t slot, int hue, int sat, int val)
{
    if (val <= 0 || slot >= BOTTOM_LEDS) {
        return;
    }
    if (val > 255) val = 255;
    uint8_t r, g, b;
    hsv_to_rgb((uint8_t)hue, (uint8_t)sat, (uint8_t)val, &r, &g, &b);
    fx_bot_add(slot, r, g, b);
}

static void disco_scene_init(int scene, uint32_t frame)
{
    (void)scene;
    for (uint32_t k = 0; k < 3; k++) {
        s_d.comet_x[k] = (int32_t)(k * SCREEN_W * 256 / 3);
        s_d.comet_v[k] = (k == 1) ? -210 : (int32_t)(185 + k * 60);
    }
    for (uint32_t c = 0; c < SCREEN_W; c++) {
        s_d.drop_y[c] = (int32_t)((int)(fx_rand() % (SCREEN_H + 3)) << 8);
        s_d.drop_v[c] = 90 + (int32_t)(fx_rand() % 170);
        s_d.peak_q8[c] = 0;
    }
    for (uint32_t i = 0; i < 4; i++) {
        s_d.rip_born[i] = 0;
    }
    (void)frame;
}

static void disco_next_scene(uint32_t frame)
{
    s_d.scene = (s_d.scene + 1) % SCENE_CNT;
    s_d.scene_frame = 0;
    s_d.trans = TRANS_FRAMES;
    disco_scene_init(s_d.scene, frame);
}

/** Spawn a shock wave, reusing the oldest slot when all four are alive */
static void disco_spawn_ripple(uint32_t frame)
{
    int slot = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 4; i++) {
        if (s_d.rip_born[i] == 0) {
            slot = (int)i;
            break;
        }
        if (s_d.rip_born[i] < oldest) {
            oldest = s_d.rip_born[i];
            slot = (int)i;
        }
    }
    if (slot < 0) {
        return;
    }
    s_d.rip_x[slot]   = (int32_t)(fx_rand() % SCREEN_W);
    s_d.rip_y[slot]   = (int32_t)(fx_rand() % SCREEN_H);
    s_d.rip_born[slot] = (frame == 0) ? 1u : frame;
    s_d.rip_hue[slot] = (uint8_t)(s_d.beat_no * 37 + 40);
}

static void disco_on_beat(uint32_t frame, int strength)
{
    disco_spawn_ripple(frame);
    /* A hard kick drops a whole wave of fresh streaks, a soft one only a few */
    int drops = 3 + (strength * 9) / 100;
    for (int k = 0; k < drops; k++) {
        uint32_t c = fx_rand() % SCREEN_W;
        s_d.drop_y[c] = 0;
        s_d.drop_v[c] = 200 + (int32_t)(fx_rand() % 120) + strength;
    }
}

static void disco_reset(uint32_t frame)
{
    /* Keep the scene the user locked when switching display modes */
    int scene = s_d.scene;
    memset(&s_d, 0, sizeof(s_d));
    s_d.scene = scene;
    s_d.rng = 0x1234567u;
    disco_scene_init(s_d.scene, frame);
}

/** State update: real bass envelope + kick onsets, scene timing, idle groove */
static void disco_step(uint32_t frame)
{
    BOOL_T live = music_spectrum_active();
    /* With audio: follow the raw low end. Idle: a slow synthetic groove so the
     * scenes still animate, but it is never mixed with real music. */
    int bass = live ? music_bass_energy()
                    : (int)(30 + (fx_sin((uint32_t)(frame / 4)) - 128) / 4);
    if (bass < 0) bass = 0;
    if (bass > 100) bass = 100;
    s_d.bass_env += (bass - s_d.bass_env) / 2;

    uint32_t tick = music_beat_tick();
    BOOL_T kick = FALSE;
    if (live) {
        kick = (tick != s_d.beat_tick);
        s_d.beat_tick = tick;
        if (kick) {
            s_d.beat_strength = music_bass_flux();
        }
    } else if ((frame - s_d.idle_beat) >= 20) {
        s_d.idle_beat = frame;
        kick = TRUE;
        s_d.beat_strength = 40;
    }
    if (s_d.beat_pulse > 0) {
        s_d.beat_pulse--;
    }
    if (kick) {
        s_d.beat_no++;
        s_d.beat_pulse = (s_d.beat_strength >= 60) ? 8
                       : ((s_d.beat_strength >= 30) ? 6 : 4);
        s_d.beat_pulse_max = s_d.beat_pulse;
        PR_NOTICE("beat #%d strength=%d bass=%d", s_d.beat_no,
                  s_d.beat_strength, s_d.bass_env);
        s_d.beat_col = fx_rand() % SCREEN_W;
        disco_on_beat(frame, s_d.beat_strength);
        /* After ~5.6 s a strong beat can advance the show early */
        if (s_rhythm_auto && s_d.scene_frame >= 160 && s_d.trans == 0 &&
            s_d.beat_strength >= 30) {
            disco_next_scene(frame);
        }
    }
    /* Strong sustained bass also emits secondary waves in the ripple scene */
    if (s_d.scene == 1) {
        uint32_t period = (uint32_t)(30 - s_d.bass_env / 5);
        if ((frame % period) == 0) {
            disco_spawn_ripple(frame);
        }
    }
    if (s_d.trans > 0) {
        s_d.trans--;
    }
    s_d.scene_frame++;
    if (s_rhythm_auto && s_d.scene_frame >= SCENE_FRAMES && s_d.trans == 0) {
        disco_next_scene(frame);
    }
}

/* Scene 0: three comets circling the cylinder with a sinusoidal weave and
 * long fading tails; overlaps add up to a white collision glow. */
static void scene_comet(uint32_t frame)
{
    static const uint8_t tail_lvl[10] = {255, 215, 175, 135, 100, 72, 48, 30, 18, 10};
    int bs = s_d.bass_env;

    /* Faint colour-flow backdrop so the ring never looks empty */
    for (uint32_t y = 0; y < SCREEN_H; y++) {
        for (uint32_t x = 0; x < SCREEN_W; x++) {
            int v = 2 + (fx_sin((uint32_t)((int)(x * 3 + y * 2) + (int)(frame / 3))) >> 6);
            fx_hsv(x, y, (int)(frame * 2 + x * 7 + y * 12), 190, v);
        }
    }
    for (uint32_t k = 0; k < 3; k++) {
        /* Bass line stretches the orbit speed up to ~2x; a kick adds a jolt */
        int32_t sp = s_d.comet_v[k] + (s_d.comet_v[k] * bs) / 100;
        if (s_d.beat_pulse > 0) {
            sp += ((s_d.comet_v[k] > 0) ? 1 : -1) * (120 + s_d.beat_strength * 2);
        }
        s_d.comet_x[k] = (s_d.comet_x[k] + sp) % (SCREEN_W << 8);
        if (s_d.comet_x[k] < 0) {
            s_d.comet_x[k] += (SCREEN_W << 8);
        }
        int32_t hx = s_d.comet_x[k] >> 8;
        int32_t dir = (s_d.comet_v[k] > 0) ? 1 : -1;
        int hue = (int)(k * 85 + frame * 2 + bs / 2);
        int tail = 6 + bs / 14 + ((s_d.beat_pulse > 0) ? 2 : 0);
        if (tail > 10) tail = 10;
        for (int t = 0; t < tail; t++) {
            uint32_t x = fx_wrap_col(hx - dir * t);
            uint32_t ph = (uint32_t)((int)(hx * 4) - t * 3 + (int)(frame / 3));
            int32_t y = 2 + ((int32_t)fx_sin(ph) - 128) / 48;
            if (y < 0) y = 0;
            if (y >= (int32_t)SCREEN_H) y = (int32_t)SCREEN_H - 1;
            int lvl = tail_lvl[t];
            fx_hsv(x, (uint32_t)y, hue + t * 5, 215, lvl);
            if (t < 4 && y > 0) {
                fx_hsv(x, (uint32_t)(y - 1), hue + t * 5, 215, lvl / 3);
            }
            if (t < 4 && y + 1 < (int32_t)SCREEN_H) {
                fx_hsv(x, (uint32_t)(y + 1), hue + t * 5, 215, lvl / 3);
            }
            if (x >= 3 && x <= 13) {
                fx_bot_hsv(x - 3, hue + t * 5, 215, (lvl * 2) / 3);
            }
        }
    }
}

/* Scene 1: circular shock waves spawned by beats (and periodically when idle) */
static void scene_ripple(uint32_t frame)
{
    for (uint32_t y = 0; y < SCREEN_H; y++) {
        for (uint32_t x = 0; x < SCREEN_W; x++) {
            int v = 2 + (fx_sin((uint32_t)((int)(x * 2 + y * 5) + (int)(frame / 4))) >> 7);
            fx_hsv(x, y, (int)(frame + x * 6 + y * 14), 170, v);
        }
    }
    for (uint32_t i = 0; i < 4; i++) {
        if (s_d.rip_born[i] == 0) {
            continue;
        }
        uint32_t age = frame - s_d.rip_born[i];
        /* Louder bass makes the shock front expand faster */
        int32_t rad = (int32_t)(age * (2 + s_d.bass_env / 25));
        if (rad > 56) {
            s_d.rip_born[i] = 0;
            continue;
        }
        int hue = s_d.rip_hue[i] + (int)(rad / 8);
        for (uint32_t y = 0; y < SCREEN_H; y++) {
            for (uint32_t x = 0; x < SCREEN_W; x++) {
                int32_t dx = fx_wrap_dx((int32_t)x - s_d.rip_x[i]);
                int32_t dy = (int32_t)y - s_d.rip_y[i];
                int32_t ax = fx_abs(dx) * 4;
                int32_t ay = fx_abs(dy) * 6;   /* squash the wave vertically */
                int32_t d = (ax > ay) ? (ax + ay / 2) : (ay + ax / 2);
                int32_t diff = fx_abs(d - rad);
                int val = (diff <= 4) ? (255 - (int)diff * 40)
                                      : ((diff <= 12) ? (12 - (int)diff) * 6 : 0);
                if (val > 0) {
                    /* Strong kicks brighten the whole wave front */
                    val = (val * (70 + s_d.beat_strength)) / 100;
                    fx_hsv(x, y, hue + (int)(d / 10), 210, val);
                }
            }
        }
        /* The same wave front sweeps the 11 bottom LEDs */
        for (uint32_t s = 0; s < BOTTOM_LEDS; s++) {
            int32_t d = fx_abs(fx_wrap_dx((int32_t)(3 + s) - s_d.rip_x[i])) * 4;
            int32_t diff = fx_abs(d - rad);
            if (diff <= 4) {
                fx_bot_hsv(s, hue, 210, 255 - (int)diff * 40);
            } else if (diff <= 10) {
                fx_bot_hsv(s, hue, 210, (10 - (int)diff) * 8);
            }
        }
    }
    uint32_t pos = (frame / 2) % BOTTOM_LEDS;
    fx_bot_hsv(pos, (int)(frame * 3), 160, 60);
}

/* Scene 2: music-driven falling light streaks, one per column */
static void scene_rain(uint32_t frame)
{
    int bs = s_d.bass_env;
    int trail = 4 + bs / 25;   /* longer streaks on a heavy bass line */
    for (uint32_t c = 0; c < SCREEN_W; c++) {
        int v = music_spectrum_get((int)c);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        int32_t sp = s_d.drop_v[c] + (s_d.drop_v[c] * (v + bs)) / 200;
        if (s_d.beat_pulse > 0) {
            sp += 60 + bs;
        }
        s_d.drop_y[c] += sp;
        if (s_d.drop_y[c] > (int32_t)((SCREEN_H + 3) << 8)) {
            s_d.drop_y[c] = -((int32_t)(fx_rand() % 4) << 8);
            s_d.drop_v[c] = 90 + (int32_t)(fx_rand() % 170);
        }
        int32_t head = s_d.drop_y[c] >> 8;
        int hue = (int)(c * 11 + frame * 2 + bs / 2);
        for (int t = 0; t < trail; t++) {
            int32_t y = head - t;
            if (y < 0 || y >= (int32_t)SCREEN_H) {
                continue;
            }
            int lvl = (t == 0) ? 255 : (230 >> t);
            fx_hsv(c, (uint32_t)y, hue + t * 7, 225, lvl);
        }
        /* Landing flash on the corresponding bottom LED */
        if (head >= (int32_t)SCREEN_H && c >= 3 && c <= 13) {
            fx_bot_hsv(c - 3, hue, 210, 255 - (int)(head - SCREEN_H) * 60);
        }
    }
    uint32_t pos = (frame / 2) % BOTTOM_LEDS;
    fx_bot_hsv(pos, (int)(frame * 4), 150, 70);
    fx_bot_hsv((pos + BOTTOM_LEDS - 1) % BOTTOM_LEDS, (int)(frame * 4), 150, 35);
}

/* Scene 3: rotating mirrored kaleidoscope ribbons */
static void scene_kaleido(uint32_t frame)
{
    int bs = s_d.bass_env;
    uint32_t rot = frame / 2;
    int petals = 6 + bs / 25;   /* low end opens up the mirrored pattern */
    for (uint32_t y = 0; y < SCREEN_H; y++) {
        for (uint32_t x = 0; x < SCREEN_W; x++) {
            int32_t a = fx_abs(fx_wrap_dx((int32_t)x - (int32_t)(rot % SCREEN_W)));
            uint32_t ph = (uint32_t)((int)(a * petals + y * 7) + (int)(rot * 3));
            int v = 70 + ((int)fx_sin(ph) - 128) * 3 / 4 + bs;
            if (v < 8) v = 8;
            if (v > 255) v = 255;
            fx_hsv(x, y, (int)(a * 13 + y * 17 + rot * 4), 235, v);
            if (fx_sin(ph) > 235) {
                uint8_t w = (uint8_t)(40 + s_d.beat_pulse * 12);
                fx_add(x, y, w, w, w);
            }
        }
    }
    for (uint32_t s = 0; s < BOTTOM_LEDS; s++) {
        uint32_t ph = (uint32_t)(s * 6 + rot * 3);
        int v = 90 + ((int)fx_sin(ph) - 128) * 3 / 4;
        if (v < 10) v = 10;
        if (v > 255) v = 255;
        fx_bot_hsv(s, (int)(rot * 4 + s * 12), 225, v);
    }
}

/* Scene 4: spectrum columns with rolling energy, floating peak caps and sparks */
static void scene_vu(uint32_t frame)
{
    static const int hue_by_row[SCREEN_H] = {5, 45, 95, 140, 170};
    BOOL_T live = music_spectrum_active();
    for (uint32_t c = 0; c < SCREEN_W; c++) {
        int v = live ? music_spectrum_get((int)c)
                     : (int)((fx_sin((uint32_t)((int)(c * 4) + (int)(frame / 2))) * 100) / 255);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        int32_t target = (int32_t)v * SCREEN_H * 256 / 100;
        if (target > s_d.peak_q8[c]) {
            s_d.peak_q8[c] = target;
        } else if (s_d.peak_q8[c] > 0) {
            s_d.peak_q8[c] -= 6;
            if (s_d.peak_q8[c] < 0) s_d.peak_q8[c] = 0;
        }
        for (uint32_t y = 0; y < SCREEN_H; y++) {
            int32_t fill = target - (int32_t)(SCREEN_H - 1 - y) * 256;
            if (fill <= 0) {
                continue;
            }
            int lvl = (fill >= 256) ? 255 : (int)fill;
            uint32_t ph = (uint32_t)((int)(y * 11 + c * 3) - (int)(frame / 2));
            int stripe = (int)fx_sin(ph);
            lvl = (lvl * (185 + (stripe - 128) / 2)) / 255;
            /* Low end pushes the bottom row of every column upwards */
            if (y == SCREEN_H - 1) lvl += s_d.bass_env / 2;
            if (lvl > 255) lvl = 255;
            fx_hsv(c, y, hue_by_row[y] + (int)(frame * 2 + s_d.bass_env / 2), 225, lvl);
        }
        int32_t py = SCREEN_H - 1 - (s_d.peak_q8[c] >> 8);
        if ((s_d.peak_q8[c] >> 8) > 0 && py >= 0 && py < (int32_t)SCREEN_H) {
            fx_add(c, (uint32_t)py, 200, 200, 200);
        }
        if (s_d.beat_pulse >= 4 && (c + (uint32_t)s_d.beat_no) % 3 == 0 && py > 0) {
            fx_hsv(c, (uint32_t)(py - 1), (int)(frame * 5 + c * 9), 150, 210);
        }
    }
    int lit = (s_d.bass_env * (int)BOTTOM_LEDS + 50) / 100;
    for (uint32_t s = 0; s < BOTTOM_LEDS; s++) {
        int d = (int)s - (int)(BOTTOM_LEDS / 2);
        if (d < 0) d = -d;
        if (d <= lit / 2) {
            fx_bot_hsv(s, (int)(190 - d * 24 + frame * 2), 220, 235 - d * 18);
        } else {
            fx_bot_hsv(s, (int)(170 + frame * 2), 200, 12);
        }
    }
}

/** Compose the active scene, beat wash and scene-change wipe, then blit */
static void screen_draw_disco(uint32_t frame)
{
    fx_clear();
    switch (s_d.scene) {
    case 0:  scene_comet(frame);   break;
    case 1:  scene_ripple(frame);  break;
    case 2:  scene_rain(frame);    break;
    case 3:  scene_kaleido(frame); break;
    default: scene_vu(frame);      break;
    }

    /* ---- Global audio-reactive layers, shared by all five scenes ---- */
    int bs = s_d.bass_env;

    /* Sustained low end = contrast stretch, not a flat lift: bright pixels
     * get brighter while the dark background is pulled further down, so the
     * beat-driven flashes stand out instead of washing into a grey haze. */
    if (bs > 0) {
        int gain = 100 + bs / 2;   /* 100..150 % */
        int cut = bs / 8;          /* 0..12 */
        for (uint32_t i = 0; i < FX_PX; i++) {
            int r = (int)((s_fx_r[i] * gain) / 100) - cut;
            int g = (int)((s_fx_g[i] * gain) / 100) - cut;
            int b = (int)((s_fx_b[i] * gain) / 100) - cut;
            s_fx_r[i] = (uint8_t)((r < 0) ? 0 : ((r > 255) ? 255 : r));
            s_fx_g[i] = (uint8_t)((g < 0) ? 0 : ((g > 255) ? 255 : g));
            s_fx_b[i] = (uint8_t)((b < 0) ? 0 : ((b > 255) ? 255 : b));
        }
    }

    /* Every kick fires a bright ring that expands around the cylinder, so the
     * beat is visible no matter which scene happens to be on screen. */
    if (s_d.beat_pulse > 0) {
        /* Age must start at 0 for every kick regardless of its strength,
         * otherwise a soft beat's ring appears mid-way and looks late. */
        int age = s_d.beat_pulse_max - s_d.beat_pulse;
        if (age < 0) age = 0;
        if (age > 8) age = 8;
        int rad = age;
        int hue = (int)(s_d.beat_no * 37 + 20);

        /* Duck the whole screen on the beat, then restore over the pulse.
         * This creates a hard dark->light contrast instead of a small lift. */
        int keep = 100 - s_d.beat_pulse * 7;
        if (keep < 30) keep = 30;
        for (uint32_t i = 0; i < FX_PX; i++) {
            s_fx_r[i] = (uint8_t)((s_fx_r[i] * keep) / 100);
            s_fx_g[i] = (uint8_t)((s_fx_g[i] * keep) / 100);
            s_fx_b[i] = (uint8_t)((s_fx_b[i] * keep) / 100);
        }
        /* Full-brightness ring: the only thing still lit at the beat instant */
        for (uint32_t x = 0; x < SCREEN_W; x++) {
            int32_t d = fx_abs(fx_wrap_dx((int32_t)x - (int32_t)s_d.beat_col));
            if (fx_abs(d - rad) <= 1) {
                for (uint32_t y = 0; y < SCREEN_H; y++) {
                    fx_hsv(x, y, hue + (int)(y * 8 + d * 4), 120, 255);
                }
                if (x >= 3 && x <= 13) {
                    fx_bot_hsv(x - 3, hue, 120, 255);
                }
            }
        }
    }

    /* Bottom bar: a centre-out bass meter that punches outward on each kick */
    int half = (bs * (int)BOTTOM_LEDS + 50) / 200;
    for (uint32_t s = 0; s < BOTTOM_LEDS; s++) {
        int d = fx_abs((int)s - (int)(BOTTOM_LEDS / 2));
        if (d <= half) {
            int lvl2 = 40 + s_d.beat_pulse * 22 + (half - d) * 12;
            fx_bot_hsv(s, (int)(s_d.beat_no * 37 + 200 - d * 10), 180, lvl2);
        } else if (s_d.beat_pulse >= 7) {
            fx_bot_hsv(s, (int)(s_d.beat_no * 37 + 200), 180, 20);
        }
    }

    /* Wipe transition: fade the new scene in behind a sweeping light column */
    if (s_d.trans > 0) {
        uint32_t step = TRANS_FRAMES - s_d.trans;
        int f = (int)(step * 255) / TRANS_FRAMES;
        if (f > 255) f = 255;
        for (uint32_t i = 0; i < FX_PX; i++) {
            s_fx_r[i] = (uint8_t)((s_fx_r[i] * f) / 255);
            s_fx_g[i] = (uint8_t)((s_fx_g[i] * f) / 255);
            s_fx_b[i] = (uint8_t)((s_fx_b[i] * f) / 255);
        }
        for (uint32_t s = 0; s < BOTTOM_LEDS; s++) {
            s_bot_r[s] = (uint8_t)((s_bot_r[s] * f) / 255);
            s_bot_g[s] = (uint8_t)((s_bot_g[s] * f) / 255);
            s_bot_b[s] = (uint8_t)((s_bot_b[s] * f) / 255);
        }
        uint32_t col = (step * SCREEN_W) / TRANS_FRAMES;
        if (col >= SCREEN_W) col = SCREEN_W - 1;
        for (uint32_t y = 0; y < SCREEN_H; y++) {
            fx_hsv(col, y, (int)(frame * 6), 100, 190);
        }
        if (col >= 3 && col <= 13) {
            fx_bot_hsv(col - 3, (int)(frame * 6), 100, 190);
        }
    }

    memcpy(sg_fb_r, s_fx_r, FX_PX);
    memcpy(sg_fb_g, s_fx_g, FX_PX);
    memcpy(sg_fb_b, s_fx_b, FX_PX);
}

int cylinder_led_rhythm_scene(void)
{
    return s_d.scene;
}

void cylinder_led_rhythm_next(void)
{
    disco_next_scene(0);
}

int cylinder_led_rhythm_auto(void)
{
    return s_rhythm_auto;
}

void cylinder_led_set_rhythm_auto(int on)
{
    s_rhythm_auto = on ? 1 : 0;
    s_d.scene_frame = 0;
}

/** Select one of the five scenes and lock the show to it */
void cylinder_led_set_rhythm_scene(int scene)
{
    if (scene < 0 || scene >= SCENE_CNT) {
        return;
    }
    s_rhythm_auto = 0;
    s_d.scene = scene;
    s_d.scene_frame = 0;
    s_d.trans = TRANS_FRAMES;
    disco_scene_init(scene, 0);
}

/** Red 11-LED x 255-level progress bar: 2795 effective steps, the boundary
 *  LED dims continuously instead of popping on. reverse=TRUE grows from the
 *  right edge toward the left (rhythm mode). */
static void bottom_progress(uint32_t screen_slot, int pct, BOOL_T reverse,
                            uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const uint8_t bar_rgb[3] = {255, 30, 30};
    if (screen_slot >= BOTTOM_LEDS) {
        *r = *g = *b = 0;
        return;
    }
    uint32_t order = reverse ? (BOTTOM_LEDS - 1 - screen_slot) : screen_slot;
    uint32_t filled = ((uint32_t)pct * (BOTTOM_LEDS * 255)) / 100;
    uint32_t base = order * 255;
    uint32_t level = (filled > base) ? ((filled - base > 255) ? 255 : (filled - base)) : 0;
    *r = (uint8_t)((bar_rgb[0] * level) / 255);
    *g = (uint8_t)((bar_rgb[1] * level) / 255);
    *b = (uint8_t)((bar_rgb[2] * level) / 255);
}

/** Red sweep running right -> left when rhythm mode has no play progress */
static void bottom_rhythm_idle(uint32_t screen_slot, uint32_t frame,
                               uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const uint8_t bar_rgb[3] = {255, 30, 30};
    uint32_t pos = (frame / 2) % (BOTTOM_LEDS + 3);
    int32_t head = (int32_t)pos - 1;   /* sweeps left -> right */
    int32_t d = (int32_t)screen_slot - head;
    if (d < 0) d = -d;
    uint32_t level = (d == 0) ? 255 : ((d == 1) ? 100 : ((d == 2) ? 32 : 0));
    *r = (uint8_t)((bar_rgb[0] * level) / 255);
    *g = (uint8_t)((bar_rgb[1] * level) / 255);
    *b = (uint8_t)((bar_rgb[2] * level) / 255);
}

/* ---- Clock mode: 3x5 condensed digits fit exactly into 17 columns -------- */
static const uint8_t sg_digit3x5[10][5] = {
    {0x7, 0x5, 0x5, 0x5, 0x7}, /* 0 */
    {0x2, 0x6, 0x2, 0x2, 0x7}, /* 1 */
    {0x7, 0x1, 0x7, 0x4, 0x7}, /* 2 */
    {0x7, 0x1, 0x7, 0x1, 0x7}, /* 3 */
    {0x5, 0x5, 0x7, 0x1, 0x1}, /* 4 */
    {0x7, 0x4, 0x7, 0x1, 0x7}, /* 5 */
    {0x7, 0x4, 0x7, 0x5, 0x7}, /* 6 */
    {0x7, 0x1, 0x2, 0x2, 0x2}, /* 7 */
    {0x7, 0x5, 0x7, 0x5, 0x7}, /* 8 */
    {0x7, 0x5, 0x7, 0x1, 0x7}, /* 9 */
};

static volatile uint32_t s_clock_utc = 0;  /* UTC seconds at calibration */
static volatile uint32_t s_clock_ms = 0;
static BOOL_T s_clock_started = FALSE;
static THREAD_HANDLE s_clock_thread = NULL;

/** Dedicated low-priority thread: HTTP-Date calibration never blocks LEDs */
static void clock_sync_thread(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t utc = music_player_http_time();
        if (utc != 0) {
            s_clock_ms = tal_system_get_millisecond();
            s_clock_utc = utc;
            PR_NOTICE("clock calibrated from HTTP Date: %u", (unsigned)utc);
        }
        tal_system_sleep(1800000); /* refresh every 30 minutes */
    }
}

/** Local time: Tuya time service when synced, HTTP Date + UTC+8 otherwise */
static BOOL_T clock_local(int *hour, int *min, int *sec)
{
    POSIX_TM_S tm = {0};
    if (core_time_check_time_sync() == OPRT_OK &&
        core_time_get_local_time_custom(0, &tm) == OPRT_OK &&
        (tm.tm_year + 1900) >= 2024) {
        *hour = tm.tm_hour;
        *min = tm.tm_min;
        *sec = tm.tm_sec;
        return TRUE;
    }
    if (s_clock_utc == 0) {
        return FALSE;
    }
    uint32_t t = s_clock_utc +
                 (tal_system_get_millisecond() - s_clock_ms) / 1000 + 8 * 3600u;
    *hour = (int)((t / 3600) % 24);
    *min = (int)((t / 60) % 60);
    *sec = (int)(t % 60);
    return TRUE;
}

#define CLOCK_STEP_FRAMES 12   /* one column per ~0.42 s, ~7.1 s per full lap */

/** Write a 3x5 digit into the seamless 17-column clock ring */
static void clock_band_digit(int digit, uint32_t x0, uint8_t lvl[5][SCREEN_W])
{
    if (digit < 0 || digit > 9) {
        return;
    }
    for (uint32_t r = 0; r < 5; r++) {
        for (uint32_t c = 0; c < 3; c++) {
            if (sg_digit3x5[digit][r] & (1 << (2 - c))) {
                lvl[r][(x0 + c) % SCREEN_W] = 255;
            }
        }
    }
}

static void screen_draw_clock(uint32_t frame)
{
    if (!s_clock_started) {
        s_clock_started = TRUE;
        THREAD_CFG_T cfg = {0};
        cfg.stackDepth = 1024 * 16;   /* HTTP Date request needs ~4 KB locals */
        cfg.priority = THREAD_PRIO_1;
        cfg.thrdname = "clock_sync";
        (void)tal_thread_create_and_start(&s_clock_thread, NULL, NULL,
                                          clock_sync_thread, NULL, &cfg);
    }
    int hour = 0, min = 0, sec = 0;
    if (!clock_local(&hour, &min, &sec)) {
        /* Time not synced yet: a soft blue breathing placeholder */
        uint32_t phase = frame % 60;
        uint32_t tri = (phase < 30) ? phase : (60 - phase);
        uint8_t lvl = (uint8_t)(50 + (tri * 160) / 30);
        for (uint32_t x = 0; x < 3; x++) {
            screen_set_rgb(x, 2, 0, lvl / 2, lvl);
        }
        for (uint32_t x = 9; x < 12; x++) {
            screen_set_rgb(x, 2, 0, lvl / 2, lvl);
        }
        return;
    }
    /* Build one full 17-column ring: HH:MM + 1 blank separator column.
     * Ring length equals screen width, so rotating it by (shift % 17)
     * keeps column 16 adjacent to column 0 at all times - no seam. */
    uint8_t lvl[5][SCREEN_W];
    memset(lvl, 0, sizeof(lvl));
    clock_band_digit(hour / 10, 0, lvl);
    clock_band_digit(hour % 10, 4, lvl);
    clock_band_digit(min / 10, 9, lvl);
    clock_band_digit(min % 10, 13, lvl);
    uint8_t dot = (sec & 1) ? 255 : 70;
    lvl[1][7] = dot;
    lvl[3][7] = dot;
    lvl[(uint32_t)sec % SCREEN_H][16] = 220;  /* second tick in the gap column */

    uint32_t shift = frame / CLOCK_STEP_FRAMES;
    for (uint32_t c = 0; c < SCREEN_W; c++) {
        uint32_t bi = (shift + c) % SCREEN_W;
        for (uint32_t r = 0; r < 5; r++) {
            if (lvl[r][bi] == 0) {
                continue;
            }
            uint8_t rr, gg, bb;
            hsv_to_rgb((uint8_t)(frame * 2 + bi * 7 + r * 12), 190,
                       lvl[r][bi], &rr, &gg, &bb);
            screen_set_rgb(c, r, rr, gg, bb);
        }
    }
}

/** Fill sg_frame[] from the RGB framebuffer / mode-specific patterns */
static void render_frame(uint32_t frame)
{
    screen_clear();
    int mode = wifi_portal_get_display_mode();
    int brightness = wifi_portal_get_brightness();
    BOOL_T connected = wifi_portal_is_connected();

    if (mode != s_disco_last_mode) {
        disco_reset(frame);
        s_disco_last_mode = mode;
    }
    if (mode == 1 && connected) {
        disco_step(frame);
    }

    if (mode == 2) {
        /* Display off */
    } else if (!connected) {
        /* Not online: alternate Wi-Fi icon and "WIFI" text */
        if ((frame / 60) % 2 == 0) {
            uint32_t phase = frame % 60;
            uint32_t tri = (phase < 30) ? phase : (60 - phase);
            uint8_t lvl = (uint8_t)(80 + (tri * 175) / 30); /* gentle blue breathing */
            screen_draw_icon_bits(sg_wifi_icon, 3, lvl);
        } else {
            screen_scroll_text("WIFI ", (frame % 60) / 2, 5);
        }
    } else if (mode == 0) {
        /* Spectrum from decoded PCM; all 17 bands spread around full ring */
        if (music_spectrum_active()) {
            screen_draw_spectrum();
        } else {
            memset(sg_bar_q16, 0, sizeof(sg_bar_q16));
        }
    } else if (mode == 1) {
        screen_draw_disco(frame);
    } else if (mode == 3) {
        screen_draw_text_rainbow(wifi_portal_get_scroll_text(), frame);
    } else if (mode == 4 && sg_draw_valid) {
        /* Ring rotation keeps column 16 adjacent to column 0 at all shifts */
        uint32_t shift = s_draw_scroll ? (frame / DRAW_STEP_FRAMES) : 0;
        for (uint32_t y = 0; y < SCREEN_H; y++) {
            for (uint32_t x = 0; x < SCREEN_W; x++) {
                uint32_t src = (shift + x) % SCREEN_W;
                uint32_t si = (y * SCREEN_W + src) * 3;
                uint32_t di = y * SCREEN_W + x;
                sg_fb_r[di] = sg_draw_rgb[si + 0];
                sg_fb_g[di] = sg_draw_rgb[si + 1];
                sg_fb_b[di] = sg_draw_rgb[si + 2];
            }
        }
    } else if (mode == 5) {
        screen_draw_clock(frame);
    }

    int play_pct = wifi_portal_get_play_progress();

    for (uint32_t i = 0; i < PIXEL_NUM; i++) {
        uint8_t r = 0, g = 0, b = 0;
        if (i < SCREEN_W * SCREEN_H) {
            /* 反向盘绕，且屏幕中心(col 8)对准物理 slot 5 */
            uint32_t row  = i / RING_PIXELS;
            uint32_t slot = i % RING_PIXELS;
            uint32_t screen_col = (SCREEN_W / 2 + CENTER_SLOT + SCREEN_W - slot) % SCREEN_W;
            uint32_t idx = row * SCREEN_W + screen_col;
            r = sg_fb_r[idx];
            g = sg_fb_g[idx];
            b = sg_fb_b[idx];
        } else if (mode != 2) {
            uint32_t slot = i - SCREEN_W * SCREEN_H;
            /* Bottom 11 LEDs follow the same screen coordinate system:
             * screen col 3..13 corresponds to slot 10..0 (left -> right). */
            uint32_t screen_slot = BOTTOM_LEDS - 1 - slot;
            if (bt_audio_state() >= 1) {
                /* Bluetooth connected: bottom bar stays lit with a smooth blue breath */
                uint32_t phase = frame % 60;
                uint32_t tri = (phase < 30) ? phase : (60 - phase);
                uint32_t lvl = 45 + (tri * 210) / 30; /* 45..255, never fully off */
                const uint8_t *rgb = sg_palette[3];   /* blue */
                r = (uint8_t)((rgb[0] * lvl) / 255);
                g = (uint8_t)((rgb[1] * lvl) / 255);
                b = (uint8_t)((rgb[2] * lvl) / 255);
            } else if (mode == 1 && connected) {
                /* Rhythm: red progress bar filling left -> right; when there
                 * is no progress yet, a red sweep runs left -> right instead */
                if (play_pct >= 0) {
                    bottom_progress(screen_slot, play_pct, FALSE, &r, &g, &b);
                } else {
                    bottom_rhythm_idle(screen_slot, frame, &r, &g, &b);
                }
            } else if (play_pct >= 0) {
                bottom_progress(screen_slot, play_pct, FALSE, &r, &g, &b);
            } else {
                uint32_t pos = (frame / 2) % BOTTOM_LEDS;
                uint32_t d = (screen_slot + BOTTOM_LEDS - pos) % BOTTOM_LEDS;
                const uint8_t *rgb = sg_palette[(d == 0) ? 7 : (d < 3 ? 3 : 0)];
                r = rgb[0];
                g = rgb[1];
                b = rgb[2];
            }
        }
        sg_frame[i].red   = (uint8_t)((r * brightness) / 100);
        sg_frame[i].green = (uint8_t)((g * brightness) / 100);
        sg_frame[i].blue  = (uint8_t)((b * brightness) / 100);
        sg_frame[i].cold  = 0;
        sg_frame[i].warm  = 0;
    }
}

static void user_main(void)
{
    OPERATE_RET rt;
    PIXEL_DRIVER_CONFIG_T drv_cfg = {
        .port     = TUYA_SPI_NUM_1,   /* SPI1 MOSI = GPIO4 = header pin 4 */
        .line_seq = GRB_ORDER,        /* WS2812 wire order: G,R,B */
    };
    PIXEL_DEV_CONFIG_T dev_cfg = {
        .pixel_num        = PIXEL_NUM,
        .pixel_resolution = COLOR_MAX,
    };

    tal_log_init(TAL_LOG_LEVEL_DEBUG, 4096, (TAL_LOG_OUTPUT_CB)tkl_log_output);

    /* P9 on-board LED heartbeat: proves the main render loop is alive */
    TUYA_GPIO_BASE_CFG_T hb_cfg = {0};
    hb_cfg.direct = TUYA_GPIO_OUTPUT;
    hb_cfg.mode   = TUYA_GPIO_PUSH_PULL;
    hb_cfg.level  = TUYA_GPIO_LEVEL_HIGH;
    if (tkl_gpio_init(HEARTBEAT_LED_PIN, &hb_cfg) != OPRT_OK) {
        PR_ERR("P9 heartbeat LED init fail");
    }

    PR_NOTICE("cylinder_led pixel screen: %d pixels, %d per turn", PIXEL_NUM, RING_PIXELS);
    TUYA_CALL_ERR_LOG(music_player_init());
    TUYA_CALL_ERR_LOG(wifi_portal_start());
    bt_audio_init();

    rt = tdd_ws2812_driver_register(PIXEL_DEVICE_NAME, &drv_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("ws2812 driver register failed: %d", rt);
        return;
    }

    rt = tdl_pixel_dev_find(PIXEL_DEVICE_NAME, &sg_pixel);
    if (OPRT_OK != rt) {
        PR_ERR("pixel device find failed: %d", rt);
        return;
    }

    rt = tdl_pixel_dev_open(sg_pixel, &dev_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("pixel device open failed: %d", rt);
        return;
    }

    uint32_t frame = 0;
    uint32_t hb_ms = tal_system_get_millisecond();
    BOOL_T hb_on = TRUE;
    while (1) {
        render_frame(frame++);
        tdl_pixel_set_multi_color(sg_pixel, 0, PIXEL_NUM, sg_frame);
        tdl_pixel_dev_refresh(sg_pixel);
        uint32_t now = tal_system_get_millisecond();
        if (now - hb_ms >= HEARTBEAT_MS) {
            hb_ms = now;
            hb_on = !hb_on;
            (void)tkl_gpio_write(HEARTBEAT_LED_PIN,
                                 hb_on ? TUYA_GPIO_LEVEL_HIGH : TUYA_GPIO_LEVEL_LOW);
        }
        tal_system_sleep(FRAME_DELAY_MS);
    }
}

static THREAD_HANDLE ty_app_thread = NULL;

static void tuya_app_thread(void *arg)
{
    (void)arg;
    user_main();
    tal_thread_delete(ty_app_thread);
    ty_app_thread = NULL;
}

void tuya_app_main(void)
{
    THREAD_CFG_T thrd_param = {0};
    thrd_param.stackDepth = 1024 * 6;
    thrd_param.priority   = THREAD_PRIO_1;
    thrd_param.thrdname   = "cylinder_led";

    tal_thread_create_and_start(&ty_app_thread, NULL, NULL, tuya_app_thread, NULL, &thrd_param);
}
