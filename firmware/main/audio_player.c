/* Speaker playback for findyourframe: built-in voice clips + saved answers. */
#include "audio_player.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "photo_store.h"

#define AUDIO_CHUNK_BYTES   2048
#define AUDIO_VOLUME        90
#define AUDIO_GAIN_Q8       256 /* x1.0: the Fish Audio voice is mastered loud (peaks near full scale) */
#define AUDIO_MAX_FILE      (1024 * 1024)

static const char *TAG = "audio";

#define DECLARE_CLIP(name)                                          \
    extern const uint8_t name##_pcm_start[] asm("_binary_" #name "_pcm_start"); \
    extern const uint8_t name##_pcm_end[] asm("_binary_" #name "_pcm_end");
DECLARE_CLIP(nice_1)
DECLARE_CLIP(nice_2)
DECLARE_CLIP(nice_3)
DECLARE_CLIP(nice_4)
DECLARE_CLIP(nice_5)
DECLARE_CLIP(thinking)
DECLARE_CLIP(retry)
DECLARE_CLIP(sos)
DECLARE_CLIP(hello)
DECLARE_CLIP(careful)
DECLARE_CLIP(quest_plants)
DECLARE_CLIP(quest_home)
DECLARE_CLIP(quest_food)
DECLARE_CLIP(person)
DECLARE_CLIP(great)
DECLARE_CLIP(tryagain)
DECLARE_CLIP(goodtry)
DECLARE_CLIP(noheard)
DECLARE_CLIP(great_ms)
DECLARE_CLIP(great_zh)

typedef struct {
    const uint8_t *start;
    const uint8_t *end;
} clip_ref_t;

static clip_ref_t s_clips[CLIP_COUNT];

typedef struct {
    const uint8_t *data;
    size_t size;
    uint8_t *owned; /* freed after playback when non-NULL */
} play_req_t;

static esp_codec_dev_handle_t s_speaker;
static esp_codec_dev_handle_t s_mic;
static QueueHandle_t s_queue;
static volatile bool s_playing;
static volatile bool s_abort;

static void free_req(play_req_t *req)
{
    if (req->owned) {
        heap_caps_free(req->owned);
        req->owned = NULL;
    }
}

static void audio_task(void *arg)
{
    (void)arg;
    play_req_t req;
    while (true) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        s_abort = false;
        s_playing = true;
        size_t offset = 0;
        while (offset < req.size && !s_abort) {
            size_t n = req.size - offset;
            if (n > AUDIO_CHUNK_BYTES) {
                n = AUDIO_CHUNK_BYTES;
            }
            n &= ~(size_t)1; /* whole 16-bit samples */
            if (n == 0) {
                break;
            }
            /* Digital boost on top of the codec volume, with clipping protection. */
            static int16_t boosted[AUDIO_CHUNK_BYTES / 2];
            const int16_t *in = (const int16_t *)(req.data + offset);
            for (size_t i = 0; i < n / 2; ++i) {
                int32_t v = ((int32_t)in[i] * AUDIO_GAIN_Q8) >> 8;
                boosted[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            if (esp_codec_dev_write(s_speaker, boosted, (int)n) != ESP_CODEC_DEV_OK) {
                ESP_LOGW(TAG, "speaker write failed");
                break;
            }
            offset += n;
        }
        free_req(&req);
        /* A newer request may already be queued; only report idle when there is none. */
        if (uxQueueMessagesWaiting(s_queue) == 0) {
            s_playing = false;
        }
    }
}

esp_err_t audio_player_init(void)
{
    s_clips[CLIP_NICE_1] = (clip_ref_t){nice_1_pcm_start, nice_1_pcm_end};
    s_clips[CLIP_NICE_2] = (clip_ref_t){nice_2_pcm_start, nice_2_pcm_end};
    s_clips[CLIP_NICE_3] = (clip_ref_t){nice_3_pcm_start, nice_3_pcm_end};
    s_clips[CLIP_NICE_4] = (clip_ref_t){nice_4_pcm_start, nice_4_pcm_end};
    s_clips[CLIP_NICE_5] = (clip_ref_t){nice_5_pcm_start, nice_5_pcm_end};
    s_clips[CLIP_THINKING] = (clip_ref_t){thinking_pcm_start, thinking_pcm_end};
    s_clips[CLIP_RETRY] = (clip_ref_t){retry_pcm_start, retry_pcm_end};
    s_clips[CLIP_SOS] = (clip_ref_t){sos_pcm_start, sos_pcm_end};
    s_clips[CLIP_HELLO] = (clip_ref_t){hello_pcm_start, hello_pcm_end};
    s_clips[CLIP_CAREFUL] = (clip_ref_t){careful_pcm_start, careful_pcm_end};
    s_clips[CLIP_QUEST_PLANTS] = (clip_ref_t){quest_plants_pcm_start, quest_plants_pcm_end};
    s_clips[CLIP_QUEST_HOME] = (clip_ref_t){quest_home_pcm_start, quest_home_pcm_end};
    s_clips[CLIP_QUEST_FOOD] = (clip_ref_t){quest_food_pcm_start, quest_food_pcm_end};
    s_clips[CLIP_PERSON] = (clip_ref_t){person_pcm_start, person_pcm_end};
    s_clips[CLIP_GREAT] = (clip_ref_t){great_pcm_start, great_pcm_end};
    s_clips[CLIP_TRYAGAIN] = (clip_ref_t){tryagain_pcm_start, tryagain_pcm_end};
    s_clips[CLIP_GOODTRY] = (clip_ref_t){goodtry_pcm_start, goodtry_pcm_end};
    s_clips[CLIP_NOHEARD] = (clip_ref_t){noheard_pcm_start, noheard_pcm_end};
    s_clips[CLIP_GREAT_MS] = (clip_ref_t){great_ms_pcm_start, great_ms_pcm_end};
    s_clips[CLIP_GREAT_ZH] = (clip_ref_t){great_zh_pcm_start, great_zh_pcm_end};

    s_mic = bsp_audio_codec_microphone_init();
    if (s_mic && esp_codec_dev_open(s_mic, &(esp_codec_dev_sample_info_t){.sample_rate = AUDIO_SAMPLE_RATE,
                                                                          .bits_per_sample = 16,
                                                                          .channel = 1}) == ESP_CODEC_DEV_OK) {
        esp_codec_dev_set_in_gain(s_mic, 36.0f);
        ESP_LOGI(TAG, "Microphone ready");
    } else {
        ESP_LOGE(TAG, "Microphone unavailable");
        s_mic = NULL;
    }

    s_speaker = bsp_audio_codec_speaker_init();
    ESP_RETURN_ON_FALSE(s_speaker, ESP_FAIL, TAG, "speaker init failed");
    esp_codec_dev_sample_info_t info = {
        .sample_rate = AUDIO_SAMPLE_RATE,
        .bits_per_sample = 16,
        .channel = 1,
        .channel_mask = 0,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_speaker, &info) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG,
                        "open speaker failed");
    esp_codec_dev_set_out_vol(s_speaker, AUDIO_VOLUME);

    s_queue = xQueueCreate(2, sizeof(play_req_t));
    ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "queue alloc failed");
    ESP_RETURN_ON_FALSE(xTaskCreate(audio_task, "audio", 4096, NULL, 6, NULL) == pdPASS, ESP_ERR_NO_MEM,
                        TAG, "audio task failed");
    ESP_LOGI(TAG, "Speaker ready (%d Hz mono, vol %d)", AUDIO_SAMPLE_RATE, AUDIO_VOLUME);
    return ESP_OK;
}

static void submit(play_req_t req)
{
    if (!s_queue) {
        free_req(&req);
        return;
    }
    /* Newest request wins: drop anything queued and stop the current clip. */
    play_req_t stale;
    while (xQueueReceive(s_queue, &stale, 0) == pdTRUE) {
        free_req(&stale);
    }
    s_abort = true;
    s_playing = true;
    if (xQueueSend(s_queue, &req, pdMS_TO_TICKS(200)) != pdTRUE) {
        free_req(&req);
    }
}

bool audio_clip_pcm(audio_clip_t clip, const int16_t **pcm, size_t *bytes)
{
    if (clip >= CLIP_COUNT || !s_clips[clip].start) {
        return false;
    }
    *pcm = (const int16_t *)s_clips[clip].start;
    *bytes = (size_t)(s_clips[clip].end - s_clips[clip].start);
    return true;
}

void audio_play_clip(audio_clip_t clip)
{
    if (clip >= CLIP_COUNT) {
        return;
    }
    submit((play_req_t){.data = s_clips[clip].start,
                        .size = (size_t)(s_clips[clip].end - s_clips[clip].start)});
}

void audio_play_nice(void)
{
    audio_play_clip((audio_clip_t)(CLIP_NICE_1 + esp_random() % 5));
}

esp_err_t audio_play_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > AUDIO_MAX_FILE) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    const size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    submit((play_req_t){.data = buf, .size = n, .owned = buf});
    return ESP_OK;
}

void audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    if (s_speaker) {
        esp_codec_dev_set_out_vol(s_speaker, volume);
        ESP_LOGI(TAG, "volume %d", volume);
    }
}

void audio_stop(void)
{
    s_abort = true;
}

bool audio_is_playing(void)
{
    return s_playing;
}

#define VAD_FRAME        480 /* 20 ms at 24 kHz */
#define VAD_SILENCE_END  35  /* 0.7 s of silence after speech ends the recording */
#define VAD_MIN_THRESH   700

static int32_t frame_rms(const int16_t *f, int n)
{
    int64_t acc = 0;
    for (int i = 0; i < n; ++i) {
        acc += (int32_t)f[i] * f[i];
    }
    return (int32_t)sqrtf((float)(acc / n));
}

/* Short sine "beep" so the child knows exactly when to talk (high) and when we stopped (low). */
void audio_beep(int freq_hz, int ms)
{
    const size_t n = (size_t)AUDIO_SAMPLE_RATE * ms / 1000;
    int16_t *pcm = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!pcm) {
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        float env = 1.0f;
        const size_t fade = AUDIO_SAMPLE_RATE / 200; /* 5 ms fade in/out: no clicks */
        if (i < fade) {
            env = (float)i / fade;
        } else if (i > n - fade) {
            env = (float)(n - i) / fade;
        }
        pcm[i] = (int16_t)(12000.0f * env * sinf(2.0f * (float)M_PI * freq_hz * (float)i / AUDIO_SAMPLE_RATE));
    }
    submit((play_req_t){.data = (const uint8_t *)pcm, .size = n * sizeof(int16_t), .owned = (uint8_t *)pcm});
}

/* Record right away (after the beep). Ends early ~0.7 s after the child stops talking, or at max_ms.
 * Only near-silence counts as "didn't hear"; everything else goes to the checker. */
esp_err_t audio_record(int16_t *buf, size_t max_samples, size_t *out_samples, int wait_ms, int max_ms)
{
    ESP_RETURN_ON_FALSE(s_mic && buf && out_samples, ESP_ERR_INVALID_STATE, TAG, "mic not ready");
    *out_samples = 0;
    int16_t frame[VAD_FRAME];
    const int max_frames = max_ms / 20, wait_frames = wait_ms / 20;
    int32_t floor_rms = INT32_MAX, peak = 0;
    bool talking = false;
    int quiet_run = 0, frames = 0;
    size_t n = 0;
    while (frames < max_frames && n + VAD_FRAME <= max_samples) {
        if (esp_codec_dev_read(s_mic, frame, sizeof(frame)) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "mic read failed");
            return ESP_FAIL;
        }
        ++frames;
        memcpy(buf + n, frame, sizeof(frame));
        n += VAD_FRAME;
        const int32_t rms = frame_rms(frame, VAD_FRAME);
        if (rms > peak) {
            peak = rms;
        }
        if (frames <= 5 && rms < floor_rms) {
            floor_rms = rms; /* room noise from the first 100 ms */
        }
        const int32_t thresh = (floor_rms * 3 > VAD_MIN_THRESH) ? floor_rms * 3 : VAD_MIN_THRESH;
        if (rms > thresh) {
            talking = true;
            quiet_run = 0;
        } else if (talking && ++quiet_run >= VAD_SILENCE_END) {
            break; /* finished talking */
        }
        if (!talking && frames >= wait_frames) {
            break; /* nobody started talking */
        }
    }
    *out_samples = n;
    ESP_LOGI(TAG, "recorded %u ms, peak rms %ld, noise %ld, speech %s", (unsigned)(n * 1000 / AUDIO_SAMPLE_RATE),
             (long)peak, (long)floor_rms, talking ? "yes" : "no");
    /* Truly silent (mic barely moved): skip the network round-trip. */
    return (peak < 250) ? ESP_ERR_TIMEOUT : ESP_OK;
}
