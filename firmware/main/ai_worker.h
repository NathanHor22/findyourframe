#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    AI_STATE_PENDING = 0, /* waiting for / being analysed */
    AI_STATE_READY,       /* name + saved voice answer available */
    AI_STATE_DANGER,      /* ready, and flagged dangerous (parent alerted) */
} ai_state_t;

typedef struct {
    ai_state_t state;
    bool has_voice;
    char name[40];
    char fun_fact[96];
    char word[32];   /* word the child practises ("Say it with me"), empty when dangerous */
    bool has_say;    /* NNNN.say voice clip ("Say it with me: phone!") is ready */
    bool word_derived; /* older photo: word taken from the name; its answer has no "Say it with me" */
    char word_ms[48];  /* same word in Bahasa Melayu, e.g. "botol" */
    char word_zh[32];  /* simplified Chinese, e.g. "瓶子" */
    char word_py[48];  /* pinyin with tones, e.g. "píngzi" */
    bool has_bonus;    /* bonus-round clips (.bon intro + .bsy retry) are ready */
    bool in_cloud;     /* saved to Cloudflare: voice can be downloaded instead of regenerated */
} ai_result_t;

/* Bonus language for a photo: alternates Malay / Mandarin from one photo to the next. */
typedef enum { LANG_EN = 0, LANG_MS = 1, LANG_ZH = 2 } lesson_lang_t;
static inline lesson_lang_t ai_bonus_lang(uint32_t serial)
{
    return (serial % 2 == 0) ? LANG_MS : LANG_ZH;
}

/* Make sure the "Say it with me: <word>!" clip exists for this photo (generates it in the background). */
void ai_worker_ensure_say(uint32_t serial);

/* Self-test: make NNNN.wrd, Pip saying only the target word. */
void ai_worker_prepare_test_word(uint32_t serial);

typedef enum {
    ATTEMPT_IDLE = 0,
    ATTEMPT_PENDING,
    ATTEMPT_CORRECT,
    ATTEMPT_WRONG,
    ATTEMPT_ERROR, /* couldn't judge: end the round with a neutral "Good try" */
} attempt_state_t;

/* Check the child's spoken attempt (24 kHz mono PCM, buffer must stay valid until the result arrives).
 * English: speech-to-text + lenient match. Malay / Mandarin: an audio-aware AI judge. */
void ai_worker_check_attempt(const int16_t *pcm, size_t samples, const char *target_word, lesson_lang_t lang);
attempt_state_t ai_worker_attempt_result(void);
/* What speech recognition heard on the last attempt (for the screen). */
void ai_worker_attempt_heard(char *out, size_t n);

/* Starts Wi-Fi (Vibe Mode saved hotspot), time sync and the background analysis task. */
esp_err_t ai_worker_start(void);

/* Tell the worker a new photo exists (wakes it immediately). */
void ai_worker_notify(uint32_t serial);

/* Cached result for a photo serial. Never blocks on the network. */
void ai_worker_get(uint32_t serial, ai_result_t *out);

bool ai_worker_wifi_connected(void);

/* Ask the worker to speak this photo's answer as soon as it is ready
 * (used when the child taps a photo that is still being analysed). 0 cancels. */
void ai_worker_set_waiting_tap(uint32_t serial);

/* Send the SOS emergency alert to the parent's phone (non-blocking). */
void ai_worker_send_sos(void);

typedef enum { SOS_IDLE = 0, SOS_SENDING, SOS_SENT, SOS_FAILED } sos_state_t;
/* Delivery status of the last SOS (shown on the red SOS screen). */
sos_state_t ai_worker_sos_state(void);

/* Photo deleted ("Take Again"): drop it from the queue. */
void ai_worker_forget(uint32_t serial);

/* Open the OpenAI connection in advance (e.g. when the camera screen opens). */
void ai_worker_prewarm(void);
