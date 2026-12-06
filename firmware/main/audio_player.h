#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* All audio is raw PCM: 24 kHz, 16-bit, mono (OpenAI TTS "pcm" format). */
#define AUDIO_SAMPLE_RATE 24000

typedef enum {
    CLIP_NICE_1 = 0,
    CLIP_NICE_2,
    CLIP_NICE_3,
    CLIP_NICE_4,
    CLIP_NICE_5,
    CLIP_THINKING,
    CLIP_RETRY,
    CLIP_SOS,
    CLIP_HELLO,
    CLIP_CAREFUL,
    CLIP_QUEST_PLANTS,
    CLIP_QUEST_HOME,
    CLIP_QUEST_FOOD,
    CLIP_PERSON,
    CLIP_GREAT,
    CLIP_TRYAGAIN,
    CLIP_GOODTRY,
    CLIP_NOHEARD,
    CLIP_GREAT_MS, /* "Wah, pandai! Great job!" */
    CLIP_GREAT_ZH, /* "很棒! Great job!" */
    CLIP_COUNT,
} audio_clip_t;

esp_err_t audio_player_init(void);

/* Play a built-in voice line. Interrupts whatever is playing. */
void audio_play_clip(audio_clip_t clip);

/* Raw PCM of a built-in clip (self-test). */
bool audio_clip_pcm(audio_clip_t clip, const int16_t **pcm, size_t *bytes);

/* Play a random "Nice photo!" variant. */
void audio_play_nice(void);

/* Load a .pcm file from the photo store and play it. Interrupts current audio. */
esp_err_t audio_play_file(const char *path);

/* Speaker volume 0-100 (codec output) - takes effect immediately. */
void audio_set_volume(int volume);

void audio_stop(void);

/* Short tone (e.g. 1200 Hz start-talking beep, 600 Hz done beep). */
void audio_beep(int freq_hz, int ms);

/* Record the child's answer from the onboard mic (24 kHz mono 16-bit).
 * Waits up to wait_ms for speech to start, then stops after ~0.7 s of silence or max_ms.
 * Returns ESP_OK with *out_samples when speech was heard, ESP_ERR_TIMEOUT if the child stayed silent. */
esp_err_t audio_record(int16_t *buf, size_t max_samples, size_t *out_samples, int wait_ms, int max_ms);
bool audio_is_playing(void);
