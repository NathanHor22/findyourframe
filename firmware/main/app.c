/*
 * findyourframe application: screens, camera, buttons, voice and the AI worker.
 *
 *  Welcome -> Home -> Explore (camera) -> [orange] -> Result (Take Again / Keep it)
 *  Home -> My finds (grid) -> Detail (plays the saved fun-fact voice)
 *  Left button = back. Orange held 3 s = SOS.
 */
#include "app.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "ai_worker.h"
#include "audio_player.h"
#include "bsp/display.h"
#include "bsp/esp_mosaico.h"
#include "button_gpio.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_enc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "fyf_ui.h"
#include "iot_button.h"
#include "linux/videodev2.h"
#include "mosaico_module_camera.h"
#include "nvs.h"
#include "esp_iris.h"
#include "photo_store.h"

static const int VOLUME_LEVELS[] = {70, 88, 100}; /* quiet / loud / max */

#define CHILD_NAME        "Nathan"
#define VIEW_W            BSP_LCD_H_RES
#define VIEW_H            BSP_LCD_V_RES
#define CROP_SIZE         640 /* centre crop of the sensor frame; 640 -> 480 is an exact 3/4 PPA step */
#define BUF_ALIGN         128
#define JPEG_QUALITY      80
#define MAX_JPEG          (256 * 1024)
#define MAX_FINDS         60
#define SOS_HOLD_MS       3000
#define BOOT_BUTTON_GPIO  61

static const char *TAG = "fyf_app";

typedef enum {
    ST_WELCOME,
    ST_HOME,
    ST_TASKS,
    ST_CAMERA,
    ST_RESULT,
    ST_FINDS,
    ST_DETAIL,
    ST_MESSAGE,
} app_state_t;

typedef struct {
    uint32_t serial;
    uint16_t *thumb;
    find_state_t shown_state;
    char name[40];
} find_cache_t;

static struct {
    app_state_t state;
    QueueHandle_t queue;
    mosaico_camera_handle_t camera;
    bool camera_ok;
    TickType_t camera_retry_at;
    int frame_failures;
    ppa_client_handle_t ppa;
    size_t view_bytes;
    uint16_t *preview;  /* live camera, 480x480 RGB565 */
    uint16_t *still;    /* captured frame shown on the result screen */
    uint16_t *view;     /* detail screen photo */
    uint8_t *jpeg;      /* pending capture */
    int jpeg_len;
    uint16_t pending_thumb[FYF_THUMB_SIZE * FYF_THUMB_SIZE];
    uint32_t result_serial;      /* photo shown on the result screen (already saved + being analysed) */
    find_state_t result_state;
    find_cache_t finds[MAX_FINDS];
    int find_count;      /* photos represented in the grid (oldest first) */
    int find_first;      /* store index of finds[0] */
    int detail_index;    /* store index shown on the detail screen */
    find_state_t detail_state;
    esp_timer_handle_t motor_timer;
    bool sos_active;          /* red SOS screen is showing */
    sos_state_t sos_shown;
    int volume_level;
} s;

static void buzz(int ms);
static void trace(char c);
static bool take_injected_attempt(int16_t *buf, size_t max_samples, size_t *out_samples);

/* ------------------------------------------------------------ "Say it with me" lesson */

typedef enum {
    L_IDLE = 0,
    L_WAIT_VOICE, /* waiting for the AI answer + voice */
    L_ANSWER,     /* answer / "say it with me" playing, then listen */
    L_CHECK,      /* attempt uploaded, waiting for the verdict */
    L_AGAIN,      /* "Try again!" playing, then repeat the prompt */
    L_FINISH,     /* "Great job!" playing, then show the buttons again */
    L_PROMPT,     /* older photo: wait for + play "Say it with me: <word>!" */
    L_BONUS,      /* English done: wait for + play the BM / Mandarin bonus round */
} lesson_phase_t;

#define LESSON_MAX_TRIES   3
#define LESSON_REC_SAMPLES (24000 * 4)

static struct {
    lesson_phase_t phase;
    uint32_t serial;
    int tries;
    TickType_t t;
    char word[112];       /* shown on the bar: "bottle", "botol", "瓶子 píngzi" */
    char judge_word[112]; /* sent to the checker: "bottle", "botol", "瓶子 (píngzi)" */
    lesson_lang_t lang;  /* English first, then the bonus language */
    bool bonus_done;
    bool need_prompt;    /* answer has no "Say it with me" yet (older photo) */
    int16_t *rec;
} L;

static void lesson_start(uint32_t serial)
{
    memset(L.word, 0, sizeof(L.word));
    memset(L.judge_word, 0, sizeof(L.judge_word));
    L.lang = LANG_EN;
    L.bonus_done = false;
    L.serial = serial;
    L.tries = 0;
    L.t = xTaskGetTickCount();
    L.phase = L_WAIT_VOICE;
}

/* Leaving the result screen: stop the game, but still speak the answer when it arrives. */
static void lesson_cancel(void)
{
    if (L.phase == L_WAIT_VOICE && L.serial) {
        ai_worker_set_waiting_tap(L.serial);
    }
    L.phase = L_IDLE;
}

static void play_say_prompt(void)
{
    char path[32];
    photo_store_make_path(L.serial, L.lang == LANG_EN ? "say" : "bsy", path, sizeof(path));
    if (audio_play_file(path) != ESP_OK) {
        photo_store_make_path(L.serial, "pcm", path, sizeof(path));
        audio_play_file(path);
    }
}

static bool audio_done(TickType_t since_ms)
{
    return !audio_is_playing() && (xTaskGetTickCount() - L.t) > pdMS_TO_TICKS(since_ms);
}

static void lesson_step(void)
{
    if (L.phase == L_IDLE || (s.state != ST_RESULT && s.state != ST_DETAIL)) {
        return;
    }
    switch (L.phase) {
    case L_WAIT_VOICE: {
        ai_result_t r;
        ai_worker_get(L.serial, &r);
        if ((xTaskGetTickCount() - L.t) > pdMS_TO_TICKS(20000)) { /* slow network: don't trap the child */
            ai_worker_set_waiting_tap(L.serial);
            fyf_ui_lesson(LESSON_HIDDEN, NULL);
            audio_play_clip(CLIP_THINKING);
            L.phase = L_IDLE;
            break;
        }
        if (r.state != AI_STATE_PENDING && r.has_voice) {
            char path[32];
            photo_store_make_path(L.serial, "pcm", path, sizeof(path));
            audio_play_file(path);
            strlcpy(L.word, r.state == AI_STATE_DANGER ? "" : r.word, sizeof(L.word));
            strlcpy(L.judge_word, L.word, sizeof(L.judge_word));
            L.need_prompt = r.word_derived;
            if (L.need_prompt) {
                ai_worker_ensure_say(L.serial);
            }
            fyf_ui_lesson(LESSON_TALKING, L.word);
            trace('A');
            L.t = xTaskGetTickCount();
            L.phase = L_ANSWER;
        }
        break;
    }
    case L_ANSWER:
        if (!audio_done(300)) {
            break;
        }
        if (!L.word[0] || !L.rec) { /* dangerous or nothing to practise */
            fyf_ui_lesson(LESSON_HIDDEN, NULL);
            L.phase = L_IDLE;
            break;
        }
        if (L.need_prompt) { /* older photo: say "Say it with me: <word>!" first */
            L.t = xTaskGetTickCount();
            L.phase = L_PROMPT;
            break;
        }
        fyf_ui_lesson(LESSON_LISTEN, L.word);
        buzz(40);
        audio_beep(1200, 180); /* "talk now" */
        vTaskDelay(pdMS_TO_TICKS(260));
        size_t n = 0;
        trace('L');
        const esp_err_t rec = take_injected_attempt(L.rec, LESSON_REC_SAMPLES, &n)
                                  ? ESP_OK
                                  : audio_record(L.rec, LESSON_REC_SAMPLES, &n, 3000, 3500);
        audio_beep(600, 160); /* "got it" */
        L.t = xTaskGetTickCount();
        ++L.tries;
        if (rec == ESP_OK && n > 0) {
            fyf_ui_lesson(LESSON_CHECKING, L.word);
            ai_worker_check_attempt(L.rec, n, L.judge_word, L.lang);
            L.phase = L_CHECK;
        } else if (L.tries >= LESSON_MAX_TRIES) {
            fyf_ui_lesson(LESSON_GREAT, L.word);
            audio_play_clip(CLIP_GOODTRY);
            L.phase = L_FINISH;
        } else {
            fyf_ui_lesson(LESSON_AGAIN, L.word);
            audio_play_clip(CLIP_NOHEARD);
            L.phase = L_AGAIN;
        }
        break;
    case L_CHECK: {
        attempt_state_t a = ai_worker_attempt_result();
        if (a == ATTEMPT_PENDING && (xTaskGetTickCount() - L.t) > pdMS_TO_TICKS(9000)) {
            a = ATTEMPT_ERROR; /* network too slow: ask again, never a free "Great job" */
        }
        char heard[48];
        ai_worker_attempt_heard(heard, sizeof(heard));
        if (a == ATTEMPT_CORRECT) {
            trace('c');
            fyf_ui_lesson_heard(LESSON_GREAT, L.word, heard[0] ? heard : NULL);
            buzz(120);
            audio_play_clip(L.lang == LANG_MS ? CLIP_GREAT_MS : L.lang == LANG_ZH ? CLIP_GREAT_ZH : CLIP_GREAT);
            L.t = xTaskGetTickCount();
            L.phase = L_FINISH;
        } else if (a == ATTEMPT_ERROR) {
            trace('e');
            L.t = xTaskGetTickCount();
            if (L.tries >= LESSON_MAX_TRIES) {
                fyf_ui_lesson(LESSON_GREAT, L.word);
                audio_play_clip(CLIP_GOODTRY);
                L.phase = L_FINISH;
            } else {
                fyf_ui_lesson(LESSON_AGAIN, L.word);
                audio_play_clip(CLIP_NOHEARD); /* "Hmm, I didn't hear you. Try again!" */
                L.phase = L_AGAIN;
            }
        } else if (a == ATTEMPT_WRONG) {
            trace('w');
            L.t = xTaskGetTickCount();
            if (L.tries >= LESSON_MAX_TRIES) {
                fyf_ui_lesson(LESSON_GREAT, L.word);
                audio_play_clip(CLIP_GOODTRY);
                L.phase = L_FINISH;
            } else {
                fyf_ui_lesson_heard(LESSON_AGAIN, L.word, heard[0] ? heard : "?");
                audio_play_clip(CLIP_TRYAGAIN);
                L.phase = L_AGAIN;
            }
        }
        break;
    }
    case L_AGAIN:
        if (audio_done(900)) { /* leave "Try again! (heard: ...)" readable for a moment */
            fyf_ui_lesson(LESSON_TALKING, L.word);
            play_say_prompt(); /* "Say it with me: phone!" */
            L.t = xTaskGetTickCount();
            L.phase = L_ANSWER;
        }
        break;
    case L_PROMPT: {
        ai_result_t r;
        ai_worker_get(L.serial, &r);
        if (r.has_say) {
            L.need_prompt = false;
            play_say_prompt();
            L.t = xTaskGetTickCount();
            L.phase = L_ANSWER;
        } else if ((xTaskGetTickCount() - L.t) > pdMS_TO_TICKS(8000)) {
            fyf_ui_lesson(LESSON_HIDDEN, NULL); /* couldn't make the prompt: skip the game */
            L.phase = L_IDLE;
        }
        break;
    }
    case L_FINISH:
        if (audio_done(800)) {
            if (!L.bonus_done) { /* English done: now the BM / Mandarin bonus */
                ai_worker_ensure_say(L.serial); /* builds the bonus clips if they aren't ready */
                L.t = xTaskGetTickCount();
                L.phase = L_BONUS;
                break;
            }
            fyf_ui_lesson(LESSON_HIDDEN, NULL);
            trace('F');
            L.phase = L_IDLE;
        }
        break;
    case L_BONUS: {
        ai_result_t r;
        ai_worker_get(L.serial, &r);
        const lesson_lang_t lang = ai_bonus_lang(L.serial);
        const bool have_words = lang == LANG_MS ? r.word_ms[0] : r.word_zh[0];
        if (!have_words) { /* older photo without translations: no bonus */
            fyf_ui_lesson(LESSON_HIDDEN, NULL);
            L.phase = L_IDLE;
            break;
        }
        if (!r.has_bonus) {
            if ((xTaskGetTickCount() - L.t) > pdMS_TO_TICKS(9000)) {
                fyf_ui_lesson(LESSON_HIDDEN, NULL);
                L.phase = L_IDLE;
            }
            break;
        }
        L.bonus_done = true;
        trace('B');
        L.lang = lang;
        L.tries = 0;
        if (lang == LANG_MS) {
            strlcpy(L.word, r.word_ms, sizeof(L.word));
            strlcpy(L.judge_word, r.word_ms, sizeof(L.judge_word));
        } else {
            snprintf(L.word, sizeof(L.word), "%s %s", r.word_zh, r.word_py);
            snprintf(L.judge_word, sizeof(L.judge_word), "%s (%s)", r.word_zh, r.word_py);
        }
        char path[32];
        photo_store_make_path(L.serial, "bon", path, sizeof(path));
        audio_play_file(path); /* "Now in Malay! Bottle in Malay is botol. Say it with me: botol!" */
        fyf_ui_lesson(LESSON_TALKING, L.word);
        L.t = xTaskGetTickCount();
        L.phase = L_ANSWER;
        break;
    }
    default:
        L.phase = L_IDLE;
        break;
    }
}

static void volume_apply(bool save)
{
    audio_set_volume(VOLUME_LEVELS[s.volume_level]);
    if (!save) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open("fyf", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vol", (uint8_t)s.volume_level);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void volume_load(void)
{
    s.volume_level = 2; /* default: max, demos are noisy */
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("fyf", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "vol", &v) == ESP_OK && v < 3) {
            s.volume_level = v;
        }
        nvs_close(h);
    }
    volume_apply(false);
}

/* ------------------------------------------------------------ small helpers */

static void motor_off(void *arg)
{
    (void)arg;
    bsp_motor_set(false);
}

static void buzz(int ms)
{
    if (!s.motor_timer) {
        return;
    }
    bsp_motor_set(true);
    esp_timer_stop(s.motor_timer);
    esp_timer_start_once(s.motor_timer, (uint64_t)ms * 1000);
}

static void post(ui_cmd_type_t type)
{
    ui_cmd_t cmd = {.type = type};
    xQueueSend(s.queue, &cmd, 0);
}

static find_state_t to_find_state(const ai_result_t *r)
{
    return r->state == AI_STATE_DANGER ? FIND_DANGER : r->state == AI_STATE_READY ? FIND_READY : FIND_PENDING;
}

static void format_when(uint32_t serial, char *out, size_t n)
{
    out[0] = '\0';
    char path[32];
    photo_store_make_path(serial, "jpg", path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0 || st.st_mtime < 1700000000) {
        return;
    }
    struct tm taken, now;
    time_t t = st.st_mtime, n_ = time(NULL);
    localtime_r(&t, &taken);
    localtime_r(&n_, &now);
    char hm[16];
    strftime(hm, sizeof(hm), "%I:%M %p", &taken);
    if (hm[0] == '0') {
        memmove(hm, hm + 1, strlen(hm));
    }
    for (char *c = hm; *c; ++c) {
        if (*c >= 'A' && *c <= 'Z') {
            *c = (char)(*c - 'A' + 'a');
        }
    }
    if (taken.tm_yday == now.tm_yday && taken.tm_year == now.tm_year) {
        snprintf(out, n, "Today, %s", hm);
    } else {
        char day[16];
        strftime(day, sizeof(day), "%d %b", &taken);
        snprintf(out, n, "%s, %s", day, hm);
    }
}

/* ------------------------------------------------------------ camera */

static esp_err_t camera_try_open(void)
{
    mosaico_camera_config_t cfg = MOSAICO_CAMERA_DEFAULT_CONFIG();
    esp_err_t ret = mosaico_camera_new(&cfg, &s.camera);
    if (ret == ESP_OK) {
        ret = mosaico_camera_open(s.camera);
    }
    if (ret == ESP_OK) {
        ret = mosaico_camera_start_stream(s.camera);
    }
    if (ret != ESP_OK && s.camera) {
        if (mosaico_camera_del(s.camera) == ESP_OK) {
            s.camera = NULL;
        }
    }
    s.camera_ok = (ret == ESP_OK);
    s.frame_failures = 0;
    ESP_LOGI(TAG, "camera open: %s", esp_err_to_name(ret));
    return ret;
}

static void camera_close(void)
{
    if (!s.camera) {
        return;
    }
    mosaico_camera_stop_stream(s.camera);
    mosaico_camera_close(s.camera);
    if (mosaico_camera_del(s.camera) == ESP_OK) {
        s.camera = NULL;
    }
    s.camera_ok = false;
}

/* Centre-crop + scale + rotate the UYVY sensor frame into a 480x480 RGB565 buffer. */
static esp_err_t convert_frame(const mosaico_camera_frame_t *f, uint16_t *out)
{
    ESP_RETURN_ON_FALSE(f && f->data && f->pixel_format == V4L2_PIX_FMT_UYVY, ESP_ERR_NOT_SUPPORTED, TAG,
                        "bad frame");
    ESP_RETURN_ON_FALSE(f->width >= CROP_SIZE && f->height >= CROP_SIZE, ESP_ERR_INVALID_SIZE, TAG,
                        "frame %" PRIu32 "x%" PRIu32 " too small", f->width, f->height);
    const uint32_t bpl = f->bytes_per_line ? f->bytes_per_line : f->width * 2U;
    esp_cache_msync((void *)f->data, f->size, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    esp_cache_msync(out, s.view_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    const ppa_srm_oper_config_t op = {
        .in = {
            .buffer = f->data,
            .pic_w = bpl / 2U,
            .pic_h = f->height,
            .block_w = CROP_SIZE,
            .block_h = CROP_SIZE,
            .block_offset_x = ((f->width - CROP_SIZE) / 2U) & ~1U,
            .block_offset_y = ((f->height - CROP_SIZE) / 2U) & ~1U,
            .srm_cm = PPA_SRM_COLOR_MODE_YUV422_UYVY,
            .yuv_range = PPA_COLOR_RANGE_LIMIT,
            .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
        },
        .out = {
            .buffer = out,
            .buffer_size = s.view_bytes,
            .pic_w = VIEW_W,
            .pic_h = VIEW_H,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = (float)VIEW_W / (float)CROP_SIZE,
        .scale_y = (float)VIEW_H / (float)CROP_SIZE,
        .mirror_x = false,
        .mirror_y = true,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    ESP_RETURN_ON_ERROR(ppa_do_scale_rotate_mirror(s.ppa, &op), TAG, "PPA failed");
    esp_cache_msync(out, s.view_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    return ESP_OK;
}

static esp_err_t grab_into(uint16_t *out)
{
    mosaico_camera_frame_t frame = {0};
    ESP_RETURN_ON_ERROR(mosaico_camera_get_frame(s.camera, &frame), TAG, "get frame failed");
    const esp_err_t conv = convert_frame(&frame, out);
    const esp_err_t ret = mosaico_camera_return_frame(s.camera, &frame);
    return conv != ESP_OK ? conv : ret;
}

static void preview_step(void)
{
    if (!s.camera_ok) {
        if (xTaskGetTickCount() >= s.camera_retry_at) {
            camera_close();
            if (camera_try_open() != ESP_OK) {
                s.camera_retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
            }
        }
        return;
    }
    if (grab_into(s.preview) == ESP_OK) {
        s.frame_failures = 0;
        fyf_ui_preview_invalidate();
    } else if (++s.frame_failures >= 3) {
        ESP_LOGW(TAG, "camera stalled, restarting");
        s.camera_ok = false;
        s.camera_retry_at = 0;
    }
}

/* ------------------------------------------------------------ images */

static void make_thumb(const uint16_t *src, uint16_t *dst)
{
    /* 480 -> 160: average-free 3x decimation is crisp enough at this size. */
    for (int y = 0; y < FYF_THUMB_SIZE; ++y) {
        const uint16_t *row = src + (size_t)(y * 3 + 1) * VIEW_W;
        for (int x = 0; x < FYF_THUMB_SIZE; ++x) {
            dst[y * FYF_THUMB_SIZE + x] = row[x * 3 + 1];
        }
    }
}

static esp_err_t encode_jpeg(const uint16_t *rgb, uint8_t *out, int *out_len)
{
    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = VIEW_W;
    cfg.height = VIEW_H;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = JPEG_QUALITY;
    jpeg_enc_handle_t enc = NULL;
    ESP_RETURN_ON_FALSE(jpeg_enc_open(&cfg, &enc) == JPEG_ERR_OK, ESP_FAIL, TAG, "jpeg enc open failed");
    const jpeg_error_t r = jpeg_enc_process(enc, (const uint8_t *)rgb, VIEW_W * VIEW_H * 2, out, MAX_JPEG, out_len);
    jpeg_enc_close(enc);
    return (r == JPEG_ERR_OK && *out_len > 0) ? ESP_OK : ESP_FAIL;
}

static esp_err_t decode_jpeg(const uint8_t *jpeg, size_t len, uint16_t *out, size_t cap)
{
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = NULL;
    ESP_RETURN_ON_FALSE(jpeg_dec_open(&cfg, &dec) == JPEG_ERR_OK, ESP_FAIL, TAG, "jpeg dec open failed");
    jpeg_dec_io_t io = {.inbuf = (uint8_t *)jpeg, .inbuf_len = (int)len, .outbuf = (uint8_t *)out};
    jpeg_dec_header_info_t hdr = {0};
    jpeg_error_t r = jpeg_dec_parse_header(dec, &io, &hdr);
    int need = 0;
    if (r == JPEG_ERR_OK) {
        r = jpeg_dec_get_outbuf_len(dec, &need);
    }
    if (r == JPEG_ERR_OK && (size_t)need <= cap && hdr.width == VIEW_W && hdr.height == VIEW_H) {
        r = jpeg_dec_process(dec, &io);
    } else if (r == JPEG_ERR_OK) {
        r = JPEG_ERR_INVALID_PARAM;
    }
    jpeg_dec_close(dec);
    return r == JPEG_ERR_OK ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------ finds cache */

static void finds_sync(void)
{
    const int total = (int)photo_store_get_count();
    const int first = total > MAX_FINDS ? total - MAX_FINDS : 0;
    const int count = total - first;
    find_cache_t fresh[MAX_FINDS];
    memset(fresh, 0, sizeof(fresh));
    for (int i = 0; i < count; ++i) {
        const uint32_t serial = photo_store_get_serial((uint32_t)(first + i));
        fresh[i].serial = serial;
        for (int j = 0; j < s.find_count; ++j) { /* reuse loaded thumbnails */
            if (s.finds[j].serial == serial && s.finds[j].thumb) {
                fresh[i].thumb = s.finds[j].thumb;
                s.finds[j].thumb = NULL;
                break;
            }
        }
        if (!fresh[i].thumb) {
            uint16_t *t = heap_caps_malloc(sizeof(s.pending_thumb), MALLOC_CAP_SPIRAM);
            char path[32];
            photo_store_make_path(serial, "thb", path, sizeof(path));
            size_t n = 0;
            if (t && photo_store_read_file(path, (uint8_t *)t, sizeof(s.pending_thumb), &n) == ESP_OK &&
                n == sizeof(s.pending_thumb)) {
                fresh[i].thumb = t;
            } else {
                heap_caps_free(t);
            }
        }
        ai_result_t r;
        ai_worker_get(serial, &r);
        fresh[i].shown_state = to_find_state(&r);
        strlcpy(fresh[i].name, r.name, sizeof(fresh[i].name));
    }
    for (int j = 0; j < s.find_count; ++j) {
        heap_caps_free(s.finds[j].thumb);
    }
    memcpy(s.finds, fresh, sizeof(fresh));
    s.find_count = count;
    s.find_first = first;
}

static void show_finds(void)
{
    finds_sync();
    fyf_find_t items[MAX_FINDS];
    for (int i = 0; i < s.find_count; ++i) {
        items[i] = (fyf_find_t){.thumb = s.finds[i].thumb, .name = s.finds[i].name, .state = s.finds[i].shown_state};
    }
    s.state = ST_FINDS;
    fyf_ui_show_finds(items, s.find_count);
}

__attribute__((unused)) static void speak_find(uint32_t serial, find_state_t state)
{
    ai_result_t r;
    ai_worker_get(serial, &r);
    if (state == FIND_PENDING || !r.has_voice) {
        ai_worker_set_waiting_tap(serial); /* the worker speaks it the moment it's ready */
        audio_play_clip(CLIP_THINKING);
        return;
    }
    ai_worker_set_waiting_tap(0);
    char path[32];
    photo_store_make_path(serial, "pcm", path, sizeof(path));
    if (audio_play_file(path) != ESP_OK) {
        audio_play_clip(state == FIND_DANGER ? CLIP_CAREFUL : CLIP_RETRY);
    }
}

/* My finds: replay the answer, then the same "Say it with me" game as right after the photo. */
static void detail_lesson(uint32_t serial)
{
    audio_stop();
    ai_worker_set_waiting_tap(0);
    lesson_start(serial);
    fyf_ui_lesson(LESSON_THINKING, NULL);
    ai_result_t r;
    ai_worker_get(serial, &r);
    if (r.state == AI_STATE_PENDING) {
        audio_play_clip(CLIP_THINKING);
    } else if (!r.has_voice) {
        ai_worker_ensure_say(serial); /* voice lives in Cloudflare: download it back */
    }
}

static void show_detail(int grid_index)
{
    if (grid_index < 0 || grid_index >= s.find_count) {
        return;
    }
    const uint32_t store_index = (uint32_t)(s.find_first + grid_index);
    const uint32_t serial = s.finds[grid_index].serial;
    size_t len = 0;
    if (photo_store_load_jpeg(store_index, s.jpeg, MAX_JPEG, &len) != ESP_OK ||
        decode_jpeg(s.jpeg, len, s.view, s.view_bytes) != ESP_OK) {
        memset(s.view, 0xFF, s.view_bytes);
    }
    ai_result_t r;
    ai_worker_get(serial, &r);
    char when[40];
    format_when(serial, when, sizeof(when));
    s.detail_index = grid_index;
    s.detail_state = to_find_state(&r);
    s.state = ST_DETAIL;
    fyf_ui_show_detail(s.view, VIEW_W, VIEW_H, r.name, r.fun_fact, when, s.detail_state);
    detail_lesson(serial);
}

/* Push AI results that arrived in the background onto the visible screen. */
static void refresh_live(void)
{
    if (s.state == ST_RESULT && s.result_serial) {
        ai_result_t r;
        ai_worker_get(s.result_serial, &r);
        const find_state_t st = to_find_state(&r);
        if (st != s.result_state) {
            s.result_state = st;
            fyf_ui_update_result(r.name, st);
        }
    } else if (s.state == ST_MESSAGE && s.sos_active) {
        const sos_state_t st = ai_worker_sos_state();
        if (st != s.sos_shown) {
            s.sos_shown = st;
            if (st == SOS_SENT) {
                fyf_ui_sos_status(LV_SYMBOL_OK " Alert sent to your grown-up", true);
            } else if (st == SOS_FAILED) {
                fyf_ui_sos_status("Couldn't reach phone - retrying...", false);
            } else {
                fyf_ui_sos_status(ai_worker_wifi_connected() ? "Sending to your grown-up's phone..."
                                                             : "Waiting for Wi-Fi...", false);
            }
        }
    } else if (s.state == ST_FINDS) {
        for (int i = 0; i < s.find_count; ++i) {
            ai_result_t r;
            ai_worker_get(s.finds[i].serial, &r);
            const find_state_t st = to_find_state(&r);
            if (st != s.finds[i].shown_state) {
                s.finds[i].shown_state = st;
                strlcpy(s.finds[i].name, r.name, sizeof(s.finds[i].name));
                fyf_ui_update_find(i, r.name, st);
            }
        }
    } else if (s.state == ST_DETAIL && s.detail_index < s.find_count) {
        ai_result_t r;
        ai_worker_get(s.finds[s.detail_index].serial, &r);
        const find_state_t st = to_find_state(&r);
        if (st != s.detail_state) {
            s.detail_state = st;
            fyf_ui_update_detail(r.name, r.fun_fact, st); /* the worker speaks it */
        }
    }
}

/* ------------------------------------------------------------ actions */

static void go_camera(void)
{
    s.state = ST_CAMERA;
    memset(s.preview, 0, s.view_bytes);
    fyf_ui_show_camera();
    ai_worker_prewarm(); /* open the OpenAI connection before the shutter is pressed */
}

static int quest_theme_today(void)
{
    time_t t = time(NULL);
    if (t < 1700000000) {
        return 0; /* clock not synced yet: Plants, as in the mockup */
    }
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_yday % 3;
}

static void go_home(void)
{
    s.state = ST_HOME;
    fyf_ui_show_home(s.volume_level);
}

static void do_capture_from(bool demo_knife);
static void do_capture(void)
{
    do_capture_from(false);
}

/* Demo danger photo (long-press the camera view): a knife picture instead of the camera frame. */
extern const uint8_t knife_jpg_start[] asm("_binary_knife_jpg_start");
extern const uint8_t knife_jpg_end[] asm("_binary_knife_jpg_end");

static void do_capture_from(bool demo_knife)
{
    if (!demo_knife && !s.camera_ok) {
        audio_play_clip(CLIP_RETRY);
        return;
    }
    buzz(70);
    fyf_ui_capture_flash();
    audio_play_nice();
    const int64_t t0 = esp_timer_get_time();
    if (demo_knife) {
        const size_t len = (size_t)(knife_jpg_end - knife_jpg_start);
        if (len > MAX_JPEG || decode_jpeg(knife_jpg_start, len, s.still, s.view_bytes) != ESP_OK) {
            ESP_LOGW(TAG, "demo photo unusable");
            return;
        }
        memcpy(s.jpeg, knife_jpg_start, len);
        s.jpeg_len = (int)len;
    } else if (grab_into(s.still) != ESP_OK || encode_jpeg(s.still, s.jpeg, &s.jpeg_len) != ESP_OK) {
        ESP_LOGW(TAG, "capture failed");
        s.camera_ok = false;
        return;
    }
    make_thumb(s.still, s.pending_thumb);
    ESP_LOGI(TAG, "captured %d byte JPEG in %d ms", s.jpeg_len, (int)((esp_timer_get_time() - t0) / 1000));

    /* Save + start the AI right now; "Take Again" deletes it. The answer is spoken as soon as it's ready. */
    s.result_serial = 0;
    s.result_state = FIND_PENDING;
    photo_store_info_t info = {0};
    if (photo_store_save_jpeg(s.jpeg, (size_t)s.jpeg_len, &info) == ESP_OK) {
        char path[32];
        photo_store_make_path(info.serial, "thb", path, sizeof(path));
        photo_store_write_file(path, s.pending_thumb, sizeof(s.pending_thumb));
        s.result_serial = info.serial;
        ai_worker_set_waiting_tap(0);
        lesson_start(info.serial); /* answer -> "Say it with me" -> listen -> Great job! */
        ai_worker_notify(info.serial);
        ESP_LOGI(TAG, "photo %04u saved, AI started", (unsigned)info.serial);
    } else {
        ESP_LOGE(TAG, "saving photo failed");
    }
    s.state = ST_RESULT;
    fyf_ui_show_result(s.still, VIEW_W, VIEW_H);
    if (L.phase != L_IDLE) {
        fyf_ui_lesson(LESSON_THINKING, NULL); /* buttons hidden until the lesson is done */
    }
}

static void do_keep(void)
{
    lesson_cancel();
    go_camera(); /* already saved at capture */
}

static void do_retake(void)
{
    L.phase = L_IDLE;
    if (s.result_serial) {
        ai_worker_forget(s.result_serial);
        photo_store_delete_serial(s.result_serial);
        ESP_LOGI(TAG, "photo %04u discarded", (unsigned)s.result_serial);
        s.result_serial = 0;
    }
    audio_stop();
    go_camera();
}

static void do_sos(void)
{
    ESP_LOGW(TAG, "SOS!");
    L.phase = L_IDLE;             /* stop any word game */
    ai_worker_set_waiting_tap(0);
    buzz(900);
    audio_play_clip(CLIP_SOS);    /* "Don't worry! I'm calling your grown-up right now." */
    ai_worker_send_sos();         /* ntfy: phone alarm + location + last photo */
    s.state = ST_MESSAGE;
    s.sos_active = true;
    s.sos_shown = SOS_IDLE;
    fyf_ui_show_sos();            /* "I'm OK" -> back to Home */
}

static void handle(const ui_cmd_t *cmd)
{
    switch (cmd->type) {
    case UI_CMD_START:
        go_home();
        break;
    case UI_CMD_EXPLORE:
        go_camera();
        break;
    case UI_CMD_TASKS: {
        const int theme = quest_theme_today();
        s.state = ST_TASKS;
        fyf_ui_show_tasks(theme);
        audio_play_clip((audio_clip_t)(CLIP_QUEST_PLANTS + theme));
        break;
    }
    case UI_CMD_FINDS:
        show_finds();
        break;
    case UI_CMD_CAPTURE:
        if (s.state == ST_CAMERA) {
            do_capture();
        }
        break;
    case UI_CMD_DEMO_DANGER:
        if (s.state == ST_CAMERA) {
            do_capture_from(true);
        }
        break;
    case UI_CMD_KEEP:
        do_keep();
        break;
    case UI_CMD_RETAKE:
        do_retake();
        break;
    case UI_CMD_OPEN_FIND:
        if (s.state == ST_FINDS) {
            show_detail((int)cmd->arg);
        }
        break;
    case UI_CMD_REPLAY:
        if (s.state == ST_DETAIL && s.detail_index < s.find_count && L.phase == L_IDLE) {
            detail_lesson(s.finds[s.detail_index].serial); /* tap the photo: play it again */
        }
        break;
    case UI_CMD_BTN_ORANGE:
        if (s.state == ST_CAMERA) {
            do_capture();
        } else if (s.state == ST_RESULT) {
            if (L.phase == L_IDLE) {
                do_keep(); /* during the lesson the orange button is ignored */
            }
        } else if (s.state != ST_WELCOME) {
            go_camera();
        } else {
            go_home();
        }
        break;
    case UI_CMD_BTN_SOS:
        do_sos();
        break;
    case UI_CMD_VOLUME:
        s.volume_level = (s.volume_level + 1) % 3;
        volume_apply(true);
        audio_play_clip(CLIP_NICE_1); /* hear the new level */
        if (s.state == ST_HOME) {
            fyf_ui_show_home(s.volume_level);
        }
        break;
    case UI_CMD_BACK:
        audio_stop();
        switch (s.state) {
        case ST_DETAIL:
            ai_worker_set_waiting_tap(0);
            L.phase = L_IDLE;
            show_finds();
            break;
        case ST_RESULT:
            do_keep();
            break;
        case ST_CAMERA:
        case ST_FINDS:
        case ST_TASKS:
        case ST_MESSAGE:
            s.sos_active = false;
            go_home();
            break;
        default:
            break;
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------ buttons */

static void orange_click(void *h, void *ud)
{
    (void)h;
    (void)ud;
    post(UI_CMD_BTN_ORANGE);
}

static void orange_hold(void *h, void *ud)
{
    (void)h;
    (void)ud;
    post(UI_CMD_BTN_SOS);
}

static void back_click(void *h, void *ud)
{
    (void)h;
    (void)ud;
    post(UI_CMD_BACK);
}

static void buttons_init(void)
{
    button_handle_t btns[BSP_BUTTON_NUM] = {0};
    int n = 0;
    if (bsp_iot_button_create(btns, &n, BSP_BUTTON_NUM) == ESP_OK && n > 0) {
        iot_button_register_cb(btns[BSP_BUTTON_AI], BUTTON_SINGLE_CLICK, NULL, orange_click, NULL);
        button_event_args_t hold = {.long_press.press_time = SOS_HOLD_MS};
        iot_button_register_cb(btns[BSP_BUTTON_AI], BUTTON_LONG_PRESS_START, &hold, orange_hold, NULL);
    } else {
        ESP_LOGE(TAG, "orange button unavailable");
    }
    const button_config_t cfg = {0};
    const button_gpio_config_t gpio = {.gpio_num = BOOT_BUTTON_GPIO, .active_level = 0};
    button_handle_t back = NULL;
    if (iot_button_new_gpio_device(&cfg, &gpio, &back) == ESP_OK) {
        iot_button_register_cb(back, BUTTON_SINGLE_CLICK, NULL, back_click, NULL);
    } else {
        ESP_LOGE(TAG, "back button unavailable");
    }
}

/* ------------------------------------------------------------ main loop */

static esp_err_t alloc_buffers(void)
{
    s.view_bytes = (VIEW_W * VIEW_H * 2 + BUF_ALIGN - 1) & ~(size_t)(BUF_ALIGN - 1);
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    s.preview = heap_caps_aligned_calloc(BUF_ALIGN, 1, s.view_bytes, caps);
    s.still = heap_caps_aligned_calloc(BUF_ALIGN, 1, s.view_bytes, caps);
    s.view = heap_caps_aligned_calloc(BUF_ALIGN, 1, s.view_bytes, caps);
    s.jpeg = heap_caps_malloc(MAX_JPEG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    L.rec = heap_caps_malloc(LESSON_REC_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (s.preview && s.still && s.view && s.jpeg && L.rec) ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ------------------------------------------------------------ self-test (PC-driven, via ESP-Iris RPC)
 *   mosaico.py iris rpc 18009 1 --payload shoot             -> Explore + shutter (real camera photo)
 *   mosaico.py iris rpc 18009 1 --payload inject:wrong,right -> next lesson attempts use recorded audio
 *   mosaico.py iris rpc 18009 1 --payload status            -> what the board is doing / what it heard
 * The trace string records each lesson step: P photo, A answer, L listen, c correct, w wrong, g good-try,
 * e judge error, B bonus start, F finished. */

#define SELFTEST_SERVICE 0x4659 /* 'FY' */

static char s_inject[4][8];
static int s_inject_n, s_inject_pos;
static char s_trace[64];

static void trace(char c)
{
    const size_t n = strlen(s_trace);
    if (n + 1 < sizeof(s_trace)) {
        s_trace[n] = c;
        s_trace[n + 1] = '\0';
    }
}

/* Next injected attempt (instead of the mic): "wrong" = a different phrase, "right" = Pip saying the word. */
static bool take_injected_attempt(int16_t *buf, size_t max_samples, size_t *out_samples)
{
    if (s_inject_pos >= s_inject_n) {
        return false;
    }
    const char *tok = s_inject[s_inject_pos++];
    size_t bytes = 0;
    if (strcmp(tok, "wrong") == 0) {
        const int16_t *pcm = NULL;
        if (!audio_clip_pcm(CLIP_TRYAGAIN, &pcm, &bytes)) {
            return false;
        }
        bytes = bytes > max_samples * 2 ? max_samples * 2 : bytes;
        memcpy(buf, pcm, bytes);
    } else {
        char path[32];
        photo_store_make_path(L.serial, L.lang == LANG_EN ? "wrd" : "bsy", path, sizeof(path));
        if (L.lang == LANG_EN) {
            ai_worker_prepare_test_word(L.serial); /* Pip saying just the word; wait up to 15 s for it */
        }
        esp_err_t got = ESP_FAIL;
        for (int i = 0; i < 75 && got != ESP_OK; ++i) {
            got = photo_store_read_file(path, (uint8_t *)buf, max_samples * 2, &bytes);
            if (got != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
        if (got != ESP_OK) {
            return false;
        }
    }
    *out_samples = bytes / 2;
    return *out_samples > 0;
}

static esp_err_t selftest_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *out, void *ctx)
{
    (void)ctx;
    char cmd[64] = {0};
    if (req->payload && req->payload_size) {
        memcpy(cmd, req->payload, req->payload_size < sizeof(cmd) - 1 ? req->payload_size : sizeof(cmd) - 1);
    }
    if (strcmp(cmd, "shoot") == 0) {
        s_trace[0] = '\0';
        post(UI_CMD_EXPLORE);
        vTaskDelay(pdMS_TO_TICKS(2500)); /* let the preview start */
        post(UI_CMD_CAPTURE);
        *out = (size_t)snprintf((char *)resp, cap, "ok: shutter pressed");
        return ESP_OK;
    }
    if (strcmp(cmd, "danger") == 0) {
        s_trace[0] = '\0';
        post(UI_CMD_EXPLORE);
        vTaskDelay(pdMS_TO_TICKS(2500));
        post(UI_CMD_DEMO_DANGER);
        *out = (size_t)snprintf((char *)resp, cap, "ok: demo danger photo");
        return ESP_OK;
    }
    if (strncmp(cmd, "inject:", 7) == 0) {
        s_inject_n = s_inject_pos = 0;
        for (char *tok = strtok(cmd + 7, ","); tok && s_inject_n < 4; tok = strtok(NULL, ",")) {
            strlcpy(s_inject[s_inject_n++], tok, sizeof(s_inject[0]));
        }
        *out = (size_t)snprintf((char *)resp, cap, "ok: %d attempts queued", s_inject_n);
        return ESP_OK;
    }
    /* status */
    ai_result_t r = {0};
    if (L.serial) {
        ai_worker_get(L.serial, &r);
    }
    char heard[48];
    ai_worker_attempt_heard(heard, sizeof(heard));
    *out = (size_t)snprintf((char *)resp, cap,
                            "screen=%d lesson=%d lang=%d tries=%d trace=%s | photo=%04u ai=%d voice=%d say=%d "
                            "bonus=%d cloud=%d | name='%s' fact='%s' word='%s' ms='%s' zh='%s' | heard='%s' "
                            "attempt=%d wifi=%d",
                            (int)s.state, (int)L.phase, (int)L.lang, L.tries, s_trace, (unsigned)L.serial,
                            (int)r.state, r.has_voice, r.has_say, r.has_bonus, r.in_cloud, r.name, r.fun_fact,
                            r.word, r.word_ms, r.word_py, heard, (int)ai_worker_attempt_result(),
                            ai_worker_wifi_connected());
    return ESP_OK;
}

void fyf_app_run(void)
{
    setenv("TZ", "MYT-8", 1);
    tzset();
    ESP_ERROR_CHECK(alloc_buffers());
    ESP_ERROR_CHECK(photo_store_init());

    bsp_display_config_t dc = BSP_DISPLAY_DEFAULT_CONFIG();
    dc.enable_touch = true;
    ESP_ERROR_CHECK(bsp_display_start_with_config(&dc) ? ESP_OK : ESP_FAIL);
    const ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ESP_ERROR_CHECK(ppa_register_client(&pc, &s.ppa));

    s.queue = xQueueCreate(16, sizeof(ui_cmd_t));
    ESP_ERROR_CHECK(fyf_ui_init(s.preview, VIEW_W, VIEW_H, s.queue));
    s.state = ST_WELCOME;
    fyf_ui_show_welcome(CHILD_NAME);

    if (audio_player_init() == ESP_OK) {
        volume_load();
        audio_play_clip(CLIP_HELLO);
    }
    if (bsp_motor_init() == ESP_OK) {
        const esp_timer_create_args_t ta = {.callback = motor_off, .name = "motor"};
        esp_timer_create(&ta, &s.motor_timer);
    }
    buttons_init();
    if (esp_iris_rpc_register(SELFTEST_SERVICE, 1, selftest_rpc, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "self-test RPC not registered");
    }
    ai_worker_start();
    camera_try_open();

    TickType_t last_refresh = 0;
    while (true) {
        ui_cmd_t cmd;
        const TickType_t wait = (s.state == ST_CAMERA && s.camera_ok) ? 0 : pdMS_TO_TICKS(40);
        if (xQueueReceive(s.queue, &cmd, wait) == pdTRUE) {
            handle(&cmd);
            while (xQueueReceive(s.queue, &cmd, 0) == pdTRUE) {
                handle(&cmd);
            }
        }
        if (s.state == ST_CAMERA) {
            preview_step();
        }
        lesson_step();
        if (xTaskGetTickCount() - last_refresh > pdMS_TO_TICKS(500)) {
            last_refresh = xTaskGetTickCount();
            refresh_live();
        }
    }
}
