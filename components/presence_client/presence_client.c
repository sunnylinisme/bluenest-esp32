#include "presence_client.h"
#include "presence_server.h"
#include "platform_identity.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"
#include "esp_gatt_common_api.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "PRESENCE";
static SemaphoreHandle_t s_mutex;
static QueueHandle_t s_events;
static presence_core_t s_core;
static bool s_initialized, s_advertising, s_adv_pending, s_adv_configured;
static uint8_t s_adv_ready;
static uint64_t s_enroll_until, s_adv_retry_at;
static int s_bonds, s_boot_bonds, s_auth_error;
static esp_err_t s_store_error;
static esp_gatt_if_t s_name_gatt_if = ESP_GATT_IF_NONE;
static uint32_t s_overflows;
static uint8_t s_forget_requested;
static bool s_removal_sent;
static uint64_t s_forget_retry_at;
static esp_err_t s_forget_error;
static presence_client_boot_held_callback_t s_button_callback;
static void *s_button_context;

typedef enum { LINK_UP, LINK_DOWN, AUTH, ADV_DATA, ADV_START, ADV_STOP, SECURITY, FORGET_REQUEST, BOND_REMOVED,
               NAME_REG, NAME_CONNECT, NAME_DISCONNECT, NAME_OPEN, NAME_MTU, NAME_READ } event_kind_t;
typedef struct {
    event_kind_t kind;
    uint8_t address[6];
    uint16_t conn_id;
    int status;
    bool success;
    uint16_t length;
    uint8_t name[PRESENCE_NAME_BYTES + 4];
} presence_event_t;
typedef struct { bool used; uint16_t conn_id; uint8_t address[6]; uint64_t expires; } pending_link_t;
static pending_link_t s_links[PRESENCE_MAX_PHONES];
typedef enum { NAME_WAIT_AUTH, NAME_OPENING, NAME_WAIT_MTU, NAME_READING, NAME_DONE } name_stage_t;
typedef struct {
    bool used;
    uint8_t address[6];
    esp_ble_addr_type_t address_type;
    uint16_t conn_id;
    name_stage_t stage;
    uint64_t deadline;
} name_probe_t;
static name_probe_t s_name_probes[PRESENCE_MAX_PHONES];

static uint64_t now_ms(void) { return (uint64_t)(esp_timer_get_time() / 1000); }
static void lock(void) { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mutex); }

static esp_err_t save_config(void)
{
    nvs_handle_t handle;
    esp_err_t error = nvs_open("presence", NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_blob(handle, "phones_v2", &s_core.config, sizeof(s_core.config));
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    s_store_error = error;
    return error;
}

static int count_phones(void)
{
    int count = 0;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) count += s_core.config.phones[i].used;
    return count;
}

static bool allowed_peer(const uint8_t address[6])
{
    if (s_core.config.forget_pending && !memcmp(s_core.config.forget_address, address, 6)) return false;
    for (unsigned i = 0; i < s_core.config.retired_count; ++i)
        if (!memcmp(s_core.config.retired[i], address, 6)) return false;
    return presence_core_find(&s_core, address) >= 0 ||
           (now_ms() < s_enroll_until && count_phones() < PRESENCE_PHONE_LIMIT);
}

static void post_event(presence_event_t event)
{
    if (s_events && xQueueSend(s_events, &event, 0) != pdTRUE) {
        __atomic_add_fetch(&s_overflows, 1, __ATOMIC_RELAXED);
        if (event.kind == LINK_UP || event.kind == AUTH) (void)esp_ble_gap_disconnect(event.address);
    }
}

static void link_event(bool connected, uint16_t conn_id, const uint8_t address[6])
{
    presence_event_t event = {.kind = connected ? LINK_UP : LINK_DOWN, .conn_id = conn_id};
    memcpy(event.address, address, 6);
    post_event(event);
}

static void gap_event(esp_gap_ble_cb_event_t type, esp_ble_gap_cb_param_t *p)
{
    presence_event_t event = {0};
    switch (type) {
    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
        event.kind = ADV_DATA; event.status = 1; event.success = p->adv_data_cmpl.status == ESP_BT_STATUS_SUCCESS; break;
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        event.kind = ADV_DATA; event.status = 1; event.success = p->adv_data_raw_cmpl.status == ESP_BT_STATUS_SUCCESS; break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT:
        event.kind = ADV_DATA; event.status = 2; event.success = p->scan_rsp_data_cmpl.status == ESP_BT_STATUS_SUCCESS; break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        event.kind = ADV_START; event.success = p->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS; break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        event.kind = ADV_STOP; break;
    case ESP_GAP_BLE_SEC_REQ_EVT:
        event.kind = SECURITY; memcpy(event.address, p->ble_security.ble_req.bd_addr, 6); break;
    case ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT:
        event.kind = BOND_REMOVED; event.success = p->remove_bond_dev_cmpl.status == ESP_BT_STATUS_SUCCESS;
        event.status = p->remove_bond_dev_cmpl.status;
        memcpy(event.address, p->remove_bond_dev_cmpl.bd_addr, 6); break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        event.kind = AUTH; event.success = p->ble_security.auth_cmpl.success;
        event.status = p->ble_security.auth_cmpl.fail_reason;
        memcpy(event.address, p->ble_security.auth_cmpl.bd_addr, 6); break;
    default: return;
    }
    post_event(event);
}

/* Only GAP Device Name (0x2A00) is read. No ANCS discovery or subscriptions. */
static void name_gatt_event(esp_gattc_cb_event_t type, esp_gatt_if_t interface,
                            esp_ble_gattc_cb_param_t *p)
{
    presence_event_t event = {0};
    switch (type) {
    case ESP_GATTC_REG_EVT:
        event.kind = NAME_REG; event.conn_id = interface; event.success = p->reg.status == ESP_GATT_OK; break;
    case ESP_GATTC_CONNECT_EVT:
        event.kind = NAME_CONNECT; event.conn_id = p->connect.conn_id;
        event.status = p->connect.ble_addr_type; memcpy(event.address, p->connect.remote_bda, 6); break;
    case ESP_GATTC_DISCONNECT_EVT:
        event.kind = NAME_DISCONNECT; event.conn_id = p->disconnect.conn_id;
        memcpy(event.address, p->disconnect.remote_bda, 6); break;
    case ESP_GATTC_OPEN_EVT:
        event.kind = NAME_OPEN; event.conn_id = p->open.conn_id; event.status = p->open.status;
        memcpy(event.address, p->open.remote_bda, 6); break;
    case ESP_GATTC_CFG_MTU_EVT:
        event.kind = NAME_MTU; event.conn_id = p->cfg_mtu.conn_id; event.status = p->cfg_mtu.status; break;
    case ESP_GATTC_READ_CHAR_EVT:
        event.kind = NAME_READ; event.conn_id = p->read.conn_id; event.status = p->read.status;
        event.length = p->read.value_len < sizeof(event.name) ? p->read.value_len : sizeof(event.name);
        if (event.length && p->read.value) memcpy(event.name, p->read.value, event.length);
        else event.length = 0;
        break;
    default: return;
    }
    post_event(event);
}

static void read_peer_name(name_probe_t *probe)
{
    esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_16, .uuid.uuid16 = 0x2a00};
    probe->stage = NAME_READING;
    if (esp_ble_gattc_read_by_type(s_name_gatt_if, probe->conn_id, 1, 0xffff,
                                  &uuid, ESP_GATT_AUTH_REQ_NONE) != ESP_OK) {
        probe->stage = NAME_DONE;
        ESP_LOGW(TAG, "device name request unavailable; kept saved name");
    }
}

static void process_name_event(const presence_event_t *e)
{
    if (e->kind == NAME_REG) {
        if (e->success) s_name_gatt_if = e->conn_id;
        return;
    }
    name_probe_t *probe = NULL;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        name_probe_t *candidate = &s_name_probes[i];
        if (!candidate->used) continue;
        bool by_address = e->kind == NAME_CONNECT || e->kind == NAME_OPEN || e->kind == NAME_DISCONNECT;
        if (by_address ? !memcmp(candidate->address, e->address, 6) : candidate->conn_id == e->conn_id) {
            probe = candidate; break;
        }
    }
    if (e->kind == NAME_CONNECT) {
        if (probe) return;
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (s_name_probes[i].used) continue;
            probe = &s_name_probes[i];
            *probe = (name_probe_t){.used = true, .conn_id = e->conn_id,
                .address_type = e->status, .stage = NAME_WAIT_AUTH};
            memcpy(probe->address, e->address, 6);
            break;
        }
        return;
    }
    if (!probe) return;
    if (e->kind == NAME_DISCONNECT) {
        if (probe->conn_id == e->conn_id) memset(probe, 0, sizeof(*probe));
    } else if (e->kind == NAME_OPEN && probe->stage == NAME_OPENING) {
        if (e->status != ESP_GATT_OK) { probe->stage = NAME_DONE; return; }
        probe->conn_id = e->conn_id;
        probe->stage = NAME_WAIT_MTU;
        if (esp_ble_gattc_send_mtu_req(s_name_gatt_if, probe->conn_id) != ESP_OK) read_peer_name(probe);
    } else if (e->kind == NAME_MTU && probe->stage == NAME_WAIT_MTU) {
        read_peer_name(probe);
    } else if (e->kind == NAME_READ && probe->stage == NAME_READING) {
        probe->stage = NAME_DONE;
        int slot = presence_core_find(&s_core, probe->address);
        if (slot < 0 || !s_core.links[slot].connected) return;
        presence_core_t before = s_core;
        if (e->status == ESP_GATT_OK && presence_core_apply_peer_name(&s_core, slot, e->name,
                e->length, (s_core.config.custom_names & (1U << slot)) != 0)) {
            if (before.revision != s_core.revision && save_config() != ESP_OK) s_core = before;
            else ESP_LOGI(TAG, "phone slot=%d device name read successfully", slot + 1);
        } else ESP_LOGW(TAG, "phone slot=%d device name unavailable status=%d; kept saved name", slot + 1, e->status);
    }
}

static void tick_name_probes(uint64_t now)
{
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        name_probe_t *probe = &s_name_probes[i];
        if (!probe->used || probe->stage == NAME_DONE) continue;
        int slot = presence_core_find(&s_core, probe->address);
        if (slot < 0 || !s_core.links[slot].connected) continue;
        if (s_core.config.custom_names & (1U << slot)) { probe->stage = NAME_DONE; continue; }
        if (probe->deadline && now >= probe->deadline) {
            probe->stage = NAME_DONE;
            ESP_LOGW(TAG, "phone slot=%d name lookup timed out; presence unaffected", slot + 1);
            continue;
        }
        if (probe->stage != NAME_WAIT_AUTH || s_name_gatt_if == ESP_GATT_IF_NONE) continue;
        esp_ble_gatt_creat_conn_params_t connection = {0};
        memcpy(connection.remote_bda, probe->address, 6);
        connection.remote_addr_type = probe->address_type;
        connection.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
        connection.is_direct = true;
        probe->stage = NAME_OPENING;
        probe->deadline = now + 15000;
        if (esp_ble_gattc_enh_open(s_name_gatt_if, &connection) != ESP_OK) probe->stage = NAME_DONE;
    }
}

static void import_bonds(void)
{
    int count = esp_ble_get_bond_device_num();
    if (count < 0 || count > 15) { s_store_error = ESP_FAIL; return; }
    s_bonds = count;
    if (!count) return;
    esp_ble_bond_dev_t *bonds = calloc((size_t)count, sizeof(*bonds));
    if (!bonds) { s_store_error = ESP_ERR_NO_MEM; return; }
    if (esp_ble_get_bond_device_list(&count, bonds) != ESP_OK) { free(bonds); s_store_error = ESP_FAIL; return; }
    bool changed = false;
    for (int i = 0; i < count; ++i) {
        if (presence_core_find(&s_core, bonds[i].bd_addr) >= 0) continue;
        if (presence_core_add(&s_core, bonds[i].bd_addr, now_ms()) >= 0) changed = true;
    }
    if (changed) (void)save_config();
    memset(bonds, 0, (size_t)count * sizeof(*bonds));
    free(bonds);
}

static bool bond_exists(const uint8_t address[6], bool *exists)
{
    int count = esp_ble_get_bond_device_num();
    if (count < 0 || count > 15) return false;
    *exists = false;
    if (!count) return true;
    esp_ble_bond_dev_t *bonds = calloc((size_t)count, sizeof(*bonds));
    if (!bonds) return false;
    esp_err_t error = esp_ble_get_bond_device_list(&count, bonds);
    if (error == ESP_OK) for (int i = 0; i < count; ++i)
        *exists |= !memcmp(bonds[i].bd_addr, address, 6);
    memset(bonds, 0, (size_t)count * sizeof(*bonds)); free(bonds);
    return error == ESP_OK;
}

static void finish_forget(void)
{
    presence_core_t before = s_core;
    if (!presence_core_finish_forget(&s_core)) { s_forget_error = ESP_ERR_INVALID_STATE; return; }
    s_forget_error = save_config();
    if (s_forget_error != ESP_OK) { s_core = before; ++s_core.revision; }
    else {
        s_bonds = esp_ble_get_bond_device_num();
        ESP_LOGI(TAG, "requested phone unpaired; other phones preserved");
    }
    s_removal_sent = false;
    s_forget_retry_at = now_ms() + 5000;
}

static void tick_forget(uint64_t now)
{
    if (now < s_forget_retry_at) return;
    if (!s_core.config.forget_pending) {
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (!(s_forget_requested & (1U << i))) continue;
            if (!s_core.config.phones[i].used) { s_forget_requested &= ~(1U << i); continue; }
            presence_core_t before = s_core;
            if (!presence_core_begin_forget(&s_core, s_core.config.phones[i].address)) return;
            s_forget_error = save_config();
            if (s_forget_error != ESP_OK) { s_core = before; s_forget_retry_at = now + 5000; return; }
            s_forget_requested &= ~(1U << i);
            break;
        }
    }
    if (!s_core.config.forget_pending) return;
    /* A persisted intent is recovered after power loss; keys are never cleared en masse. */
    bool exists;
    if (!bond_exists(s_core.config.forget_address, &exists)) { s_forget_retry_at = now + 5000; return; }
    if (!exists) { finish_forget(); return; }
    (void)esp_ble_gap_disconnect(s_core.config.forget_address);
    s_forget_error = esp_ble_remove_bond_device(s_core.config.forget_address);
    s_removal_sent = s_forget_error == ESP_OK;
    s_forget_retry_at = now + (s_removal_sent ? 10000 : 5000);
}

static void process_event(const presence_event_t *e)
{
    if (e->kind >= NAME_REG) { process_name_event(e); return; }
    switch (e->kind) {
    case FORGET_REQUEST: {
        if (s_core.config.forget_pending && !memcmp(s_core.config.forget_address, e->address, 6)) break;
        int slot = presence_core_find(&s_core, e->address);
        if (slot >= 0 && !(s_forget_requested & (1U << slot))) {
            s_forget_requested |= 1U << slot;
            ++s_core.revision;
        }
        break;
    }
    case BOND_REMOVED:
        if (s_core.config.forget_pending && !memcmp(e->address, s_core.config.forget_address, 6)) {
            if (e->success) finish_forget();
            else { s_removal_sent = false; s_forget_error = ESP_FAIL; s_forget_retry_at = now_ms() + 5000; ++s_core.revision; }
        }
        break;
    case ADV_DATA:
        if (e->success) s_adv_ready |= e->status;
        break;
    case ADV_START:
        s_adv_pending = false; s_advertising = e->success; break;
    case ADV_STOP:
        s_advertising = false; s_adv_pending = false; break;
    case SECURITY: {
        bool allowed = allowed_peer(e->address);
        (void)esp_ble_gap_security_rsp((uint8_t *)e->address, allowed);
        if (!allowed) (void)esp_ble_gap_disconnect((uint8_t *)e->address);
        break;
    }
    case LINK_UP:
        s_advertising = false; s_adv_pending = false;
        if (!allowed_peer(e->address)) { (void)esp_ble_gap_disconnect((uint8_t *)e->address); break; }
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (s_links[i].used && s_links[i].conn_id != e->conn_id) continue;
            if (s_links[i].used && !memcmp(s_links[i].address, e->address, 6)) return;
            if (s_links[i].used)
                (void)presence_core_disconnect(&s_core, s_links[i].address, s_links[i].conn_id, now_ms());
            s_links[i] = (pending_link_t){.used = true, .conn_id = e->conn_id, .expires = now_ms() + 30000};
            memcpy(s_links[i].address, e->address, 6);
            ESP_LOGI(TAG, "BLE link opened conn=%u", e->conn_id);
            return;
        }
        (void)esp_ble_gap_disconnect((uint8_t *)e->address);
        break;
    case LINK_DOWN:
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (s_links[i].used && s_links[i].conn_id == e->conn_id && !memcmp(s_links[i].address, e->address, 6))
                s_links[i].used = false;
        }
        (void)presence_core_disconnect(&s_core, e->address, e->conn_id, now_ms());
        ESP_LOGI(TAG, "BLE link closed conn=%u", e->conn_id);
        break;
    case AUTH:
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (!s_links[i].used || memcmp(s_links[i].address, e->address, 6)) continue;
            if (!e->success || !allowed_peer(e->address)) {
                s_auth_error = e->status;
                (void)esp_ble_gap_disconnect((uint8_t *)e->address);
                break;
            }
            int slot = presence_core_find(&s_core, e->address);
            if (slot < 0) {
                presence_core_t before = s_core;
                slot = presence_core_add(&s_core, e->address, now_ms());
                if (slot < 0 || save_config() != ESP_OK) {
                    s_core = before;
                    (void)esp_ble_gap_disconnect((uint8_t *)e->address);
                    break;
                }
                s_enroll_until = 0;
            }
            (void)presence_core_connect(&s_core, e->address, s_links[i].conn_id);
            presence_server_invalidate_cache(e->address);
            s_links[i].expires = 0;
            s_auth_error = 0;
            s_bonds = esp_ble_get_bond_device_num();
            esp_ble_conn_update_params_t params = {.min_int = 48, .max_int = 72, .latency = 0, .timeout = 600};
            memcpy(params.bda, e->address, 6);
            (void)esp_ble_gap_update_conn_params(&params);
            ESP_LOGI(TAG, "phone slot=%d authenticated; presence=home", slot + 1);
            break;
        }
        break;
    default: break;
    }
}

static void presence_task(void *argument)
{
    (void)argument;
    uint64_t pressed_at = 0;
    bool fired = false;
    uint32_t seen_overflows = 0;
    for (;;) {
        presence_event_t event;
        bool have_event = xQueueReceive(s_events, &event, pdMS_TO_TICKS(50)) == pdTRUE;
        lock();
        if (have_event) process_event(&event);
        uint64_t now = now_ms();
        uint32_t overflows = __atomic_load_n(&s_overflows, __ATOMIC_RELAXED);
        if (overflows != seen_overflows) {
            seen_overflows = overflows;
            for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
                if (!s_links[i].used) continue;
                (void)presence_core_disconnect(&s_core, s_links[i].address, s_links[i].conn_id, now);
                (void)esp_ble_gap_disconnect(s_links[i].address);
            }
            ESP_LOGE(TAG, "BLE event overflow; reconnecting links to avoid stale home state");
        }
        presence_core_tick(&s_core, now);
        tick_forget(now);
        tick_name_probes(now);
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (s_links[i].used && s_links[i].expires && now >= s_links[i].expires) {
                (void)esp_ble_gap_disconnect(s_links[i].address);
                s_links[i].expires = now + 30000;
            }
        }
        if (!s_adv_configured && presence_server_is_ready()) {
            /* Original HID-only advertisement: no ANCS solicitation or subscription. */
            static uint8_t hid_uuid[] = {0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0,0x12,0x18,0,0};
            esp_ble_adv_data_t data = {.set_scan_rsp = false, .include_name = false,
                .include_txpower = false, .service_uuid_len = sizeof(hid_uuid), .p_service_uuid = hid_uuid,
                .flag = ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT};
            esp_ble_adv_data_t scan = {.set_scan_rsp = true, .include_name = true, .include_txpower = true};
            if (esp_ble_gap_config_adv_data(&data) == ESP_OK && esp_ble_gap_config_adv_data(&scan) == ESP_OK)
                s_adv_configured = true;
        }
        int connected = 0;
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) connected += s_links[i].used;
        bool want_adv = connected < PRESENCE_PHONE_LIMIT && (count_phones() > 0 || now < s_enroll_until);
        if (want_adv && !s_advertising && !s_adv_pending && s_adv_ready == 3 && now >= s_adv_retry_at) {
            esp_ble_adv_params_t params = {.adv_int_min = 160, .adv_int_max = 240,
                .adv_type = ADV_TYPE_IND, .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
                .channel_map = ADV_CHNL_ALL, .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY};
            s_adv_retry_at = now + 1000;
            if (esp_ble_gap_start_advertising(&params) == ESP_OK) s_adv_pending = true;
        } else if (!want_adv && s_advertising && !s_adv_pending) {
            if (esp_ble_gap_stop_advertising() == ESP_OK) s_adv_pending = true;
        }
        bool pressed = gpio_get_level(CONFIG_PRESENCE_SETUP_GPIO) == 0;
        presence_client_boot_held_callback_t callback = NULL;
        void *context = NULL;
        if (pressed) {
            if (!pressed_at) pressed_at = now;
            if (!fired && now - pressed_at >= 3000) {
                fired = true; callback = s_button_callback; context = s_button_context;
            }
        } else { pressed_at = 0; fired = false; }
        unlock();
        if (callback) callback(context);
    }
}

static esp_err_t configure_security(void)
{
    esp_ble_auth_req_t auth = ESP_LE_AUTH_REQ_SC_MITM_BOND;
    esp_ble_io_cap_t io = ESP_IO_CAP_OUT;
    uint8_t size = 16, keys = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t only = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE, oob = ESP_BLE_OOB_DISABLE;
    uint32_t pin = 123456;
    esp_err_t err;
#define SET_SECURITY(kind, value) do { err = esp_ble_gap_set_security_param(kind, &(value), sizeof(value)); if (err != ESP_OK) return err; } while (0)
    SET_SECURITY(ESP_BLE_SM_SET_STATIC_PASSKEY, pin);
    SET_SECURITY(ESP_BLE_SM_AUTHEN_REQ_MODE, auth);
    SET_SECURITY(ESP_BLE_SM_IOCAP_MODE, io);
    SET_SECURITY(ESP_BLE_SM_MAX_KEY_SIZE, size);
    SET_SECURITY(ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH, only);
    SET_SECURITY(ESP_BLE_SM_OOB_SUPPORT, oob);
    SET_SECURITY(ESP_BLE_SM_SET_INIT_KEY, keys);
    SET_SECURITY(ESP_BLE_SM_SET_RSP_KEY, keys);
#undef SET_SECURITY
    return ESP_OK;
}

esp_err_t presence_client_init(void)
{
    if (s_initialized) return ESP_OK;
    s_mutex = xSemaphoreCreateMutex();
    s_events = xQueueCreate(32, sizeof(presence_event_t));
    if (!s_mutex || !s_events) return ESP_ERR_NO_MEM;
    presence_config_t config = {0};
    nvs_handle_t handle;
    esp_err_t err = nvs_open("presence", NVS_READONLY, &handle);
    bool migrated = false;
    if (err == ESP_OK) {
        uint8_t raw[sizeof(config)] = {0};
        size_t size = sizeof(raw);
        err = nvs_get_blob(handle, "phones_v2", raw, &size);
        uint8_t legacy_custom = 0;
        esp_err_t custom_error = ESP_ERR_NVS_NOT_FOUND;
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            size = sizeof(raw);
            err = nvs_get_blob(handle, "phones_v1", raw, &size);
            custom_error = nvs_get_u8(handle, "custom_names", &legacy_custom);
            migrated = err == ESP_OK;
        }
        nvs_close(handle);
        if (err != ESP_ERR_NVS_NOT_FOUND &&
            (err != ESP_OK || (migrated && custom_error != ESP_OK && custom_error != ESP_ERR_NVS_NOT_FOUND) ||
             !presence_config_decode(raw, size, legacy_custom, custom_error == ESP_OK, &config)))
            return ESP_ERR_INVALID_STATE;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    presence_core_init(&s_core, config.schema ? &config : NULL, now_ms());
    if (migrated && save_config() != ESP_OK) return s_store_error;
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));
    esp_bt_controller_config_t controller = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&controller));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    esp_bluedroid_config_t bluedroid = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    import_bonds();
    s_boot_bonds = s_bonds;
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_event));
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(name_gatt_event));
    ESP_ERROR_CHECK(esp_ble_gattc_app_register(0x51));
    ESP_ERROR_CHECK(esp_ble_gatt_set_local_mtu(100));
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    char name[32];
    snprintf(name, sizeof(name), "IOS-ANCS-" ANCS_DEVICE_FAMILY "-%02X%02X", mac[4], mac[5]);
    ESP_ERROR_CHECK(esp_ble_gap_set_device_name(name));
    ESP_ERROR_CHECK(configure_security());
    (void)esp_ble_gap_config_local_privacy(true);
    presence_server_set_link_callback(link_event);
    ESP_ERROR_CHECK(presence_server_init());
    gpio_config_t button = {.pin_bit_mask = 1ULL << CONFIG_PRESENCE_SETUP_GPIO,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE};
    ESP_ERROR_CHECK(gpio_config(&button));
    s_initialized = true;
    if (xTaskCreate(presence_task, "presence_ble", 6144, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "presence-only initialized; imported bonds=%d max_phones=%d", s_bonds, PRESENCE_PHONE_LIMIT);
    return ESP_OK;
}

void presence_client_snapshot(presence_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mutex) return;
    lock();
    out->core = s_core;
    out->initialized = s_initialized;
    out->advertising = s_advertising;
    uint64_t now = now_ms();
    out->enrollment_remaining_seconds = s_enroll_until > now ? (uint32_t)((s_enroll_until - now + 999) / 1000) : 0;
    out->event_overflows = __atomic_load_n(&s_overflows, __ATOMIC_RELAXED);
    out->last_auth_error = s_auth_error;
    out->bond_count = s_bonds;
    out->store_error = s_store_error;
    out->forget_requested = s_forget_requested;
    out->forget_error = s_forget_error;
    unlock();
}

esp_err_t presence_client_rename(const char *id, const char *name)
{
    if (!s_initialized || !id) return ESP_ERR_INVALID_STATE;
    lock();
    presence_core_t before = s_core;
    uint8_t before_custom = s_core.config.custom_names;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        char candidate[13]; presence_phone_id(s_core.config.phones[i].address, candidate);
        if (!s_core.config.phones[i].used || strcmp(id, candidate)) continue;
        if (presence_core_rename(&s_core, i, name)) {
            s_core.config.custom_names |= 1U << i;
            err = save_config();
        } else err = ESP_ERR_INVALID_ARG;
        break;
    }
    if (err != ESP_OK) { s_core = before; s_core.config.custom_names = before_custom; }
    unlock(); return err;
}

esp_err_t presence_client_set_away_delay(uint32_t seconds)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    lock();
    if (seconds == s_core.config.away_delay_seconds) { unlock(); return ESP_OK; }
    presence_core_t before = s_core;
    esp_err_t err = presence_core_set_delay(&s_core, seconds, now_ms()) ? save_config() : ESP_ERR_INVALID_ARG;
    if (err != ESP_OK) s_core = before;
    unlock(); return err;
}

esp_err_t presence_client_register_boot_held_callback(presence_client_boot_held_callback_t callback, void *context)
{ lock(); s_button_callback = callback; s_button_context = context; unlock(); return ESP_OK; }
esp_err_t presence_client_request_enroll(void)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    lock();
    esp_err_t err = count_phones() < PRESENCE_PHONE_LIMIT ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) s_enroll_until = now_ms() + 120000;
    unlock(); return err;
}

uint32_t presence_client_ble_passkey(void) { return 123456; }
presence_client_status_t presence_client_get_status(void)
{
    presence_snapshot_t snapshot; presence_client_snapshot(&snapshot);
    bool connected = false;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) connected |= snapshot.core.links[i].connected;
    return (presence_client_status_t){.has_bond = snapshot.bond_count > 0,
        .connected = connected, .session_authenticated = connected, .link_encrypted = connected,
        .bond_count = snapshot.bond_count, .bond_store_known = snapshot.initialized,
        .bond_store_error = snapshot.store_error, .boot_bond_count = s_boot_bonds,
        .enroll_active = snapshot.enrollment_remaining_seconds > 0,
        .enrollment_remaining_seconds = snapshot.enrollment_remaining_seconds,
        .auth_error = snapshot.last_auth_error, .generation = snapshot.core.revision,
        .advertising = snapshot.advertising};
}



bool presence_client_enroll_active(void) { return presence_client_get_status().enroll_active; }


int presence_client_bond_count(void) { return presence_client_get_status().bond_count; }
bool presence_client_has_bond(void) { return presence_client_bond_count() > 0; }
bool presence_client_is_connected(void) { return presence_client_get_status().connected; }

esp_err_t presence_client_forget(const char *id)
{
    if (!s_initialized || !id) return ESP_ERR_INVALID_STATE;
    presence_event_t event = {.kind = FORGET_REQUEST};
    bool found = false;
    lock();
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        char candidate[13]; presence_phone_id(s_core.config.phones[i].address, candidate);
        if (s_core.config.phones[i].used && !strcmp(candidate, id)) {
            memcpy(event.address, s_core.config.phones[i].address, 6); found = true; break;
        }
    }
    unlock();
    if (!found) return ESP_ERR_NOT_FOUND;
    return xQueueSend(s_events, &event, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t presence_client_ack_retired(const uint8_t address[6])
{
    lock(); presence_core_t before = s_core;
    esp_err_t error = presence_core_ack_retired(&s_core, address) ? save_config() : ESP_ERR_NOT_FOUND;
    if (error != ESP_OK) s_core = before;
    unlock(); return error;
}
