#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "lvgl.h"

#define FYF_THUMB_SIZE 160 /* grid thumbnails: 480 / 3 */

typedef enum {
    UI_CMD_START = 1,  /* welcome tapped */
    UI_CMD_EXPLORE,    /* home: Explore */
    UI_CMD_TASKS,      /* home: Tasks */
    UI_CMD_FINDS,      /* home: My finds */
    UI_CMD_CAPTURE,    /* camera preview tapped */
    UI_CMD_KEEP,       /* result: Keep it */
    UI_CMD_RETAKE,     /* result: Take Again */
    UI_CMD_OPEN_FIND,  /* grid card tapped, arg = photo index */
    UI_CMD_REPLAY,     /* detail photo tapped */
    UI_CMD_BACK,       /* on-screen back arrow or left button */
    UI_CMD_BTN_ORANGE, /* orange (AI) button short press */
    UI_CMD_BTN_SOS,    /* orange (AI) button held 3 s */
    UI_CMD_VOLUME,     /* home: volume button (cycles quiet / loud / max) */
    UI_CMD_DEMO_DANGER, /* camera view long-pressed: use the demo knife photo */
} ui_cmd_type_t;

typedef struct {
    ui_cmd_type_t type;
    int32_t arg;
} ui_cmd_t;

typedef enum {
    FIND_PENDING = 0,
    FIND_READY,
    FIND_DANGER,
} find_state_t;

typedef struct {
    const uint16_t *thumb; /* FYF_THUMB_SIZE^2 RGB565, or NULL */
    const char *name;
    find_state_t state;
} fyf_find_t;

esp_err_t fyf_ui_init(uint16_t *preview_buffer, int width, int height, QueueHandle_t cmd_queue);

void fyf_ui_show_welcome(const char *child_name);
/* volume_level: 0 = quiet, 1 = loud, 2 = max (shown as 1-3 bars on the volume button). */
void fyf_ui_show_home(int volume_level);
/* theme: 0 = Plants, 1 = Home items, 2 = Healthy food. */
void fyf_ui_show_tasks(int theme);
void fyf_ui_show_camera(void);
void fyf_ui_preview_invalidate(void); /* safe from the camera task */
void fyf_ui_capture_flash(void);

/* Shows the just-captured 480x480 RGB565 frame with Take Again / Keep it. */
void fyf_ui_show_result(const uint16_t *rgb565, int width, int height);
/* The AI answer arrived while the result screen is showing: "Nice photo!" -> "Bottle!". */
void fyf_ui_update_result(const char *name, find_state_t state);

typedef enum {
    LESSON_HIDDEN = 0, /* Take Again / Keep it buttons visible */
    LESSON_LISTEN,     /* "Your turn! Say: phone" */
    LESSON_CHECKING,   /* "Listening..." */
    LESSON_GREAT,      /* star + "Great job!" */
    LESSON_AGAIN,      /* "Try again!" */
    LESSON_THINKING,   /* "Hmm, let me look..." (waiting for the AI) */
    LESSON_TALKING,    /* "Listen to Pip!" (answer / prompt playing) */
} lesson_ui_t;

/* Lesson bar on the result screen ("Say it with me"). heard: optional "(heard: ...)" note. */
void fyf_ui_lesson(lesson_ui_t phase, const char *word);
void fyf_ui_lesson_heard(lesson_ui_t phase, const char *word, const char *heard);

void fyf_ui_show_finds(const fyf_find_t *finds, int count);
void fyf_ui_update_find(int index, const char *name, find_state_t state);

void fyf_ui_show_detail(const uint16_t *rgb565, int width, int height, const char *name, const char *fact,
                        const char *when, find_state_t state);
void fyf_ui_update_detail(const char *name, const char *fact, find_state_t state);

/* Red "SOS sent!" screen with an "I'm OK" button (sends UI_CMD_BACK). */
void fyf_ui_show_sos(void);
/* Delivery line on the SOS screen, e.g. "Phone alerted!". */
void fyf_ui_sos_status(const char *text, bool ok);

/* Full-screen message, e.g. "Picture not found". */
void fyf_ui_show_message(const char *title, const char *body);
