/*
 * findyourframe UI: screens from the UI mockup (cream / forest green / yellow / sky blue, Nunito).
 * Every public function takes the LVGL lock itself; LVGL callbacks only post commands to the app queue.
 */
#include "fyf_ui.h"

#include <stdio.h>
#include <string.h>

#include "bsp/display.h"
#include "bsp/esp_mosaico.h"
#include "esp_log.h"
#include "misc/cache/instance/lv_image_cache.h"
#include "widgets/canvas/lv_canvas.h"

static const char *TAG = "fyf_ui";

#define SCR_W 480
#define SCR_H 480

/* Mockup palette */
#define C_CREAM  0xF6EEDC
#define C_GREEN  0x3F5B33
#define C_INK    0x23301F
#define C_YELLOW 0xF2CD74
#define C_BLUE   0xA8CCE0
#define C_CORAL  0xC85340
#define C_SAGE   0xA8C68F
#define C_PINK   0xDB9580
#define C_WHITE  0xFFFFFF
#define C_TRACK  0xE4D9C2
#define C_MUTED  0x7A7466

extern const uint8_t nunito_800_ttf_start[] asm("_binary_nunito_800_ttf_start");
extern const uint8_t nunito_800_ttf_end[] asm("_binary_nunito_800_ttf_end");
extern const uint8_t nunito_700_ttf_start[] asm("_binary_nunito_700_ttf_start");
extern const uint8_t nunito_700_ttf_end[] asm("_binary_nunito_700_ttf_end");
/* Noto Sans SC Bold, 3755 common characters + pinyin: Chinese words in the BM / Mandarin bonus round. */
extern const uint8_t cjk_700_ttf_start[] asm("_binary_cjk_700_ttf_start");
extern const uint8_t cjk_700_ttf_end[] asm("_binary_cjk_700_ttf_end");

static const lv_font_t *f_title; /* 46 px ExtraBold */
static const lv_font_t *f_big;   /* 38 px ExtraBold */
static const lv_font_t *f_med;   /* 30 px ExtraBold */
static const lv_font_t *f_body;  /* 24 px Bold */

static QueueHandle_t s_queue;
static uint16_t *s_preview_buf;
static int s_preview_w, s_preview_h;

static lv_obj_t *s_canvas;       /* valid only while the camera screen is shown */
static lv_obj_t *s_flash;
static volatile bool s_preview_pending;

static lv_obj_t *s_grid_cards[200];
static int s_grid_count;
static lv_obj_t *s_detail_name, *s_detail_fact, *s_detail_pill;
static lv_obj_t *s_result_title;
static lv_obj_t *s_sos_status;
static lv_obj_t *s_result_btns[2];
static lv_obj_t *s_lesson_bar, *s_lesson_label;

static lv_image_dsc_t s_result_dsc, s_detail_dsc;
static lv_image_dsc_t s_thumb_dsc[200];

/* ------------------------------------------------------------ helpers */

static void post(ui_cmd_type_t type, int32_t arg)
{
    ui_cmd_t cmd = {.type = type, .arg = arg};
    if (s_queue) {
        xQueueSend(s_queue, &cmd, 0);
    }
}

static void cmd_event_cb(lv_event_t *e)
{
    post((ui_cmd_type_t)(intptr_t)lv_event_get_user_data(e), 0);
}

static void find_event_cb(lv_event_t *e)
{
    post(UI_CMD_OPEN_FIND, (int32_t)(intptr_t)lv_event_get_user_data(e));
}

static lv_obj_t *new_screen(uint32_t bg)
{
    /* Leaving any screen invalidates screen-specific pointers. */
    s_canvas = NULL;
    s_flash = NULL;
    s_grid_count = 0;
    s_detail_name = s_detail_fact = s_detail_pill = NULL;
    s_result_title = NULL;
    s_sos_status = NULL;
    s_result_btns[0] = s_result_btns[1] = NULL;
    s_lesson_bar = s_lesson_label = NULL;

    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_set_style_border_width(scr, 0, 0);
    return scr;
}

static void load(lv_obj_t *scr)
{
    lv_screen_load_anim(scr, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, true);
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t *text(lv_obj_t *parent, const char *str, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, str);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

static lv_obj_t *button(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int radius, const char *label,
                        const lv_font_t *font, uint32_t fg, ui_cmd_type_t cmd)
{
    lv_obj_t *b = box(parent, x, y, w, h, bg, radius);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_transform_scale(b, 240, LV_STATE_PRESSED);
    lv_obj_set_style_transform_pivot_x(b, w / 2, 0);
    lv_obj_set_style_transform_pivot_y(b, h / 2, 0);
    lv_obj_add_event_cb(b, cmd_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)cmd);
    if (label) {
        lv_obj_t *l = text(b, label, font, fg);
        lv_obj_center(l);
    }
    return b;
}

static void back_arrow(lv_obj_t *parent)
{
    lv_obj_t *b = button(parent, 20, 20, 64, 64, C_GREEN, LV_RADIUS_CIRCLE, LV_SYMBOL_LEFT, &lv_font_montserrat_28,
                         C_WHITE, UI_CMD_BACK);
    lv_obj_move_foreground(b);
}

static void init_image(lv_image_dsc_t *d, const uint16_t *px, int w, int h)
{
    memset(d, 0, sizeof(*d));
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = LV_COLOR_FORMAT_RGB565;
    d->header.w = w;
    d->header.h = h;
    d->header.stride = w * 2;
    d->data = (const uint8_t *)px;
    d->data_size = (uint32_t)(w * h * 2);
}

static lv_obj_t *photo(lv_obj_t *parent, lv_image_dsc_t *dsc, int size)
{
    lv_image_cache_drop(dsc);
    lv_obj_t *img = lv_image_create(parent);
    lv_image_set_src(img, dsc);
    lv_obj_set_size(img, size, size);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    return img;
}

/* Mockup flower: four coral petals and a yellow centre. */
static void flower(lv_obj_t *parent, int cx, int cy, int r)
{
    const int off = r;
    const int pos[4][2] = {{0, -off}, {off, 0}, {0, off}, {-off, 0}};
    for (int i = 0; i < 4; ++i) {
        box(parent, cx + pos[i][0] - r, cy + pos[i][1] - r, 2 * r, 2 * r, C_CORAL, LV_RADIUS_CIRCLE);
    }
    box(parent, cx - r * 2 / 3, cy - r * 2 / 3, r * 4 / 3, r * 4 / 3, C_YELLOW, LV_RADIUS_CIRCLE);
}

static bool lock(void)
{
    if (!bsp_display_lock(-1)) {
        ESP_LOGE(TAG, "LVGL lock failed");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ init */

/* with_cjk: only the lesson-bar size needs Chinese (one font instance keeps RAM use low). */
static const lv_font_t *load_font(const uint8_t *start, const uint8_t *end, int px, const lv_font_t *fallback,
                                  bool with_cjk)
{
    lv_font_t *f = lv_tiny_ttf_create_data(start, (size_t)(end - start), px);
    if (!f) {
        ESP_LOGW(TAG, "Nunito %dpx failed, using built-in font", px);
        return fallback;
    }
    f->fallback = &lv_font_montserrat_28; /* arrows / symbols */
    if (with_cjk) {
        lv_font_t *cjk =
            lv_tiny_ttf_create_data(cjk_700_ttf_start, (size_t)(cjk_700_ttf_end - cjk_700_ttf_start), px);
        if (cjk) {
            cjk->fallback = &lv_font_montserrat_28;
            f->fallback = cjk; /* Chinese characters / pinyin tones, then symbols */
        }
    }
    return f;
}

/* Triple-tap anywhere on the screen = SOS (demo). */
static void triple_tap_cb(lv_event_t *e)
{
    (void)e;
    static uint32_t taps[3];
    taps[0] = taps[1];
    taps[1] = taps[2];
    taps[2] = lv_tick_get();
    if (taps[0] && taps[2] - taps[0] < 800) {
        taps[0] = taps[1] = taps[2] = 0;
        post(UI_CMD_BTN_SOS, 0);
    }
}

void fyf_ui_show_sos(void)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CORAL);
    lv_obj_t *t = text(scr, "SOS", f_title, C_WHITE);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 70);
    lv_obj_t *ring = box(scr, (SCR_W - 150) / 2, 140, 150, 150, C_WHITE, LV_RADIUS_CIRCLE);
    lv_obj_t *bell = text(ring, LV_SYMBOL_BELL, &lv_font_montserrat_36, C_CORAL);
    lv_obj_set_style_transform_scale(bell, 512, 0);
    lv_obj_center(bell);
    lv_obj_t *b = text(scr, "Calling your grown-up.\nStay where you are!", f_med, C_WHITE);
    lv_obj_align(b, LV_ALIGN_TOP_MID, 0, 296);
    button(scr, 28, 392, 424, 72, C_WHITE, 36, "I'm OK", f_big, C_CORAL, UI_CMD_BACK);
    lv_obj_t *status = text(scr, "Sending to your grown-up's phone...", f_body, C_WHITE);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 28);
    load(scr);
    s_sos_status = status;
    bsp_display_unlock();
}

void fyf_ui_sos_status(const char *msg, bool ok)
{
    if (!lock()) {
        return;
    }
    if (s_sos_status) {
        lv_label_set_text(s_sos_status, msg);
        lv_obj_set_style_text_color(s_sos_status, lv_color_hex(ok ? C_YELLOW : C_WHITE), 0);
    }
    bsp_display_unlock();
}

esp_err_t fyf_ui_init(uint16_t *preview_buffer, int width, int height, QueueHandle_t cmd_queue)
{
    s_preview_buf = preview_buffer;
    s_preview_w = width;
    s_preview_h = height;
    s_queue = cmd_queue;
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    f_title = load_font(nunito_800_ttf_start, nunito_800_ttf_end, 46, &lv_font_montserrat_36, false);
    f_big = load_font(nunito_800_ttf_start, nunito_800_ttf_end, 38, &lv_font_montserrat_36, false);
    f_med = load_font(nunito_800_ttf_start, nunito_800_ttf_end, 30, &lv_font_montserrat_28, true);
    f_body = load_font(nunito_700_ttf_start, nunito_700_ttf_end, 24, &lv_font_montserrat_20, false);
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER) {
            lv_indev_add_event_cb(in, triple_tap_cb, LV_EVENT_PRESSED, NULL);
        }
    }
    bsp_display_unlock();
    return ESP_OK;
}

/* ------------------------------------------------------------ 1. welcome */

void fyf_ui_show_welcome(const char *child_name)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, cmd_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)UI_CMD_START);

    char hello[48];
    snprintf(hello, sizeof(hello), "Hello, %s!", child_name);
    lv_obj_t *t = text(scr, hello, f_title, C_INK);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 36);

    /* smiley */
    const int d = 250, x0 = (SCR_W - d) / 2, y0 = 112;
    box(scr, x0, y0, d, d, C_YELLOW, LV_RADIUS_CIRCLE);
    box(scr, x0 + 72, y0 + 86, 34, 34, C_INK, LV_RADIUS_CIRCLE);
    box(scr, x0 + d - 72 - 34, y0 + 86, 34, 34, C_INK, LV_RADIUS_CIRCLE);
    box(scr, x0 + 34, y0 + 128, 40, 40, C_PINK, LV_RADIUS_CIRCLE);
    box(scr, x0 + d - 34 - 40, y0 + 128, 40, 40, C_PINK, LV_RADIUS_CIRCLE);
    lv_obj_t *smile = lv_arc_create(scr);
    lv_obj_set_size(smile, 130, 130);
    lv_obj_set_pos(smile, x0 + (d - 130) / 2, y0 + 62);
    lv_arc_set_bg_angles(smile, 0, 0);
    lv_arc_set_angles(smile, 30, 150);
    lv_obj_remove_style(smile, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(smile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_opa(smile, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(smile, lv_color_hex(C_INK), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(smile, 14, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(smile, true, LV_PART_INDICATOR);

    lv_obj_t *tap = text(scr, "Tap to start", f_med, C_INK);
    lv_obj_align(tap, LV_ALIGN_BOTTOM_MID, 0, -30);
    load(scr);
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 3. home */

void fyf_ui_show_home(int volume_level)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    button(scr, 28, 28, 424, 250, C_GREEN, 44, "Explore", f_title, C_WHITE, UI_CMD_EXPLORE);

    /* Volume button in the Explore tile's corner: speaker + 1-3 bars. */
    lv_obj_t *vol = button(scr, 452 - 96, 44, 80, 64, C_YELLOW, 32, NULL, NULL, 0, UI_CMD_VOLUME);
    lv_obj_t *spk = text(vol, LV_SYMBOL_VOLUME_MAX, &lv_font_montserrat_20, C_INK);
    lv_obj_align(spk, LV_ALIGN_LEFT_MID, 12, 0);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *bar = box(vol, 44 + i * 9, 40 - i * 8, 6, 12 + i * 8, i <= volume_level ? C_INK : C_TRACK, 3);
        (void)bar;
    }
    button(scr, 28, 302, 200, 150, C_YELLOW, 40, "Tasks", f_med, C_INK, UI_CMD_TASKS);
    button(scr, 252, 302, 200, 150, C_BLUE, 40, "My finds", f_med, C_INK, UI_CMD_FINDS);
    load(scr);
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 6. tasks (today's quest) */

/* Mockup mug (home items) and apple (healthy food) icons. */
static void mug(lv_obj_t *parent, int cx, int cy)
{
    box(parent, cx - 50, cy - 50, 84, 96, C_BLUE, 14);
    lv_obj_t *handle = box(parent, cx + 22, cy - 28, 48, 52, C_WHITE, LV_RADIUS_CIRCLE);
    lv_obj_set_style_border_width(handle, 12, 0);
    lv_obj_set_style_border_color(handle, lv_color_hex(C_BLUE), 0);
}

static void apple(lv_obj_t *parent, int cx, int cy)
{
    box(parent, cx - 52, cy - 44, 104, 104, C_CORAL, LV_RADIUS_CIRCLE);
    box(parent, cx + 2, cy - 72, 36, 26, C_GREEN, 18);
}

void fyf_ui_show_tasks(int theme)
{
    static const char *names[] = {"Plants", "Home items", "Healthy food"};
    if (theme < 0 || theme > 2) {
        theme = 0;
    }
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_SAGE);
    lv_obj_t *t = text(scr, "Today's quest", f_big, C_INK);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 20, 30);
    lv_obj_t *card = box(scr, 28, 100, 424, 290, C_WHITE, 44);
    if (theme == 0) {
        flower(card, 212, 105, 36);
    } else if (theme == 1) {
        mug(card, 202, 110);
    } else {
        apple(card, 212, 115);
    }
    lv_obj_t *p = text(card, names[theme], f_big, C_INK);
    lv_obj_align(p, LV_ALIGN_BOTTOM_MID, 0, -34);
    char tomorrow[48];
    snprintf(tomorrow, sizeof(tomorrow), "Tomorrow: %s", names[(theme + 1) % 3]);
    lv_obj_t *n = text(scr, tomorrow, f_body, C_INK);
    lv_obj_align(n, LV_ALIGN_BOTTOM_MID, 0, -30);
    back_arrow(scr);
    load(scr);
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 5. camera */

static void corner(lv_obj_t *parent, int x, int y, int dx, int dy)
{
    const int len = 76, th = 12;
    box(parent, dx > 0 ? x : x - len, y - th / 2, len, th, C_YELLOW, th / 2);
    box(parent, x - th / 2, dy > 0 ? y : y - len, th, len, C_YELLOW, th / 2);
}

static void preview_async(void *arg)
{
    (void)arg;
    s_preview_pending = false;
    if (!s_canvas) {
        return;
    }
    lv_draw_buf_t *db = lv_canvas_get_draw_buf(s_canvas);
    if (db) {
        lv_draw_buf_invalidate_cache(db, NULL);
        lv_image_cache_drop(db);
    }
    lv_obj_invalidate(s_canvas);
}

void fyf_ui_show_camera(void)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_INK);
    lv_obj_t *canvas = lv_canvas_create(scr);
    lv_obj_set_size(canvas, SCR_W, SCR_H);
    lv_obj_set_pos(canvas, 0, 0);
    lv_canvas_set_buffer(canvas, s_preview_buf, s_preview_w, s_preview_h, LV_COLOR_FORMAT_RGB565);
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(canvas, cmd_event_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)UI_CMD_CAPTURE);
    lv_obj_add_event_cb(canvas, cmd_event_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)UI_CMD_DEMO_DANGER);

    corner(scr, 44, 44, +1, +1);
    corner(scr, SCR_W - 44, 44, -1, +1);
    corner(scr, 44, SCR_H - 44, +1, -1);
    corner(scr, SCR_W - 44, SCR_H - 44, -1, -1);

    lv_obj_t *hint = box(scr, 0, 0, 300, 44, C_INK, 22);
    lv_obj_set_style_bg_opa(hint, LV_OPA_60, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -70);
    lv_obj_t *ht = text(hint, "Press the orange button!", f_body, C_YELLOW);
    lv_obj_center(ht);

    back_arrow(scr);

    lv_obj_t *flash = box(scr, 0, 0, SCR_W, SCR_H, C_WHITE, 0);
    lv_obj_add_flag(flash, LV_OBJ_FLAG_HIDDEN);

    load(scr);
    s_canvas = canvas;
    s_flash = flash;
    bsp_display_unlock();
}

void fyf_ui_preview_invalidate(void)
{
    if (!s_canvas || s_preview_pending) {
        return;
    }
    s_preview_pending = true;
    if (lv_async_call(preview_async, NULL) != LV_RESULT_OK) {
        s_preview_pending = false;
    }
}

void fyf_ui_capture_flash(void)
{
    if (!lock()) {
        return;
    }
    if (s_flash) {
        lv_obj_remove_flag(s_flash, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(s_flash, LV_OPA_COVER, 0);
        lv_obj_move_foreground(s_flash);
        lv_obj_fade_out(s_flash, 350, 0);
    }
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 7. result */

void fyf_ui_show_result(const uint16_t *rgb565, int width, int height)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    init_image(&s_result_dsc, rgb565, width, height);
    lv_obj_t *frame = box(scr, (SCR_W - 270) / 2, 22, 270, 270, C_WHITE, 36);
    lv_obj_set_style_clip_corner(frame, true, 0);
    lv_obj_t *img = photo(frame, &s_result_dsc, 270);
    lv_obj_center(img);

    lv_obj_t *t = text(scr, "Nice photo!", f_title, C_GREEN);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(t, 440);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 302);
    s_result_title = t;

    s_result_btns[0] = button(scr, 28, 372, 200, 92, C_BLUE, 46, "Take Again", f_med, C_INK, UI_CMD_RETAKE);
    s_result_btns[1] = button(scr, 252, 372, 200, 92, C_GREEN, 46, "Keep it", f_med, C_WHITE, UI_CMD_KEEP);
    s_lesson_bar = box(scr, 28, 372, 424, 92, C_YELLOW, 46);
    s_lesson_label = text(s_lesson_bar, "", f_med, C_INK);
    lv_label_set_long_mode(s_lesson_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(s_lesson_label, 400);
    lv_obj_center(s_lesson_label);
    lv_obj_add_flag(s_lesson_bar, LV_OBJ_FLAG_HIDDEN);
    load(scr);
    bsp_display_unlock();
}

void fyf_ui_update_result(const char *name, find_state_t state)
{
    if (!lock()) {
        return;
    }
    if (s_result_title && name && name[0]) {
        char buf[48];
        snprintf(buf, sizeof(buf), "%s!", name);
        lv_label_set_text(s_result_title, buf);
        lv_obj_set_style_text_color(s_result_title, lv_color_hex(state == FIND_DANGER ? C_CORAL : C_GREEN), 0);
    }
    bsp_display_unlock();
}

static void pulse_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_transform_scale((lv_obj_t *)obj, v, 0);
}

void fyf_ui_lesson(lesson_ui_t phase, const char *word)
{
    fyf_ui_lesson_heard(phase, word, NULL);
}

void fyf_ui_lesson_heard(lesson_ui_t phase, const char *word, const char *heard)
{
    if (!lock()) {
        return;
    }
    if (s_lesson_bar) {
        const bool show = phase != LESSON_HIDDEN;
        for (int i = 0; i < 2; ++i) {
            if (s_result_btns[i]) {
                if (show) {
                    lv_obj_add_flag(s_result_btns[i], LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_remove_flag(s_result_btns[i], LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        if (show) {
            lv_obj_remove_flag(s_lesson_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_lesson_bar, LV_OBJ_FLAG_HIDDEN);
        }
        char buf[64];
        uint32_t bg = C_YELLOW, fg = C_INK;
        switch (phase) {
        case LESSON_LISTEN: /* just the word, big: the voice does the teaching */
            snprintf(buf, sizeof(buf), "%s", word ? word : "");
            break;
        case LESSON_CHECKING:
            snprintf(buf, sizeof(buf), "%s", word ? word : "");
            bg = C_TRACK;
            break;
        case LESSON_GREAT:
            snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Great job!");
            bg = C_GREEN;
            fg = C_WHITE;
            break;
        case LESSON_AGAIN:
            snprintf(buf, sizeof(buf), "Try again!");
            bg = C_BLUE;
            break;
        case LESSON_THINKING:
            snprintf(buf, sizeof(buf), "...");
            bg = C_TRACK;
            break;
        case LESSON_TALKING:
            snprintf(buf, sizeof(buf), "%s", word && word[0] ? word : "...");
            bg = C_BLUE;
            break;
        default:
            buf[0] = '\0';
            break;
        }
        lv_obj_set_style_bg_color(s_lesson_bar, lv_color_hex(bg), 0);
        lv_obj_set_style_text_color(s_lesson_label, lv_color_hex(fg), 0);
        lv_label_set_text(s_lesson_label, buf);
        if (phase == LESSON_LISTEN) { /* gentle pulse so kids know to talk */
            lv_obj_set_style_transform_pivot_x(s_lesson_bar, 212, 0);
            lv_obj_set_style_transform_pivot_y(s_lesson_bar, 46, 0);
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, s_lesson_bar);
            lv_anim_set_values(&a, 256, 272);
            lv_anim_set_duration(&a, 500);
            lv_anim_set_reverse_duration(&a, 500);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&a, pulse_anim_cb);
            lv_anim_start(&a);
        } else {
            lv_anim_delete(s_lesson_bar, NULL);
            lv_obj_set_style_transform_scale(s_lesson_bar, 256, 0);
        }
    }
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 2. my finds */

static void card_status(lv_obj_t *card, const char *name, find_state_t state)
{
    lv_obj_t *label = lv_obj_get_child(card, 1);
    if (!label) {
        return;
    }
    if (state == FIND_PENDING) {
        lv_label_set_text(label, "Thinking...");
        lv_obj_set_style_text_color(label, lv_color_hex(C_MUTED), 0);
    } else {
        lv_label_set_text(label, name && name[0] ? name : "Mystery!");
        lv_obj_set_style_text_color(label, lv_color_hex(state == FIND_DANGER ? C_CORAL : C_INK), 0);
    }
}

void fyf_ui_show_finds(const fyf_find_t *finds, int count)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    lv_obj_t *title = text(scr, "My finds", f_big, C_INK);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 20, 28);

    lv_obj_t *list = lv_obj_create(scr);
    lv_obj_set_pos(list, 0, 100);
    lv_obj_set_size(list, SCR_W, SCR_H - 100);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_left(list, 28, 0);
    lv_obj_set_style_pad_right(list, 40, 0);
    lv_obj_set_style_pad_top(list, 4, 0);
    lv_obj_set_style_pad_bottom(list, 28, 0);
    lv_obj_set_style_pad_row(list, 20, 0);
    lv_obj_set_style_pad_column(list, 20, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_ON);
    lv_obj_set_style_width(list, 12, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(list, 6, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(list, lv_color_hex(C_GREEN), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_right(list, 8, LV_PART_SCROLLBAR);

    if (count == 0) {
        lv_obj_t *empty = text(list, "No finds yet!\nPress the orange\nbutton to explore.", f_med, C_INK);
        lv_obj_set_width(empty, 400);
    }
    /* Newest first, like a camera roll. */
    int shown = 0;
    for (int i = count - 1; i >= 0 && shown < 200; --i, ++shown) {
        lv_obj_t *card = box(list, 0, 0, 196, 232, C_WHITE, 32);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_transform_scale(card, 240, LV_STATE_PRESSED);
        lv_obj_set_style_transform_pivot_x(card, 98, 0);
        lv_obj_set_style_transform_pivot_y(card, 116, 0);
        lv_obj_add_event_cb(card, find_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *frame = box(card, 18, 16, FYF_THUMB_SIZE, FYF_THUMB_SIZE, C_TRACK, 24);
        lv_obj_set_style_clip_corner(frame, true, 0);
        if (finds[i].thumb) {
            init_image(&s_thumb_dsc[i], finds[i].thumb, FYF_THUMB_SIZE, FYF_THUMB_SIZE);
            lv_image_cache_drop(&s_thumb_dsc[i]);
            lv_obj_t *img = lv_image_create(frame);
            lv_image_set_src(img, &s_thumb_dsc[i]);
            lv_obj_center(img);
        }
        lv_obj_t *label = text(card, "", f_body, C_INK);
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(label, 180);
        lv_obj_align(label, LV_ALIGN_BOTTOM_MID, 0, -12);
        card_status(card, finds[i].name, finds[i].state);
        if (i < (int)(sizeof(s_grid_cards) / sizeof(s_grid_cards[0]))) {
            s_grid_cards[i] = card;
        }
    }
    back_arrow(scr);
    load(scr);
    s_grid_count = count;
    bsp_display_unlock();
}

void fyf_ui_update_find(int index, const char *name, find_state_t state)
{
    if (!lock()) {
        return;
    }
    if (index >= 0 && index < s_grid_count && s_grid_cards[index]) {
        card_status(s_grid_cards[index], name, state);
    }
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 4. detail */

static void detail_texts(const char *name, const char *fact, find_state_t state)
{
    if (!s_detail_name) {
        return;
    }
    if (state == FIND_PENDING) {
        lv_label_set_text(s_detail_name, "Hmm...");
        lv_label_set_text(s_detail_fact, "I'm still looking!");
        lv_obj_set_style_bg_color(s_detail_pill, lv_color_hex(C_TRACK), 0);
    } else {
        lv_label_set_text(s_detail_name, name && name[0] ? name : "Mystery!");
        lv_label_set_text(s_detail_fact, fact && fact[0] ? fact : "Great find!");
        lv_obj_set_style_bg_color(s_detail_pill, lv_color_hex(state == FIND_DANGER ? C_CORAL : C_YELLOW), 0);
        lv_obj_set_style_text_color(s_detail_fact, lv_color_hex(state == FIND_DANGER ? C_WHITE : C_INK), 0);
    }
}

void fyf_ui_show_detail(const uint16_t *rgb565, int width, int height, const char *name, const char *fact,
                        const char *when, find_state_t state)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    init_image(&s_detail_dsc, rgb565, width, height);

    lv_obj_t *card = box(scr, 28, 22, 424, 214, C_WHITE, 36);
    lv_obj_set_style_clip_corner(card, true, 0);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, cmd_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)UI_CMD_REPLAY);
    lv_obj_t *img = photo(card, &s_detail_dsc, 196);
    lv_obj_center(img);
    lv_obj_t *spk = box(card, 424 - 62, 214 - 62, 46, 46, C_GREEN, LV_RADIUS_CIRCLE);
    lv_obj_t *spk_l = text(spk, LV_SYMBOL_VOLUME_MAX, &lv_font_montserrat_20, C_WHITE);
    lv_obj_center(spk_l);

    s_detail_name = text(scr, "", f_title, C_INK);
    lv_label_set_long_mode(s_detail_name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(s_detail_name, 440);
    lv_obj_align(s_detail_name, LV_ALIGN_TOP_MID, 0, 246);

    s_detail_pill = box(scr, 28, 304, 424, 72, C_YELLOW, 36);
    s_detail_fact = text(s_detail_pill, "", f_body, C_INK);
    lv_label_set_long_mode(s_detail_fact, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_width(s_detail_fact, 396);
    lv_obj_center(s_detail_fact);

    lv_obj_t *w = text(scr, when ? when : "", f_body, C_INK);
    lv_obj_align(w, LV_ALIGN_BOTTOM_MID, 0, -20);

    /* "Say it with me" bar, same as the photo screen (hidden until the lesson runs) */
    s_lesson_bar = box(scr, 28, 384, 424, 84, C_YELLOW, 42);
    s_lesson_label = text(s_lesson_bar, "", f_med, C_INK);
    lv_label_set_long_mode(s_lesson_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(s_lesson_label, 400);
    lv_obj_center(s_lesson_label);
    lv_obj_add_flag(s_lesson_bar, LV_OBJ_FLAG_HIDDEN);

    detail_texts(name, fact, state);
    back_arrow(scr);
    load(scr);
    bsp_display_unlock();
}

void fyf_ui_update_detail(const char *name, const char *fact, find_state_t state)
{
    if (!lock()) {
        return;
    }
    detail_texts(name, fact, state);
    bsp_display_unlock();
}

/* ------------------------------------------------------------ 11. message */

void fyf_ui_show_message(const char *title, const char *body)
{
    if (!lock()) {
        return;
    }
    lv_obj_t *scr = new_screen(C_CREAM);
    box(scr, (SCR_W - 200) / 2, 36, 200, 200, C_TRACK, LV_RADIUS_CIRCLE);
    lv_obj_t *q = text(scr, "?", f_title, 0x5E5340);
    lv_obj_set_style_transform_scale(q, 512, 0);
    lv_obj_align(q, LV_ALIGN_TOP_MID, 0, 104);
    lv_obj_t *t = text(scr, title, f_big, C_INK);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 256);
    lv_obj_t *b = text(scr, body, f_body, C_INK);
    lv_obj_align(b, LV_ALIGN_TOP_MID, 0, 310);
    button(scr, 28, 364, 424, 96, C_GREEN, 48, "OK", f_big, C_WHITE, UI_CMD_BACK);
    load(scr);
    bsp_display_unlock();
}
