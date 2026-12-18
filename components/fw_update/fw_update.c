#include "fw_update.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SITE "https://sunnylinisme.github.io/bluenest-esp32/"
#define MANIFEST_URL SITE "manifest.json"
#define FIRST_CHECK_MS (90 * 1000)
#define CHECK_EVERY_MS (6 * 3600 * 1000)
#define RETRY_MS (15 * 60 * 1000)
#define MANIFEST_MAX 2048

static const char *TAG = "fw_update";
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static fw_update_changed_cb_t s_on_change;
static fw_update_state_t s_state;
static char s_app_url[160];
static volatile bool s_install_requested;

static void notify(void) { if (s_on_change) s_on_change(); }

/* Compare dotted versions numerically: "0.7.10" > "0.7.9". */
static int version_cmp(const char *a, const char *b)
{
    while (*a || *b) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') ++a; else if (*a) break;
        if (*b == '.') ++b; else if (*b) break;
    }
    return 0;
}

static esp_err_t fetch_manifest(char *version, size_t vsize, char *url, size_t usize)
{
    esp_http_client_config_t cfg = {.url = MANIFEST_URL, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .timeout_ms = 15000, .buffer_size = 1024};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;
    char *body = calloc(1, MANIFEST_MAX);
    esp_err_t err = body ? esp_http_client_open(client, 0) : ESP_ERR_NO_MEM;
    int len = 0;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        int n;
        while ((n = esp_http_client_read(client, body + len, MANIFEST_MAX - 1 - len)) > 0) len += n;
        if (status != 200 || len <= 0) err = ESP_FAIL;
    }
    esp_http_client_cleanup(client);
    if (err != ESP_OK) { free(body); return err; }
    cJSON *root = cJSON_Parse(body);
    free(body);
    err = ESP_FAIL;
    const cJSON *ver = cJSON_GetObjectItem(root, "version");
    const cJSON *builds = cJSON_GetObjectItem(root, "builds");
    const cJSON *parts = cJSON_GetObjectItem(cJSON_GetArrayItem(builds, 0), "parts");
    const cJSON *part;
    cJSON_ArrayForEach(part, parts) {
        const cJSON *path = cJSON_GetObjectItem(part, "path");
        if (cJSON_IsString(path) && strstr(path->valuestring, ".app.bin") && cJSON_IsString(ver) &&
            strlen(SITE) + strlen(path->valuestring) < usize) {
            strlcpy(version, ver->valuestring, vsize);
            snprintf(url, usize, "%s%s", SITE, path->valuestring);
            err = ESP_OK;
            break;
        }
    }
    cJSON_Delete(root);
    return err;
}

static void install(void)
{
    char url[sizeof(s_app_url)];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(url, s_app_url, sizeof(url));
    s_state.in_progress = true; s_state.percent = 0;
    xSemaphoreGive(s_lock);
    notify();
    ESP_LOGW(TAG, "installing %s", url);
    esp_http_client_config_t http = {.url = url, .crt_bundle_attach = esp_crt_bundle_attach,
                                     .timeout_ms = 20000, .keep_alive_enable = true};
    esp_https_ota_config_t cfg = {.http_config = &http};
    esp_https_ota_handle_t ota = NULL;
    esp_err_t err = esp_https_ota_begin(&cfg, &ota);
    int last = -1;
    while (err == ESP_OK) {
        err = esp_https_ota_perform(ota);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        err = ESP_OK;
        int total = esp_https_ota_get_image_size(ota), done = esp_https_ota_get_image_len_read(ota);
        int pct = total > 0 ? done * 100 / total : -1;
        if (pct / 10 != last / 10) {
            last = pct;
            xSemaphoreTake(s_lock, portMAX_DELAY); s_state.percent = pct; xSemaphoreGive(s_lock);
            notify();
        }
    }
    if (err == ESP_OK && esp_https_ota_is_complete_data_received(ota)) {
        err = esp_https_ota_finish(ota);   /* verifies the image and selects it for boot */
        ota = NULL;
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "update installed; restarting");
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_restart();
        }
    }
    if (ota) esp_https_ota_abort(ota);
    ESP_LOGE(TAG, "update failed: %s", esp_err_to_name(err));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.in_progress = false; s_state.percent = -1;
    xSemaphoreGive(s_lock);
    notify();
}

static void task(void *arg)
{
    (void)arg;
    TickType_t wait = pdMS_TO_TICKS(FIRST_CHECK_MS);
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, wait);
        if (s_install_requested) {
            s_install_requested = false;
            install();
            wait = 0;   /* recheck after a failed install */
            continue;
        }
        char version[32] = {0}, url[sizeof(s_app_url)] = {0};
        esp_err_t err = fetch_manifest(version, sizeof(version), url, sizeof(url));
        if (err == ESP_OK) {
            bool changed;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            changed = strcmp(s_state.latest, version) != 0;
            strlcpy(s_state.latest, version, sizeof(s_state.latest));
            strlcpy(s_app_url, url, sizeof(s_app_url));
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "latest release %s (running %s)", version, s_state.installed);
            if (changed) notify();
            wait = pdMS_TO_TICKS(CHECK_EVERY_MS);
        } else {
            ESP_LOGW(TAG, "release check failed: %s", esp_err_to_name(err));
            wait = pdMS_TO_TICKS(RETRY_MS);
        }
    }
}

esp_err_t fw_update_start(fw_update_changed_cb_t on_change)
{
    if (s_task) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    s_on_change = on_change;
    strlcpy(s_state.installed, esp_app_get_description()->version, sizeof(s_state.installed));
    s_state.percent = -1;
    return xTaskCreate(task, "fw_update", 6144, NULL, 3, &s_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void fw_update_get(fw_update_state_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); out->percent = -1;
        strlcpy(out->installed, esp_app_get_description()->version, sizeof(out->installed)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY); *out = s_state; xSemaphoreGive(s_lock);
}

esp_err_t fw_update_install(void)
{
    fw_update_state_t st;
    fw_update_get(&st);
    if (!s_task || st.in_progress || !st.latest[0] || !s_app_url[0]) return ESP_ERR_INVALID_STATE;
    if (version_cmp(st.latest, st.installed) <= 0) return ESP_ERR_INVALID_STATE;
    s_install_requested = true;
    xTaskNotifyGive(s_task);
    return ESP_OK;
}
