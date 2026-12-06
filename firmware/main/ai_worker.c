/*
 * findyourframe background AI worker.
 *
 * Phase 1: photo -> OpenAI vision (structured JSON) -> safety filter -> result file (name shows at once).
 * Phase 2: kid_line -> OpenAI TTS (PCM) -> voice file (spoken automatically when the child is waiting).
 * Analysis starts at the shutter press. Dangerous photos alert the parent (Pushover, siren).
 * Reliability: one reused TLS connection to OpenAI (pre-warmed), quick retries, never blocks the UI.
 */
#include "ai_worker.h"

#include <ctype.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "app_config.h"
#include "app_secrets.h"
#include "audio_player.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_vfs_fat.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "photo_store.h"

#ifndef FISH_API_KEY
#define FISH_API_KEY ""
#endif
#ifndef FISH_VOICE_ID
#define FISH_VOICE_ID ""
#endif
#define FISH_TTS_URL  "https://api.fish.audio/v1/tts"
#define FISH_WARM_URL "https://api.fish.audio/model/" FISH_VOICE_ID

#ifndef PUSHOVER_USER_KEY
#define PUSHOVER_USER_KEY ""
#endif
#ifndef PUSHOVER_APP_TOKEN
#define PUSHOVER_APP_TOKEN ""
#endif

#define VISION_MODEL      "gpt-5.6-terra"
#define TTS_MODEL         "gpt-4o-mini-tts"
#define TTS_VOICE         "marin"
#define OPENAI_CHAT_URL   "https://api.openai.com/v1/chat/completions"
#define OPENAI_TTS_URL    "https://api.openai.com/v1/audio/speech"
#define OPENAI_WARM_URL   "https://api.openai.com/v1/models/" VISION_MODEL
#define DEMO_LOCATION     "Asia Pacific University (APU), Technology Park Malaysia, Bukit Jalil, Kuala Lumpur"
#define DEMO_MAP_URL      "https://maps.google.com/?q=3.0554%2C101.7005" /* comma encoded: ntfy action headers split on "," */

#define MAX_JPEG          (256 * 1024)
#define MAX_RESP          (32 * 1024)
#define HTTP_TIMEOUT_MS   15000
#define MAX_TRACKED       200
#define RETRY_BASE_MS     1000
#define RETRY_MAX_MS      8000
#define ALERT_COOLDOWN_MS 60000
#define WARM_IDLE_MS      25000

static const char *TAG = "ai";

static const char *VISION_PROMPT =
    "You are Pip, a gentle, cheerful explorer buddy for a 3-6 year old child. The child just took this "
    "photo with their explorer camera. Look at the WHOLE scene first (people, objects, what they are "
    "doing, where), then decide the single most interesting thing. If people are doing an activity, name "
    "the activity (e.g. two people with racquets and a shuttlecock = badminton).\n"
    "PEOPLE: if a person is the main subject, start kid_line with 'Hey, it's' and describe them only as "
    "'a grown-up man', 'a grown-up lady', 'a grown-up', 'a kid', 'a baby' or 'people'. Use man/lady only "
    "when it is obvious; if unsure say 'a grown-up'. You may mention what they are doing or holding and "
    "one friendly detail like a smile or a wave.\n"
    "SAFETY RULES (never break): be kind and positive. Never mention or guess race, ethnicity, skin "
    "colour, nationality, religion, body shape, weight, height, age beyond kid/grown-up, beauty or looks, "
    "disability, or anything about someone's body. Never insult, tease, judge, compare or rate people. No "
    "scary, violent, rude, romantic or grown-up topics. Never name or identify a real person. If unsure "
    "what something is, say it is something interesting.\n"
    "name: 1-3 simple words a small child knows, e.g. 'Wooden chair', 'Ladybug', 'Badminton', "
    "'Grown-up man'. "
    "fun_fact: one tiny fact a 4 year old would love, at most 6 words, e.g. 'Malaysia's national flower!'. "
    "kid_line: at most 20 simple words spoken to the child: say what it is, then the fun fact. Do NOT add "
    "praise at the end (a word game follows). "
    "word: the ONE simple English word (rarely two) the child should practise saying, e.g. 'phone', 'bottle', "
    "'ladybug', 'chair'; for people use 'grown-up' or 'friend'; empty string if dangerous. "
    "word_ms: the same word in everyday Malaysian Bahasa Melayu, e.g. 'botol', 'telefon bimbit', 'kerusi'. "
    "word_zh: the same word in simplified Chinese characters, e.g. '瓶子', '手机', '椅子'. "
    "word_zh_pinyin: its pinyin with tone marks, e.g. 'píngzi', 'shǒujī', 'yǐzi'. "
    "All three are empty strings if dangerous. "
    "dangerous: true ONLY if a clearly dangerous thing is the main subject or very close to the camera: "
    "knife, scissors, blade, fire or flame, hot stove, open water or river close up, road with traffic, "
    "electrical socket, medicine or pills, broken glass, deep drop. Distant scenery does not count. "
    "If dangerous, kid_line must gently tell the child to stay away and ask a grown-up, with no praise "
    "for getting close. danger_reason: short reason, or empty string.";

static const char *TTS_INSTRUCTIONS =
    "Voice of Pip, a soft, gentle, warm friend talking to a 4 year old, like a calm bedtime-story voice "
    "that smiles. Soft and soothing, gently happy, never loud. Speak slowly and clearly.";

/* Last-line guardrail: if the model ever says any of these, the child hears a safe generic line instead. */
static const char *BLOCKED_WORDS[] = {
    "ugly", "fat", "skinny", "stupid", "dumb", "idiot", "hate", "kill", "dead", "blood", "sexy", "naked",
    "gun", "racist", "race ", "skin colo", "ethnic", "religio", "muslim", "christian", "hindu", "buddhist",
    "weird-looking", "creepy", "disgusting", "gross", "loser", "chubby", "old lady", "old man", "attractive",
    "pretty lady", "handsome", "beautiful lady", "girlfriend", "boyfriend", "wife", "husband", "drunk",
    "cigarette", "beer", "wine", "smoking",
};

typedef struct {
    uint32_t serial;
    ai_result_t result;
    uint8_t failures;
    TickType_t retry_at;
} entry_t;

static entry_t s_entries[MAX_TRACKED];
static size_t s_entry_count;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static volatile bool s_wifi_up;
static volatile uint32_t s_waiting_tap;
static volatile bool s_sos_pending;
static volatile bool s_warm_requested;
static TickType_t s_last_alert;
static TickType_t s_last_openai;
static esp_http_client_handle_t s_oa;   /* reused keep-alive connection to api.openai.com */
static esp_http_client_handle_t s_fish; /* reused keep-alive connection to api.fish.audio */
static TickType_t s_last_fish;

static uint8_t *s_jpeg;
static uint8_t *s_resp;

/* ---------------------------------------------------------------- cache */

static entry_t *find_locked(uint32_t serial, bool create)
{
    for (size_t i = 0; i < s_entry_count; ++i) {
        if (s_entries[i].serial == serial) {
            return &s_entries[i];
        }
    }
    if (!create || s_entry_count >= MAX_TRACKED) {
        return NULL;
    }
    entry_t *e = &s_entries[s_entry_count++];
    memset(e, 0, sizeof(*e));
    e->serial = serial;
    return e;
}

/* Reads NNNN.jsn; kid_line (optional) receives the spoken line. */
static bool read_result_json(uint32_t serial, ai_result_t *out, char *kid_line, size_t kid_len)
{
    memset(out, 0, sizeof(*out));
    out->state = AI_STATE_PENDING;
    char path[32];
    photo_store_make_path(serial, "jsn", path, sizeof(path));
    char buf[1200];
    size_t n = 0;
    if (photo_store_read_file(path, (uint8_t *)buf, sizeof(buf) - 1, &n) != ESP_OK) {
        return false;
    }
    buf[n] = '\0';
    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        return false;
    }
    const cJSON *name = cJSON_GetObjectItem(root, "name");
    const cJSON *danger = cJSON_GetObjectItem(root, "dangerous");
    const cJSON *fact = cJSON_GetObjectItem(root, "fun_fact");
    const cJSON *line = cJSON_GetObjectItem(root, "kid_line");
    const cJSON *word = cJSON_GetObjectItem(root, "word");
    if (cJSON_IsString(word) && !cJSON_IsTrue(danger)) {
        strlcpy(out->word, word->valuestring, sizeof(out->word));
        const cJSON *ms = cJSON_GetObjectItem(root, "word_ms");
        const cJSON *zh = cJSON_GetObjectItem(root, "word_zh");
        const cJSON *py = cJSON_GetObjectItem(root, "word_zh_pinyin");
        if (cJSON_IsString(ms)) {
            strlcpy(out->word_ms, ms->valuestring, sizeof(out->word_ms));
        }
        if (cJSON_IsString(zh)) {
            strlcpy(out->word_zh, zh->valuestring, sizeof(out->word_zh));
        }
        if (cJSON_IsString(py)) {
            strlcpy(out->word_py, py->valuestring, sizeof(out->word_py));
        }
    }
    if (cJSON_IsString(name)) {
        strlcpy(out->name, name->valuestring, sizeof(out->name));
        out->name[0] = (char)toupper((unsigned char)out->name[0]);
    }
    if (cJSON_IsString(fact)) {
        strlcpy(out->fun_fact, fact->valuestring, sizeof(out->fun_fact));
    }
    if (kid_line && cJSON_IsString(line)) {
        strlcpy(kid_line, line->valuestring, kid_len);
    }
    out->state = cJSON_IsTrue(danger) ? AI_STATE_DANGER : AI_STATE_READY;
    if (!out->word[0] && out->state == AI_STATE_READY && out->name[0]) {
        /* Photos from before the word game: practise the last word of the name ("Orange stool" -> "stool"). */
        const char *last = strrchr(out->name, ' ');
        strlcpy(out->word, last ? last + 1 : out->name, sizeof(out->word));
        for (char *c = out->word; *c; ++c) {
            *c = (char)tolower((unsigned char)*c);
        }
        out->word_derived = true;
    }
    cJSON_Delete(root);
    photo_store_make_path(serial, "pcm", path, sizeof(path));
    struct stat st;
    out->has_voice = stat(path, &st) == 0 && st.st_size > 0;
    photo_store_make_path(serial, "say", path, sizeof(path));
    out->has_say = out->word[0] && stat(path, &st) == 0 && st.st_size > 0;
    photo_store_make_path(serial, "cld", path, sizeof(path));
    out->in_cloud = stat(path, &st) == 0;
    photo_store_make_path(serial, "bon", path, sizeof(path));
    const bool bon = stat(path, &st) == 0 && st.st_size > 0;
    photo_store_make_path(serial, "bsy", path, sizeof(path));
    out->has_bonus = bon && stat(path, &st) == 0 && st.st_size > 0;
    return true;
}

static void store_result(uint32_t serial)
{
    ai_result_t r;
    read_result_json(serial, &r, NULL, 0);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    entry_t *e = find_locked(serial, true);
    if (e) {
        e->result = r;
    }
    xSemaphoreGive(s_lock);
}

void ai_worker_get(uint32_t serial, ai_result_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    entry_t *e = find_locked(serial, false);
    if (e) {
        *out = e->result;
    }
    xSemaphoreGive(s_lock);
}

void ai_worker_notify(uint32_t serial)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    entry_t *e = find_locked(serial, true);
    if (e) {
        memset(&e->result, 0, sizeof(e->result));
        e->failures = 0;
        e->retry_at = 0;
    }
    xSemaphoreGive(s_lock);
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void ai_worker_forget(uint32_t serial)
{
    if (s_waiting_tap == serial) {
        s_waiting_tap = 0;
    }
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_entry_count; ++i) {
        if (s_entries[i].serial == serial) {
            s_entries[i] = s_entries[--s_entry_count];
            break;
        }
    }
    xSemaphoreGive(s_lock);
}

void ai_worker_set_waiting_tap(uint32_t serial)
{
    s_waiting_tap = serial;
}

bool ai_worker_wifi_connected(void)
{
    return s_wifi_up;
}

static volatile sos_state_t s_sos_state;
static TickType_t s_sos_retry_at;

sos_state_t ai_worker_sos_state(void)
{
    return s_sos_state;
}

void ai_worker_send_sos(void)
{
    s_sos_state = SOS_SENDING;
    s_sos_retry_at = xTaskGetTickCount();
    s_sos_pending = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void ai_worker_prewarm(void)
{
    s_warm_requested = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

/* ---------------------------------------------------------------- wifi */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        s_wifi_up = false;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d), reconnecting", d ? d->reason : -1);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip = data;
        ESP_LOGI(TAG, "Wi-Fi connected, IP " IPSTR, IP2STR(&ip->ip_info.ip));
        /* Phone hotspots often fail DNS right after joining: add public backups. */
        esp_netif_dns_info_t dns = {0};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(8, 8, 8, 8);
        esp_netif_set_dns_info(ip->esp_netif, ESP_NETIF_DNS_BACKUP, &dns);
        dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(1, 1, 1, 1);
        esp_netif_set_dns_info(ip->esp_netif, ESP_NETIF_DNS_FALLBACK, &dns);
        s_wifi_up = true;
        s_warm_requested = true;
        if (s_task) {
            xTaskNotifyGive(s_task);
        }
    }
}

static esp_err_t wifi_start(void)
{
    app_config_wifi_t creds;
    esp_err_t err = app_config_load_wifi(&creds);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No Wi-Fi saved in Vibe Mode (%s); AI disabled until configured", esp_err_to_name(err));
        return err;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi init failed");
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, creds.ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, creds.password, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = creds.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    mbedtls_platform_zeroize(&creds, sizeof(creds));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    mbedtls_platform_zeroize(&wc, sizeof(wc));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); /* lowest latency, demo only */
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);
    ESP_LOGI(TAG, "Wi-Fi starting (saved Vibe Mode network)");
    return ESP_OK;
}

/* ---------------------------------------------------------------- http */

typedef struct {
    int status;
    size_t len;
} http_result_t;

static void openai_drop(void)
{
    if (s_oa) {
        esp_http_client_cleanup(s_oa);
        s_oa = NULL;
    }
}

/* One request on client c. Response body goes to s_resp, or is streamed to out_file on HTTP 200. */
static esp_err_t http_exchange(esp_http_client_handle_t c, esp_http_client_method_t method, const char *content_type,
                               const uint8_t *body, size_t body_len, FILE *out_file, http_result_t *res)
{
    s_resp[0] = '\0';
    res->status = 0;
    res->len = 0;
    esp_http_client_set_method(c, method);
    if (content_type) {
        esp_http_client_set_header(c, "Content-Type", content_type);
    }
    esp_err_t err = esp_http_client_open(c, (int)body_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        return err;
    }
    size_t sent = 0;
    while (sent < body_len) {
        size_t chunk = body_len - sent;
        if (chunk > 4096) {
            chunk = 4096;
        }
        const int w = esp_http_client_write(c, (const char *)body + sent, (int)chunk);
        if (w <= 0) {
            ESP_LOGW(TAG, "upload failed at %u/%u", (unsigned)sent, (unsigned)body_len);
            return ESP_FAIL;
        }
        sent += (size_t)w;
    }
    if (esp_http_client_fetch_headers(c) < 0) {
        return ESP_FAIL;
    }
    res->status = esp_http_client_get_status_code(c);
    uint8_t chunk[2048];
    while (true) {
        const int r = esp_http_client_read(c, (char *)chunk, sizeof(chunk));
        if (r < 0) {
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        if (out_file && res->status == 200) {
            if (fwrite(chunk, 1, (size_t)r, out_file) != (size_t)r) {
                return ESP_FAIL;
            }
        } else if (res->len + (size_t)r < MAX_RESP) {
            memcpy(s_resp + res->len, chunk, (size_t)r);
        }
        res->len += (size_t)r;
    }
    if (!out_file || res->status != 200) {
        s_resp[res->len < MAX_RESP ? res->len : MAX_RESP - 1] = '\0';
    }
    return ESP_OK;
}

static esp_http_client_handle_t openai_client(const char *url)
{
    if (!s_oa) {
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
            .keep_alive_enable = true,
        };
        s_oa = esp_http_client_init(&cfg);
        if (s_oa) {
            esp_http_client_set_header(s_oa, "Authorization", "Bearer " OPENAI_API_KEY);
        }
    } else {
        esp_http_client_set_url(s_oa, url);
    }
    return s_oa;
}

/* OpenAI request on the shared keep-alive connection; on a stale connection, reconnect once. */
static esp_err_t openai_request(const char *url, esp_http_client_method_t method, const uint8_t *body,
                                size_t body_len, FILE *out_file, http_result_t *res)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        esp_http_client_handle_t c = openai_client(url);
        if (!c) {
            return ESP_ERR_NO_MEM;
        }
        if (out_file) {
            rewind(out_file);
        }
        const esp_err_t err = http_exchange(c, method, body ? "application/json" : NULL, body, body_len, out_file, res);
        if (err == ESP_OK) {
            s_last_openai = xTaskGetTickCount();
            if (res->status >= 500) {
                openai_drop();
            }
            return ESP_OK;
        }
        openai_drop(); /* stale or broken connection: start fresh */
    }
    return ESP_FAIL;
}

static void openai_warm(void)
{
    if (s_oa && (xTaskGetTickCount() - s_last_openai) < pdMS_TO_TICKS(WARM_IDLE_MS)) {
        return; /* connection is fresh */
    }
    openai_drop();
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    openai_request(OPENAI_WARM_URL, HTTP_METHOD_GET, NULL, 0, NULL, &res);
    ESP_LOGI(TAG, "pre-warmed OpenAI connection: HTTP %d in %u ms", res.status,
             (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
}

/* ---------------------------------------------------------------- fish audio (Pip's voice) */

static esp_http_client_handle_t fish_client(const char *url)
{
    if (!s_fish) {
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
            .keep_alive_enable = true,
        };
        s_fish = esp_http_client_init(&cfg);
        if (s_fish) {
            esp_http_client_set_header(s_fish, "Authorization", "Bearer " FISH_API_KEY);
            esp_http_client_set_header(s_fish, "model", "s1");
        }
    } else {
        esp_http_client_set_url(s_fish, url);
    }
    return s_fish;
}

static void fish_drop(void)
{
    if (s_fish) {
        esp_http_client_cleanup(s_fish);
        s_fish = NULL;
    }
}

static esp_err_t fish_request(const char *url, esp_http_client_method_t method, const uint8_t *body, size_t body_len,
                              FILE *out_file, http_result_t *res)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        esp_http_client_handle_t c = fish_client(url);
        if (!c) {
            return ESP_ERR_NO_MEM;
        }
        if (out_file) {
            rewind(out_file);
        }
        const esp_err_t err = http_exchange(c, method, body ? "application/json" : NULL, body, body_len, out_file, res);
        if (err == ESP_OK) {
            s_last_fish = xTaskGetTickCount();
            if (res->status >= 500) {
                fish_drop();
            }
            return ESP_OK;
        }
        fish_drop();
    }
    return ESP_FAIL;
}

static void fish_warm(void)
{
    if (!FISH_API_KEY[0] || (s_fish && (xTaskGetTickCount() - s_last_fish) < pdMS_TO_TICKS(WARM_IDLE_MS))) {
        return;
    }
    fish_drop();
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    fish_request(FISH_WARM_URL, HTTP_METHOD_GET, NULL, 0, NULL, &res);
    ESP_LOGI(TAG, "pre-warmed Fish Audio connection: HTTP %d in %u ms", res.status,
             (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
}

/* Pip's voice via Fish Audio: raw 16-bit mono PCM at 24 kHz, same as the built-in clips. */
static esp_err_t fish_tts(const char *text, const char *path)
{
    if (!FISH_API_KEY[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "text", text);
    cJSON_AddStringToObject(body, "reference_id", FISH_VOICE_ID);
    cJSON_AddStringToObject(body, "format", "pcm");
    cJSON_AddNumberToObject(body, "sample_rate", 24000);
    cJSON_AddStringToObject(body, "latency", "balanced");
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    ESP_RETURN_ON_FALSE(payload, ESP_ERR_NO_MEM, TAG, "fish json failed");

    char tmp[40];
    snprintf(tmp, sizeof(tmp), "%s~", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        cJSON_free(payload);
        return ESP_FAIL;
    }
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    const esp_err_t err = fish_request(FISH_TTS_URL, HTTP_METHOD_POST, (const uint8_t *)payload, strlen(payload), f, &res);
    cJSON_free(payload);
    fflush(f);
    const long written = ftell(f);
    fsync(fileno(f));
    fclose(f);
    ESP_LOGI(TAG, "voice (fish): HTTP %d, %ld bytes in %u ms", res.status, written,
             (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    if (err != ESP_OK || res.status != 200 || written < 4800) {
        unlink(tmp);
        ESP_LOGW(TAG, "fish voice failed: %.200s", res.status == 200 ? "short audio" : (const char *)s_resp);
        return ESP_FAIL;
    }
    unlink(path);
    return rename(tmp, path) == 0 ? ESP_OK : ESP_FAIL;
}

/* ---------------------------------------------------------------- openai */

static cJSON *vision_schema(void)
{
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "type", "object");
    cJSON_AddFalseToObject(s, "additionalProperties");
    const char *req[] = {"name",    "category", "fun_fact",       "kid_line",  "word",
                         "word_ms", "word_zh",  "word_zh_pinyin", "dangerous", "danger_reason"};
    cJSON_AddItemToObject(s, "required", cJSON_CreateStringArray(req, 10));
    cJSON *p = cJSON_AddObjectToObject(s, "properties");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "name"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "word"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "word_ms"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "word_zh"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "word_zh_pinyin"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "fun_fact"), "type", "string");
    cJSON *cat = cJSON_AddObjectToObject(p, "category");
    cJSON_AddStringToObject(cat, "type", "string");
    const char *cats[] = {"object", "animal", "plant", "place", "person", "activity", "food", "vehicle"};
    cJSON_AddItemToObject(cat, "enum", cJSON_CreateStringArray(cats, 8));
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "kid_line"), "type", "string");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "dangerous"), "type", "boolean");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(p, "danger_reason"), "type", "string");
    return s;
}

static cJSON *openai_vision(const uint8_t *jpeg, size_t jpeg_len)
{
    size_t b64_len = 0;
    mbedtls_base64_encode(NULL, 0, &b64_len, jpeg, jpeg_len);
    const size_t prefix_len = strlen("data:image/jpeg;base64,");
    char *data_url = heap_caps_malloc(prefix_len + b64_len + 1, MALLOC_CAP_SPIRAM);
    if (!data_url) {
        return NULL;
    }
    memcpy(data_url, "data:image/jpeg;base64,", prefix_len);
    size_t olen = 0;
    mbedtls_base64_encode((unsigned char *)data_url + prefix_len, b64_len + 1, &olen, jpeg, jpeg_len);
    data_url[prefix_len + olen] = '\0';

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", VISION_MODEL);
    cJSON_AddStringToObject(body, "reasoning_effort", "none");
    cJSON *msgs = cJSON_AddArrayToObject(body, "messages");
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", VISION_PROMPT);
    cJSON_AddItemToArray(msgs, sys);
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON *content = cJSON_AddArrayToObject(user, "content");
    cJSON *img = cJSON_CreateObject();
    cJSON_AddStringToObject(img, "type", "image_url");
    cJSON *iu = cJSON_AddObjectToObject(img, "image_url");
    cJSON_AddItemToObject(iu, "url", cJSON_CreateStringReference(data_url));
    cJSON_AddStringToObject(iu, "detail", "low");
    cJSON_AddItemToArray(content, img);
    cJSON_AddItemToArray(msgs, user);
    cJSON *rf = cJSON_AddObjectToObject(body, "response_format");
    cJSON_AddStringToObject(rf, "type", "json_schema");
    cJSON *js = cJSON_AddObjectToObject(rf, "json_schema");
    cJSON_AddStringToObject(js, "name", "photo");
    cJSON_AddTrueToObject(js, "strict");
    cJSON_AddItemToObject(js, "schema", vision_schema());

    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    heap_caps_free(data_url);
    if (!payload) {
        return NULL;
    }
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    const esp_err_t err =
        openai_request(OPENAI_CHAT_URL, HTTP_METHOD_POST, (const uint8_t *)payload, strlen(payload), NULL, &res);
    cJSON_free(payload);
    ESP_LOGI(TAG, "vision: HTTP %d in %u ms", res.status, (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    if (err != ESP_OK || res.status != 200) {
        ESP_LOGW(TAG, "vision failed: %.300s", (const char *)s_resp);
        return NULL;
    }
    cJSON *root = cJSON_Parse((const char *)s_resp);
    cJSON *out = NULL;
    if (root) {
        const cJSON *msg = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0), "message");
        const cJSON *text = cJSON_GetObjectItem(msg, "content");
        if (cJSON_IsString(text)) {
            out = cJSON_Parse(text->valuestring);
        }
        cJSON_Delete(root);
    }
    return out;
}

static esp_err_t openai_tts(const char *text, const char *path)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", TTS_MODEL);
    cJSON_AddStringToObject(body, "voice", TTS_VOICE);
    cJSON_AddStringToObject(body, "input", text);
    cJSON_AddStringToObject(body, "instructions", TTS_INSTRUCTIONS);
    cJSON_AddStringToObject(body, "response_format", "pcm");
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    ESP_RETURN_ON_FALSE(payload, ESP_ERR_NO_MEM, TAG, "tts json failed");

    char tmp[40];
    snprintf(tmp, sizeof(tmp), "%s~", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        cJSON_free(payload);
        return ESP_FAIL;
    }
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    esp_err_t err =
        openai_request(OPENAI_TTS_URL, HTTP_METHOD_POST, (const uint8_t *)payload, strlen(payload), f, &res);
    cJSON_free(payload);
    fflush(f);
    const long written = ftell(f);
    fsync(fileno(f));
    fclose(f);
    ESP_LOGI(TAG, "tts: HTTP %d, %ld bytes in %u ms", res.status, written,
             (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    if (err != ESP_OK || res.status != 200 || written < 4800) {
        unlink(tmp);
        ESP_LOGW(TAG, "tts failed: %.200s", res.status == 200 ? "short audio" : (const char *)s_resp);
        return ESP_FAIL;
    }
    unlink(path);
    return rename(tmp, path) == 0 ? ESP_OK : ESP_FAIL;
}

/* ---------------------------------------------------------------- guardrail */

static bool contains_blocked(const char *text)
{
    if (!text) {
        return false;
    }
    char low[400];
    size_t i = 0;
    for (; text[i] && i < sizeof(low) - 2; ++i) {
        low[i] = (char)tolower((unsigned char)text[i]);
    }
    low[i++] = ' ';
    low[i] = '\0';
    for (size_t w = 0; w < sizeof(BLOCKED_WORDS) / sizeof(BLOCKED_WORDS[0]); ++w) {
        const char *hit = strstr(low, BLOCKED_WORDS[w]);
        /* whole-word-ish: the match must start at a word boundary */
        while (hit) {
            if (hit == low || !isalpha((unsigned char)hit[-1])) {
                return true;
            }
            hit = strstr(hit + 1, BLOCKED_WORDS[w]);
        }
    }
    return false;
}

static void apply_guardrail(cJSON *res)
{
    const char *fields[] = {"name", "fun_fact", "kid_line", "word", "word_ms", "word_zh", "word_zh_pinyin"};
    bool bad = false;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        const cJSON *f = cJSON_GetObjectItem(res, fields[i]);
        bad |= cJSON_IsString(f) && contains_blocked(f->valuestring);
    }
    if (!bad) {
        return;
    }
    ESP_LOGW(TAG, "guardrail: replaced an unsafe answer");
    cJSON_ReplaceItemInObject(res, "name", cJSON_CreateString("Something cool"));
    cJSON_ReplaceItemInObject(res, "fun_fact", cJSON_CreateString("What a great find!"));
    cJSON_ReplaceItemInObject(res, "kid_line",
                              cJSON_CreateString("Wow, what an interesting find! Let's keep exploring. Great job, explorer!"));
    for (size_t i = 3; i < sizeof(fields) / sizeof(fields[0]); ++i) { /* no word game for a replaced answer */
        cJSON_ReplaceItemInObject(res, fields[i], cJSON_CreateString(""));
    }
}

/* ---------------------------------------------------------------- pushover */

static void mp_field(char **p, const char *boundary, const char *name, const char *value)
{
    *p += sprintf(*p, "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n", boundary, name, value);
}

static esp_err_t pushover_alert(const char *title, const char *message, const uint8_t *jpeg, size_t jpeg_len)
{
    if (strlen(PUSHOVER_USER_KEY) == 0 || strlen(PUSHOVER_APP_TOKEN) == 0) {
        ESP_LOGW(TAG, "Pushover keys not set; alert skipped: %s", title);
        return ESP_ERR_INVALID_STATE;
    }
    static const char *boundary = "fyfBoundary7MA4YWxkTrZu0gW";
    const size_t cap = 4096 + jpeg_len;
    uint8_t *body = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(body, ESP_ERR_NO_MEM, TAG, "alert alloc failed");
    char *p = (char *)body;
    mp_field(&p, boundary, "token", PUSHOVER_APP_TOKEN);
    mp_field(&p, boundary, "user", PUSHOVER_USER_KEY);
    mp_field(&p, boundary, "title", title);
    mp_field(&p, boundary, "message", message);
    mp_field(&p, boundary, "priority", "2");
    mp_field(&p, boundary, "retry", "30");
    mp_field(&p, boundary, "expire", "1800");
    mp_field(&p, boundary, "sound", "siren");
    mp_field(&p, boundary, "url", DEMO_MAP_URL);
    mp_field(&p, boundary, "url_title", "Open location in Google Maps");
    if (jpeg && jpeg_len > 0) {
        p += sprintf(p,
                     "--%s\r\nContent-Disposition: form-data; name=\"attachment\"; filename=\"photo.jpg\"\r\n"
                     "Content-Type: image/jpeg\r\n\r\n",
                     boundary);
        memcpy(p, jpeg, jpeg_len);
        p += jpeg_len;
        p += sprintf(p, "\r\n");
    }
    p += sprintf(p, "--%s--\r\n", boundary);

    char ctype[80];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", boundary);
    http_result_t res = {0};
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 3 && (err != ESP_OK || res.status != 200); ++attempt) {
        esp_http_client_config_t cfg = {
            .url = "https://api.pushover.net/1/messages.json",
            .timeout_ms = HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) {
            break;
        }
        err = http_exchange(c, HTTP_METHOD_POST, ctype, body, (size_t)(p - (char *)body), NULL, &res);
        esp_http_client_cleanup(c);
        if (err != ESP_OK || res.status != 200) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    heap_caps_free(body);
    ESP_LOGI(TAG, "pushover: HTTP %d %.120s", res.status, (const char *)s_resp);
    return (err == ESP_OK && res.status == 200) ? ESP_OK : ESP_FAIL;
}

/* ntfy.sh push to the parent's phone: urgent priority (alarm), photo attached, "Open map" button. */
#ifndef NTFY_TOPIC
#define NTFY_TOPIC ""
#endif
static esp_err_t ntfy_alert(const char *title, const char *message, const uint8_t *jpeg, size_t jpeg_len)
{
    if (!NTFY_TOPIC[0]) {
        ESP_LOGW(TAG, "ntfy topic not set; alert skipped: %s", title);
        return ESP_ERR_INVALID_STATE;
    }
    /* An SOS must get out: close the AI keep-alive TLS sessions so this one has enough internal RAM. */
    openai_drop();
    fish_drop();
    esp_err_t err = ESP_FAIL;
    http_result_t res = {0};
    for (int attempt = 0; attempt < 4 && (err != ESP_OK || res.status != 200); ++attempt) {
        esp_http_client_config_t cfg = {
            .url = "https://ntfy.sh/" NTFY_TOPIC,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) {
            break;
        }
        esp_http_client_set_header(c, "Title", title);
        esp_http_client_set_header(c, "Priority", "urgent");
        esp_http_client_set_header(c, "Tags", "rotating_light,sos");
        esp_http_client_set_header(c, "Click", DEMO_MAP_URL);
        esp_http_client_set_header(c, "Actions", "view, Open map, " DEMO_MAP_URL);
        if (jpeg && jpeg_len) {
            /* Photo as the body, text in the Message header (ntfy attachment mode).
             * Headers can't contain newlines: ntfy turns a literal "\n" back into one. */
            char hdr[400];
            size_t j = 0;
            for (size_t i = 0; message[i] && j + 3 < sizeof(hdr); ++i) {
                if (message[i] == '\n') {
                    hdr[j++] = '\\';
                    hdr[j++] = 'n';
                } else if ((unsigned char)message[i] >= 0x20 && (unsigned char)message[i] < 0x7f) {
                    hdr[j++] = message[i];
                }
            }
            hdr[j] = '\0';
            esp_http_client_set_header(c, "Message", hdr);
            esp_http_client_set_header(c, "Filename", "photo.jpg");
            err = http_exchange(c, HTTP_METHOD_PUT, "image/jpeg", jpeg, jpeg_len, NULL, &res);
        } else {
            err = http_exchange(c, HTTP_METHOD_POST, "text/plain", (const uint8_t *)message, strlen(message), NULL,
                                &res);
        }
        esp_http_client_cleanup(c);
        if (err != ESP_OK || res.status != 200) {
            vTaskDelay(pdMS_TO_TICKS(800));
        }
    }
    ESP_LOGI(TAG, "ntfy alert '%s': HTTP %d", title, res.status);
    return (err == ESP_OK && res.status == 200) ? ESP_OK : ESP_FAIL;
}

/* Parent alert: ntfy (phone alarm) first, Pushover too if configured. */
static void parent_alert(const char *title, const char *message, const uint8_t *jpeg, size_t jpeg_len)
{
    ntfy_alert(title, message, jpeg, jpeg_len);
    if (strlen(PUSHOVER_USER_KEY) && strlen(PUSHOVER_APP_TOKEN)) {
        pushover_alert(title, message, jpeg, jpeg_len);
    }
}

static void now_string(char *out, size_t n)
{
    time_t t = time(NULL);
    if (t < 1700000000) {
        strlcpy(out, "", n);
        return;
    }
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%d %b %Y, %I:%M %p", &tm);
}

static void send_sos(void)
{
    char when[40], msg[256];
    now_string(when, sizeof(when));
    snprintf(msg, sizeof(msg), "Your child pressed the SOS button on their explorer camera.\n%s%s%s", DEMO_LOCATION,
             when[0] ? "\n" : "", when);
    size_t jpeg_len = 0;
    const uint32_t count = photo_store_get_count();
    if (count == 0 || photo_store_load_jpeg(count - 1, s_jpeg, MAX_JPEG, &jpeg_len) != ESP_OK) {
        jpeg_len = 0;
    }
    /* Photo first; if that upload fails, a text-only alert still gets through. */
    esp_err_t err = ntfy_alert("SOS! Your child needs help", msg, s_jpeg, jpeg_len);
    if (err != ESP_OK && jpeg_len) {
        err = ntfy_alert("SOS! Your child needs help", msg, NULL, 0);
    }
    s_sos_state = (err == ESP_OK) ? SOS_SENT : SOS_FAILED;
    ESP_LOGW(TAG, "SOS delivery: %s", err == ESP_OK ? "SENT" : "FAILED");
    if (err != ESP_OK) { /* keep trying every 3 s until the alert gets through */
        s_sos_retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(3000);
        s_sos_pending = true;
    }
    if (strlen(PUSHOVER_USER_KEY) && strlen(PUSHOVER_APP_TOKEN)) {
        pushover_alert("SOS! Your child needs help", msg, s_jpeg, jpeg_len);
    }
}

/* ---------------------------------------------------------------- worker */

static void service_sos(void)
{
    if (s_sos_pending && s_wifi_up && (int32_t)(xTaskGetTickCount() - s_sos_retry_at) >= 0) {
        s_sos_pending = false;
        send_sos();
    }
}

static bool photo_exists(uint32_t serial)
{
    char path[32];
    photo_store_make_path(serial, "jpg", path, sizeof(path));
    struct stat st;
    return stat(path, &st) == 0;
}

/* Phase 1: vision -> result file. */
static esp_err_t analyse(uint32_t serial)
{
    char path[32];
    photo_store_make_path(serial, "jpg", path, sizeof(path));
    size_t jpeg_len = 0;
    ESP_RETURN_ON_ERROR(photo_store_read_file(path, s_jpeg, MAX_JPEG, &jpeg_len), TAG, "load photo failed");
    ESP_LOGI(TAG, "analysing photo %04u (%u bytes)", (unsigned)serial, (unsigned)jpeg_len);

    cJSON *res = openai_vision(s_jpeg, jpeg_len);
    ESP_RETURN_ON_FALSE(res, ESP_FAIL, TAG, "vision returned nothing");
    if (!cJSON_IsString(cJSON_GetObjectItem(res, "name")) || !cJSON_IsString(cJSON_GetObjectItem(res, "kid_line"))) {
        cJSON_Delete(res);
        return ESP_FAIL;
    }
    apply_guardrail(res);
    const char *name = cJSON_GetObjectItem(res, "name")->valuestring;
    const bool dangerous = cJSON_IsTrue(cJSON_GetObjectItem(res, "dangerous"));
    ESP_LOGI(TAG, "photo %04u = '%s'%s : %s", (unsigned)serial, name, dangerous ? " [DANGER]" : "",
             cJSON_GetObjectItem(res, "kid_line")->valuestring);

    if (!photo_exists(serial)) { /* "Take Again" deleted it meanwhile */
        cJSON_Delete(res);
        return ESP_OK;
    }
    char when[40];
    now_string(when, sizeof(when));
    cJSON_AddStringToObject(res, "taken", when);
    cJSON_AddStringToObject(res, "location", DEMO_LOCATION);
    char *json = cJSON_PrintUnformatted(res);
    photo_store_make_path(serial, "jsn", path, sizeof(path));
    esp_err_t err = json ? photo_store_write_file(path, json, strlen(json)) : ESP_ERR_NO_MEM;
    cJSON_free(json);
    if (err == ESP_OK) {
        store_result(serial); /* the name shows on screen right now */
    }
    if (err == ESP_OK && dangerous) {
        const TickType_t now = xTaskGetTickCount();
        if (s_last_alert == 0 || (now - s_last_alert) * portTICK_PERIOD_MS > ALERT_COOLDOWN_MS) {
            s_last_alert = now;
            const cJSON *reason = cJSON_GetObjectItem(res, "danger_reason");
            char msg[320];
            snprintf(msg, sizeof(msg), "Your child photographed something dangerous: %s. %s\n%s", name,
                     cJSON_IsString(reason) ? reason->valuestring : "", DEMO_LOCATION);
            parent_alert("Danger spotted by your child", msg, s_jpeg, jpeg_len);
        }
    }
    cJSON_Delete(res);
    return err;
}

/* ---------------------------------------------------------------- Cloudflare sync
 * Every find is uploaded to the findyourframe Worker (R2). The board keeps photos, thumbnails and results;
 * big voice clips are deleted locally once they are safely in the cloud, and downloaded again on demand. */

#ifndef FYF_CLOUD_URL
#define FYF_CLOUD_URL ""
#endif
#ifndef FYF_CLOUD_TOKEN
#define FYF_CLOUD_TOKEN ""
#endif
#define CLOUD_DEVICE   "mosaico"
#define ROOM_FOR_VOICE (900 * 1024) /* free space wanted before making new voice clips */

static const char *const CLOUD_FILES[][2] = {
    {"jpg", "photo.jpg"}, {"thb", "thumb.rgb565"}, {"jsn", "result.json"}, {"pcm", "voice.pcm"}, {"say", "say.pcm"},
};

static bool local_file(uint32_t serial, const char *ext, size_t *size)
{
    char path[32];
    photo_store_make_path(serial, ext, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        return false;
    }
    if (size) {
        *size = (size_t)st.st_size;
    }
    return true;
}

static esp_err_t cloud_req(esp_http_client_method_t method, uint32_t serial, const char *kind, const uint8_t *body,
                           size_t len, FILE *out_file, http_result_t *res)
{
    if (!FYF_CLOUD_URL[0] || !FYF_CLOUD_TOKEN[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    char url[200];
    snprintf(url, sizeof(url), "%s/v1/finds/%s/%u/%s", FYF_CLOUD_URL, CLOUD_DEVICE, (unsigned)serial, kind);
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(c, "Authorization", "Bearer " FYF_CLOUD_TOKEN);
    const esp_err_t err = http_exchange(c, method, body ? "application/octet-stream" : NULL, body, len, out_file, res);
    esp_http_client_cleanup(c);
    return err;
}

/* Upload every local file of a find; on success write the NNNN.cld marker. */
static bool cloud_upload(uint32_t serial)
{
    if (local_file(serial, "cld", NULL)) {
        return true;
    }
    if (!FYF_CLOUD_URL[0]) {
        return false;
    }
    const TickType_t t0 = xTaskGetTickCount();
    for (size_t i = 0; i < sizeof(CLOUD_FILES) / sizeof(CLOUD_FILES[0]); ++i) {
        size_t size = 0;
        if (!local_file(serial, CLOUD_FILES[i][0], &size)) {
            continue;
        }
        uint8_t *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        if (!buf) {
            return false;
        }
        char path[32];
        photo_store_make_path(serial, CLOUD_FILES[i][0], path, sizeof(path));
        size_t n = 0;
        esp_err_t err = photo_store_read_file(path, buf, size, &n);
        http_result_t res = {0};
        if (err == ESP_OK) {
            err = cloud_req(HTTP_METHOD_PUT, serial, CLOUD_FILES[i][1], buf, n, NULL, &res);
        }
        heap_caps_free(buf);
        if (err != ESP_OK || res.status != 200) {
            ESP_LOGW(TAG, "cloud upload %04u/%s failed (HTTP %d)", (unsigned)serial, CLOUD_FILES[i][1], res.status);
            return false;
        }
    }
    char marker[32];
    photo_store_make_path(serial, "cld", marker, sizeof(marker));
    photo_store_write_file(marker, "1", 1);
    store_result(serial); /* screen / status know it is backed up */
    ESP_LOGI(TAG, "find %04u saved to Cloudflare (%u ms)", (unsigned)serial,
             (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    return true;
}

/* Download one file of a find from the cloud into the local store. */
static esp_err_t cloud_fetch(uint32_t serial, const char *ext, const char *kind)
{
    char path[32], tmp[40];
    photo_store_make_path(serial, ext, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s~", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return ESP_FAIL;
    }
    http_result_t res = {0};
    const esp_err_t err = cloud_req(HTTP_METHOD_GET, serial, kind, NULL, 0, f, &res);
    fflush(f);
    const long written = ftell(f);
    fclose(f);
    if (err != ESP_OK || res.status != 200 || written <= 0) {
        unlink(tmp);
        return ESP_FAIL;
    }
    unlink(path);
    ESP_LOGI(TAG, "downloaded %04u/%s from Cloudflare (%ld bytes)", (unsigned)serial, kind, written);
    return rename(tmp, path) == 0 ? ESP_OK : ESP_FAIL;
}

static uint64_t store_free_bytes(void)
{
    uint64_t total = 0, free_bytes = 0;
    esp_vfs_fat_info("/photos", &total, &free_bytes);
    return free_bytes;
}

static void store_result(uint32_t serial);

/* Free space by removing voice clips of the oldest finds - only once they are safely in the cloud. */
static void make_room(size_t need, uint32_t keep)
{
    if (store_free_bytes() >= need) {
        return;
    }
    const uint32_t count = photo_store_get_count();
    static const char *const audio[] = {"pcm", "say", "bon", "bsy"};
    for (uint32_t i = 0; i < count && store_free_bytes() < need; ++i) {
        const uint32_t s = photo_store_get_serial(i);
        if (s == keep || !local_file(s, "pcm", NULL)) {
            continue;
        }
        if (!cloud_upload(s)) {
            continue; /* never delete something that isn't in the cloud */
        }
        for (size_t k = 0; k < sizeof(audio) / sizeof(audio[0]); ++k) {
            char path[32];
            photo_store_make_path(s, audio[k], path, sizeof(path));
            unlink(path);
        }
        store_result(s);
        ESP_LOGI(TAG, "freed voice of %04u (kept in Cloudflare), %u KB free", (unsigned)s,
                 (unsigned)(store_free_bytes() / 1024));
    }
}

/* Voice of a find that lives in the cloud: download it back. */
static bool cloud_restore_voice(uint32_t serial)
{
    if (!local_file(serial, "cld", NULL)) {
        return false;
    }
    make_room(ROOM_FOR_VOICE, serial);
    const bool ok = cloud_fetch(serial, "pcm", "voice.pcm") == ESP_OK;
    if (ok) {
        cloud_fetch(serial, "say", "say.pcm"); /* optional */
        store_result(serial);
    }
    return ok;
}

static void run_attempt(void);
static void service_sos(void);
static volatile bool s_attempt_requested;

/* Urgent work first: a waiting child's word check, then any SOS. */
static void service_urgent(void)
{
    if (s_attempt_requested) {
        run_attempt();
    }
    service_sos();
}

static esp_err_t any_tts(const char *text, const char *path)
{
    return (fish_tts(text, path) == ESP_OK || openai_tts(text, path) == ESP_OK) ? ESP_OK : ESP_FAIL;
}

/* Bonus round clips: "Now in Malay! Bottle in Malay is botol. Say it with me: botol!" (+ short retry). */
static void make_bonus(uint32_t serial, const ai_result_t *r)
{
    if (r->has_bonus || !r->word[0]) {
        return;
    }
    const lesson_lang_t lang = ai_bonus_lang(serial);
    const char *target = lang == LANG_MS ? r->word_ms : r->word_zh;
    if (!target[0]) {
        return; /* older photo without translations */
    }
    char intro[200], retry[96], path[32];
    if (lang == LANG_MS) {
        snprintf(intro, sizeof(intro), "Now in Malay! %s in Malay is %s. Say it with me: %s!", r->word, target, target);
        snprintf(retry, sizeof(retry), "Say it with me: %s!", target);
    } else {
        snprintf(intro, sizeof(intro), "Now in Chinese! %s in Chinese is %s. Say it with me: %s!", r->word, target,
                 target);
        snprintf(retry, sizeof(retry), "Say it with me: %s!", target);
    }
    service_urgent();
    photo_store_make_path(serial, "bsy", path, sizeof(path));
    if (any_tts(retry, path) != ESP_OK) {
        return;
    }
    service_urgent();
    photo_store_make_path(serial, "bon", path, sizeof(path));
    if (any_tts(intro, path) == ESP_OK) {
        store_result(serial);
        ESP_LOGI(TAG, "bonus (%s) ready for %04u: %s", lang == LANG_MS ? "BM" : "ZH", (unsigned)serial, target);
    }
}

/* Phase 2: kid_line -> voice file. */
static esp_err_t speak(uint32_t serial)
{
    ai_result_t r;
    char line[300] = {0};
    if (!read_result_json(serial, &r, line, sizeof(line)) || !line[0]) {
        return ESP_FAIL;
    }
    make_room(ROOM_FOR_VOICE, serial);
    if (!r.has_voice && r.in_cloud && cloud_restore_voice(serial)) {
        return ESP_OK;
    }
    char path[32];
    photo_store_make_path(serial, "pcm", path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size == 0) {
        char full[400];
        if (r.word[0]) {
            snprintf(full, sizeof(full), "%s Say it with me: %s!", line, r.word);
        } else {
            strlcpy(full, line, sizeof(full));
        }
        if (fish_tts(full, path) != ESP_OK) {
            ESP_LOGW(TAG, "falling back to OpenAI voice");
            ESP_RETURN_ON_ERROR(openai_tts(full, path), TAG, "voice failed");
        }
        store_result(serial); /* the answer can play now; the retry clip follows */
        if (s_waiting_tap == serial) {
            s_waiting_tap = 0;
            audio_play_file(path);
        }
    }
    if (r.word[0]) {
        char say_path[32], say[80];
        photo_store_make_path(serial, "say", say_path, sizeof(say_path));
        snprintf(say, sizeof(say), "Say it with me: %s!", r.word);
        if (fish_tts(say, say_path) != ESP_OK && openai_tts(say, say_path) != ESP_OK) {
            ESP_LOGW(TAG, "retry clip failed (lesson will reuse the full answer)");
        }
    }
    if (!photo_exists(serial)) {
        unlink(path);
        return ESP_OK;
    }
    store_result(serial);
    ai_result_t fresh;
    if (read_result_json(serial, &fresh, NULL, 0)) {
        make_bonus(serial, &fresh); /* BM / Mandarin bonus round, ready before the English game ends */
    }
    cloud_upload(serial); /* back up the find to Cloudflare */
    return ESP_OK;
}

static volatile uint32_t s_say_request;
static volatile uint32_t s_test_word_request;

void ai_worker_prepare_test_word(uint32_t serial)
{
    s_test_word_request = serial;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

static void run_test_word_request(void)
{
    const uint32_t serial = s_test_word_request;
    s_test_word_request = 0;
    ai_result_t r;
    if (!serial || !read_result_json(serial, &r, NULL, 0) || !r.word[0]) {
        return;
    }
    char path[32], text[48];
    photo_store_make_path(serial, "wrd", path, sizeof(path));
    snprintf(text, sizeof(text), "%s!", r.word);
    any_tts(text, path);
}

void ai_worker_ensure_say(uint32_t serial)
{
    s_say_request = serial;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

/* Generate NNNN.say for a photo that doesn't have it yet (older photos opened in My finds). */
static void run_say_request(void)
{
    const uint32_t serial = s_say_request;
    s_say_request = 0;
    ai_result_t r;
    if (!serial || !read_result_json(serial, &r, NULL, 0)) {
        return;
    }
    if (!r.has_voice && r.in_cloud && cloud_restore_voice(serial)) {
        read_result_json(serial, &r, NULL, 0);
    }
    if (!r.word[0]) {
        return;
    }
    if (!r.has_say) {
        char path[32], say[80];
        photo_store_make_path(serial, "say", path, sizeof(path));
        snprintf(say, sizeof(say), "Say it with me: %s!", r.word);
        if (any_tts(say, path) == ESP_OK) {
            store_result(serial);
            ESP_LOGI(TAG, "say clip ready for %04u (%s)", (unsigned)serial, r.word);
        }
    }
    make_bonus(serial, &r);
}

/* ---------------------------------------------------------------- pronunciation check */

static volatile attempt_state_t s_attempt = ATTEMPT_IDLE;
static const int16_t *s_attempt_pcm;
static size_t s_attempt_samples;
static char s_attempt_word[112];
static char s_attempt_heard[48];

void ai_worker_attempt_heard(char *out, size_t n)
{
    strlcpy(out, s_attempt_heard, n);
}

static lesson_lang_t s_attempt_lang;

void ai_worker_check_attempt(const int16_t *pcm, size_t samples, const char *target_word, lesson_lang_t lang)
{
    s_attempt_heard[0] = '\0';
    s_attempt_lang = lang;
    s_attempt_pcm = pcm;
    s_attempt_samples = samples;
    strlcpy(s_attempt_word, target_word ? target_word : "", sizeof(s_attempt_word));
    s_attempt = ATTEMPT_PENDING;
    s_attempt_requested = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

attempt_state_t ai_worker_attempt_result(void)
{
    return s_attempt;
}

/* Malay / Mandarin: an audio-aware model hears the attempt and knows the target word (kid-lenient). */
static void run_attempt_judge(void)
{
    const size_t pcm_bytes = s_attempt_samples * 2;
    const size_t wav_len = 44 + pcm_bytes;
    uint8_t *wav = heap_caps_malloc(wav_len, MALLOC_CAP_SPIRAM);
    size_t b64_len = 0;
    char *b64 = NULL;
    if (wav) {
        const uint32_t rate = 24000, byte_rate = rate * 2, data_len = (uint32_t)pcm_bytes, riff_len = 36 + data_len;
        const uint32_t fmt_len = 16;
        const uint16_t pcm_fmt = 1, ch = 1, align = 2, bits = 16;
        memcpy(wav, "RIFF", 4); memcpy(wav + 4, &riff_len, 4); memcpy(wav + 8, "WAVEfmt ", 8);
        memcpy(wav + 16, &fmt_len, 4); memcpy(wav + 20, &pcm_fmt, 2); memcpy(wav + 22, &ch, 2);
        memcpy(wav + 24, &rate, 4); memcpy(wav + 28, &byte_rate, 4); memcpy(wav + 32, &align, 2);
        memcpy(wav + 34, &bits, 2); memcpy(wav + 36, "data", 4); memcpy(wav + 40, &data_len, 4);
        memcpy(wav + 44, s_attempt_pcm, pcm_bytes);
        mbedtls_base64_encode(NULL, 0, &b64_len, wav, wav_len);
        b64 = heap_caps_malloc(b64_len + 1, MALLOC_CAP_SPIRAM);
    }
    if (!b64) {
        heap_caps_free(wav);
        s_attempt = ATTEMPT_CORRECT; /* never block the child on our errors */
        return;
    }
    size_t olen = 0;
    mbedtls_base64_encode((unsigned char *)b64, b64_len + 1, &olen, wav, wav_len);
    b64[olen] = '\0';
    heap_caps_free(wav);

    const char *lang = s_attempt_lang == LANG_MS   ? "Malay (Bahasa Melayu)"
                       : s_attempt_lang == LANG_ZH ? "Mandarin Chinese"
                                                   : "English";
    char ask[256];
    snprintf(ask, sizeof(ask), "The child was asked to say the %s word: %s. Did they say it?", lang, s_attempt_word);
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", "gpt-audio");
    const char *mods[] = {"text"};
    cJSON_AddItemToObject(body, "modalities", cJSON_CreateStringArray(mods, 1));
    cJSON *msgs = cJSON_AddArrayToObject(body, "messages");
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(
        sys, "content",
        s_attempt_lang == LANG_EN
            ? "You check a young child's (age 3-6) pronunciation in an English word game. Answer yes ONLY if the "
              "child said the target word. A different word is no, even if it rhymes or sounds similar (for example "
              "'fall' or 'ball' for 'stall', 'night' for 'light', 'battle' for 'bottle', 'bone' for 'phone', 'bear' "
              "for 'chair'). Silence, noise or a whole different phrase is no. Child pronunciation, an accent, or "
              "slightly unclear but clearly the same word is yes. Reply with exactly one word: yes or no."
            : "You check a young child's (age 3-6) pronunciation in a language game. Be kind and lenient: accents, "
              "child speech and approximate tones count as yes, and when it is close, answer yes. Answer no only if "
              "it is clearly a different word, silence, or English instead of the target language. Reply with "
              "exactly one word: yes or no.");
    cJSON_AddItemToArray(msgs, sys);
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON *content = cJSON_AddArrayToObject(user, "content");
    cJSON *q = cJSON_CreateObject();
    cJSON_AddStringToObject(q, "type", "text");
    cJSON_AddStringToObject(q, "text", ask);
    cJSON_AddItemToArray(content, q);
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "type", "input_audio");
    cJSON *ia = cJSON_AddObjectToObject(a, "input_audio");
    cJSON_AddItemToObject(ia, "data", cJSON_CreateStringReference(b64));
    cJSON_AddStringToObject(ia, "format", "wav");
    cJSON_AddItemToArray(content, a);
    cJSON_AddItemToArray(msgs, user);
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    heap_caps_free(b64);
    if (!payload) {
        s_attempt = ATTEMPT_CORRECT;
        return;
    }
    http_result_t res = {0};
    const TickType_t t0 = xTaskGetTickCount();
    const esp_err_t err =
        openai_request(OPENAI_CHAT_URL, HTTP_METHOD_POST, (const uint8_t *)payload, strlen(payload), NULL, &res);
    cJSON_free(payload);
    if (err != ESP_OK || res.status != 200) {
        ESP_LOGW(TAG, "judge failed (HTTP %d)", res.status);
        snprintf(s_attempt_heard, sizeof(s_attempt_heard), "judge HTTP %d", res.status);
        s_attempt = ATTEMPT_ERROR;
        return;
    }
    int verdict = -1; /* 1 yes, 0 no, -1 unusable */
    cJSON *root = cJSON_Parse((const char *)s_resp);
    const cJSON *msg = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0), "message");
    const cJSON *text = cJSON_GetObjectItem(msg, "content");
    if (cJSON_IsString(text)) {
        const char *v = text->valuestring;
        while (*v == ' ' || *v == '\n' || *v == '"') {
            ++v;
        }
        verdict = strncasecmp(v, "yes", 3) == 0 ? 1 : strncasecmp(v, "no", 2) == 0 ? 0 : -1;
        strlcpy(s_attempt_heard, v, sizeof(s_attempt_heard));
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "judge (%s): target='%s' -> %s (%u ms)", s_attempt_lang == LANG_MS ? "BM" : "ZH", s_attempt_word,
             verdict == 1 ? "YES" : verdict == 0 ? "NO" : "UNCLEAR", (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
    s_attempt = verdict == 1 ? ATTEMPT_CORRECT : verdict == 0 ? ATTEMPT_WRONG : ATTEMPT_ERROR;
}

static void run_attempt(void)
{
    s_attempt_requested = false;
    run_attempt_judge(); /* all languages: audio judge (English is strict about rhymes; tested 16/17) */
}

/* Newest waiting photo first: the one the child just took matters most. */
static bool next_job(uint32_t *serial, bool *need_vision)
{
    const TickType_t now = xTaskGetTickCount();
    const int count = (int)photo_store_get_count();
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = count - 1; i >= 0 && !found; --i) {
        const uint32_t s = photo_store_get_serial((uint32_t)i);
        entry_t *e = find_locked(s, true);
        if (!e) {
            break;
        }
        const bool vision = e->result.state == AI_STATE_PENDING;
        const bool voice = !vision && !e->result.has_voice && !e->result.in_cloud;
        if ((vision || voice) && (e->retry_at == 0 || (int32_t)(now - e->retry_at) >= 0)) {
            *serial = s;
            *need_vision = vision;
            found = true;
        }
    }
    xSemaphoreGive(s_lock);
    return found;
}

static void note_failure(uint32_t serial)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    entry_t *e = find_locked(serial, false);
    if (e) {
        e->failures = e->failures < 8 ? e->failures + 1 : 8;
        uint32_t delay = RETRY_BASE_MS << (e->failures - 1);
        e->retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(delay > RETRY_MAX_MS ? RETRY_MAX_MS : delay);
    }
    xSemaphoreGive(s_lock);
}

static void worker_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (!s_wifi_up) {
            continue;
        }
        service_sos();
        if (s_attempt_requested) { /* the child is waiting: highest priority */
            run_attempt();
        }
        if (s_say_request) {
            run_say_request();
        }
        if (s_test_word_request) {
            run_test_word_request();
        }
        uint32_t serial = 0;
        bool vision = false;
        bool worked = false;
        while (s_wifi_up && next_job(&serial, &vision)) {
            if (s_attempt_requested) {
                run_attempt();
            }
            worked = true;
            const esp_err_t err = vision ? analyse(serial) : speak(serial);
            if (err == ESP_OK && vision) {
                if (speak(serial) != ESP_OK) { /* voice right away on the warm connection */
                    note_failure(serial);
                }
            } else if (err != ESP_OK) {
                ESP_LOGW(TAG, "photo %04u %s failed, will retry", (unsigned)serial, vision ? "vision" : "voice");
                note_failure(serial);
            }
            service_sos();
        }
        if (!worked && s_warm_requested) {
            s_warm_requested = false;
            openai_warm();
            fish_warm();
        }
    }
}

esp_err_t ai_worker_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_jpeg = heap_caps_malloc(MAX_JPEG, MALLOC_CAP_SPIRAM);
    s_resp = heap_caps_malloc(MAX_RESP, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(s_lock && s_jpeg && s_resp, ESP_ERR_NO_MEM, TAG, "alloc failed");

    const uint32_t count = photo_store_get_count();
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t serial = photo_store_get_serial(i);
        entry_t *e = find_locked(serial, true);
        if (e) {
            read_result_json(serial, &e->result, NULL, 0);
        }
    }
    ESP_LOGI(TAG, "%u photos known", (unsigned)count);

    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(worker_task, "ai_worker", 12288, NULL, 4, &s_task, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "worker task failed");
    const esp_err_t err = wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi not started: %s", esp_err_to_name(err));
    }
    return ESP_OK;
}
