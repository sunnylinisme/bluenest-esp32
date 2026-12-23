/* BLE presence on NimBLE.
 *
 * Phones bond with BlueNest as a HID accessory; iOS then reconnects on its own
 * whenever it is in range. A phone is home while its encrypted link is up.
 *
 * Bond keys are owned by this module: NimBLE never deletes a bond because an
 * encryption attempt failed or timed out (Bluedroid did, which silently broke
 * phones that left range mid-reconnect). Bonds are deleted only by an explicit
 * unpair, or by a repeat pairing the user started inside the enrollment window.
 */
#include "presence_client.h"
#include "presence_server.h"
#include "platform_identity.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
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

void ble_store_config_init(void);

#define PASSKEY 123456
#define FAST_ADV_MS 30000
#define MAX_BONDS 8
#define STACK_MARKER 2   /* presence/stack: 2 = NimBLE bond store */

static const char *TAG = "PRESENCE";
static SemaphoreHandle_t s_mutex;
static QueueHandle_t s_events;
static presence_core_t s_core;
static bool s_initialized, s_synced, s_advertising, s_adv_configured;
static uint8_t s_own_addr_type;
static uint64_t s_enroll_until, s_adv_retry_at, s_fast_adv_until;
static int s_bonds, s_boot_bonds, s_auth_error;
static esp_err_t s_store_error;
static uint32_t s_overflows;
static uint8_t s_forget_requested;
static uint64_t s_forget_retry_at;
static esp_err_t s_forget_error;
static presence_client_boot_held_callback_t s_button_callback;
static void *s_button_context;
static presence_client_boot_held_callback_t s_press_callback;
static void *s_press_context;

typedef enum { EV_SYNC, EV_CONNECT, EV_DISCONNECT, EV_ENC, EV_ADV_DONE, EV_FORGET, EV_NAME } event_kind_t;
typedef struct {
    event_kind_t kind;
    uint16_t conn;
    int status;
    uint8_t address[6];        /* identity address, display (big-endian) order */
    uint16_t length;
    uint8_t name[PRESENCE_NAME_BYTES + 4];
} presence_event_t;

/* One entry per live link, from connect until disconnect. */
typedef struct { bool used, secured, name_done; uint16_t conn; uint8_t address[6]; uint64_t expires, sec_at; int8_t rssi; } link_t;
static link_t s_links[PRESENCE_MAX_PHONES];

static uint64_t now_ms(void) { return (uint64_t)(esp_timer_get_time() / 1000); }
static void lock(void) { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mutex); }
static void to_display(const ble_addr_t *a, uint8_t out[6]) { for (int i = 0; i < 6; ++i) out[i] = a->val[5 - i]; }
static bool display_is(const ble_addr_t *a, const uint8_t d[6])
{ for (int i = 0; i < 6; ++i) if (a->val[5 - i] != d[i]) return false; return true; }
#define HEX6(a) a[0], a[1], a[2], a[3], a[4], a[5]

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

static bool enrolling(void) { return now_ms() < s_enroll_until && count_phones() < PRESENCE_PHONE_LIMIT; }

static bool allowed_peer(const uint8_t address[6])
{
    if (s_core.config.forget_pending && !memcmp(s_core.config.forget_address, address, 6)) return false;
    for (unsigned i = 0; i < s_core.config.retired_count; ++i)
        if (!memcmp(s_core.config.retired[i], address, 6)) return false;
    return presence_core_find(&s_core, address) >= 0 || enrolling();
}

static int bond_count(void)
{
    int count = 0;
    return ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &count) == 0 ? count : -1;
}

/* Finds the stored bond for a display-order identity address. */
static bool find_bond(const uint8_t address[6], ble_addr_t *out)
{
    ble_addr_t peers[MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, MAX_BONDS) != 0) return false;
    for (int i = 0; i < count; ++i) if (display_is(&peers[i], address)) { *out = peers[i]; return true; }
    return false;
}

static link_t *link_by_conn(uint16_t conn)
{
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) if (s_links[i].used && s_links[i].conn == conn) return &s_links[i];
    return NULL;
}

static void post_event(const presence_event_t *event)
{
    if (s_events && xQueueSend(s_events, event, 0) != pdTRUE) {
        __atomic_add_fetch(&s_overflows, 1, __ATOMIC_RELAXED);
        if (event->kind == EV_CONNECT || event->kind == EV_ENC)
            (void)ble_gap_terminate(event->conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

/* ---------- NimBLE callbacks (host task): translate and queue ---------- */

static int gap_event(struct ble_gap_event *event, void *arg);

static int name_read_cb(uint16_t conn, const struct ble_gatt_error *error, struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    if (error->status == BLE_HS_EDONE) return 0;
    presence_event_t e = {.kind = EV_NAME, .conn = conn, .status = error->status};
    if (error->status == 0 && attr && attr->om) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len > sizeof(e.name)) len = sizeof(e.name);
        if (ble_hs_mbuf_to_flat(attr->om, e.name, len, &e.length) != 0) e.length = 0;
    }
    post_event(&e);
    return BLE_HS_EDONE;   /* first match is enough */
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;
    presence_event_t e = {0};
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) { e.kind = EV_ADV_DONE; post_event(&e); return 0; }
        e.kind = EV_CONNECT; e.conn = event->connect.conn_handle;
        if (ble_gap_conn_find(e.conn, &desc) == 0) to_display(&desc.peer_id_addr, e.address);
        post_event(&e);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        e.kind = EV_DISCONNECT; e.conn = event->disconnect.conn.conn_handle; e.status = event->disconnect.reason;
        to_display(&event->disconnect.conn.peer_id_addr, e.address);
        post_event(&e);
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        e.kind = EV_ADV_DONE; post_event(&e); return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        e.kind = EV_ENC; e.conn = event->enc_change.conn_handle; e.status = event->enc_change.status;
        if (ble_gap_conn_find(e.conn, &desc) == 0) {
            to_display(&desc.peer_id_addr, e.address);
            if (e.status == 0 && !(desc.sec_state.encrypted && desc.sec_state.bonded)) e.status = BLE_HS_EAUTHEN;
        }
        post_event(&e);
        return 0;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP, .passkey = PASSKEY};
            (void)ble_sm_inject_io(event->passkey.conn_handle, &io);
        }
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        /* The phone lost its keys and wants to pair again. Only honoured while the
           user has the enrollment window open; otherwise the old bond is kept. */
        if (__atomic_load_n(&s_enroll_until, __ATOMIC_RELAXED) > now_ms() &&
            ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ESP_LOGW(TAG, "repeat pairing accepted inside enrollment window");
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }
        ESP_LOGW(TAG, "repeat pairing refused (enrollment closed); bond kept");
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    default:
        return 0;
    }
}

static int store_status(struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    /* Never evict a phone's bond to make room; refuse the new one instead. */
    ESP_LOGW(TAG, "bond store full (event=%d); new bond refused", event->event_code);
    return BLE_HS_ESTORE_CAP;
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) != 0 || ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGE(TAG, "no usable BLE address");
        return;
    }
    presence_event_t e = {.kind = EV_SYNC};
    post_event(&e);
}

static void on_reset(int reason) { ESP_LOGW(TAG, "BLE host reset reason=%d", reason); s_synced = false; s_advertising = false; }

static void host_task(void *arg) { (void)arg; nimble_port_run(); nimble_port_freertos_deinit(); }

/* ---------- presence task: all state changes happen here, under lock ---------- */

static void import_bonds(void)
{
    ble_addr_t peers[MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, MAX_BONDS) != 0) { s_store_error = ESP_FAIL; return; }
    s_bonds = count;
    bool changed = false;
    for (int i = 0; i < count; ++i) {
        uint8_t a[6]; to_display(&peers[i], a);
        bool retired = false;
        for (unsigned r = 0; r < s_core.config.retired_count; ++r) retired |= !memcmp(s_core.config.retired[r], a, 6);
        if (retired || presence_core_find(&s_core, a) >= 0) continue;
        if (presence_core_add(&s_core, a, now_ms()) >= 0) changed = true;
    }
    if (changed) (void)save_config();
    for (int i = 0; i < count; ++i) {
        uint8_t a[6]; to_display(&peers[i], a);
        ESP_LOGI(TAG, "bond %d addr=%02x%02x%02x%02x%02x%02x type=%u slot=%d", i, HEX6(a), peers[i].type,
                 presence_core_find(&s_core, a) + 1);
    }
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        if (!s_core.config.phones[i].used) continue;
        ble_addr_t found;
        if (!find_bond(s_core.config.phones[i].address, &found))
            ESP_LOGW(TAG, "phone slot=%d has no bond keys; it must be paired again", i + 1);
    }
}

/* Logs a refused link at most once per 10 s per address. */
static void log_refused(const uint8_t address[6], const char *where)
{
    static uint8_t last[6];
    static uint64_t last_at;
    uint64_t now = now_ms();
    if (!memcmp(last, address, 6) && now - last_at < 10000) return;
    memcpy(last, address, 6); last_at = now;
    ble_addr_t found;
    ESP_LOGW(TAG, "refused %s addr=%02x%02x%02x%02x%02x%02x bonded=%d slot=%d phones=%d bonds=%d",
             where, HEX6(address), find_bond(address, &found), presence_core_find(&s_core, address) + 1,
             count_phones(), bond_count());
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
    /* A persisted intent is recovered after power loss; only this phone's keys are removed. */
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
        if (s_links[i].used && !memcmp(s_links[i].address, s_core.config.forget_address, 6))
            (void)ble_gap_terminate(s_links[i].conn, BLE_ERR_REM_USER_CONN_TERM);
    ble_addr_t bond;
    if (find_bond(s_core.config.forget_address, &bond) && ble_store_util_delete_peer(&bond) != 0) {
        s_forget_error = ESP_FAIL; s_forget_retry_at = now + 5000; ++s_core.revision; return;
    }
    presence_core_t before = s_core;
    if (!presence_core_finish_forget(&s_core)) { s_forget_error = ESP_ERR_INVALID_STATE; return; }
    s_forget_error = save_config();
    if (s_forget_error != ESP_OK) { s_core = before; ++s_core.revision; s_forget_retry_at = now + 5000; return; }
    s_bonds = bond_count();
    ESP_LOGI(TAG, "requested phone unpaired; other phones preserved");
    s_forget_retry_at = now + 5000;
}

static void start_name_read(link_t *link)
{
    int slot = presence_core_find(&s_core, link->address);
    if (slot < 0 || (s_core.config.custom_names & (1U << slot))) { link->name_done = true; return; }
    if (ble_gattc_read_by_uuid(link->conn, 1, 0xffff, BLE_UUID16_DECLARE(0x2A00), name_read_cb, NULL) != 0) {
        link->name_done = true;
        ESP_LOGW(TAG, "device name request unavailable; kept saved name");
    }
}

static void process_event(const presence_event_t *e)
{
    switch (e->kind) {
    case EV_SYNC:
        s_synced = true;
        s_fast_adv_until = now_ms() + FAST_ADV_MS;
        import_bonds();
        if (!s_boot_bonds) s_boot_bonds = s_bonds;
        break;
    case EV_FORGET: {
        if (s_core.config.forget_pending && !memcmp(s_core.config.forget_address, e->address, 6)) break;
        int slot = presence_core_find(&s_core, e->address);
        if (slot >= 0 && !(s_forget_requested & (1U << slot))) { s_forget_requested |= 1U << slot; ++s_core.revision; }
        break;
    }
    case EV_ADV_DONE:
        s_advertising = false; break;
    case EV_CONNECT: {
        s_advertising = false;   /* a connection ends advertising */
        link_t *slot = NULL;
        for (int i = 0; i < PRESENCE_MAX_PHONES && !slot; ++i) if (!s_links[i].used) slot = &s_links[i];
        if (!slot || !allowed_peer(e->address)) {
            log_refused(e->address, "link");
            (void)ble_gap_terminate(e->conn, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        *slot = (link_t){.used = true, .conn = e->conn, .expires = now_ms() + (now_ms() < s_enroll_until ? 60000 : 8000), .sec_at = now_ms() + 2500};
        memcpy(slot->address, e->address, 6);
        ESP_LOGI(TAG, "BLE link opened conn=%u", e->conn);
        /* Give the phone a moment to start encryption itself: a Security
         * Request racing the phone's own LL encryption can stall iOS. */
        break;
    }
    case EV_ENC: {
        link_t *link = link_by_conn(e->conn);
        if (!link) break;
        memcpy(link->address, e->address, 6);   /* identity is known only after pairing */
        if (e->status != 0 || !allowed_peer(e->address)) {
            /* The bond is never touched here: a timeout at the edge of range must not unpair a phone. */
            ESP_LOGW(TAG, "encryption failed status=%d; bond kept", e->status);
            log_refused(e->address, "auth");
            s_auth_error = e->status;
            (void)ble_gap_terminate(e->conn, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        int slot = presence_core_find(&s_core, e->address);
        if (slot < 0) {
            presence_core_t before = s_core;
            slot = presence_core_add(&s_core, e->address, now_ms());
            if (slot < 0 || save_config() != ESP_OK) {
                s_core = before;
                (void)ble_gap_terminate(e->conn, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            s_enroll_until = 0;
        }
        (void)presence_core_connect(&s_core, e->address, e->conn);
        link->secured = true; link->expires = 0;
        s_auth_error = 0;
        s_bonds = bond_count();
        struct ble_gap_upd_params params = {.itvl_min = 48, .itvl_max = 72, .latency = 0,
            .supervision_timeout = 600, .min_ce_len = 0, .max_ce_len = 0};
        (void)ble_gap_update_params(e->conn, &params);
        ESP_LOGI(TAG, "phone slot=%d authenticated; presence=home", slot + 1);
        start_name_read(link);
        break;
    }
    case EV_DISCONNECT: {
        link_t *link = link_by_conn(e->conn);
        /* A phone just left: advertise fast so it is found quickly when it returns. */
        s_fast_adv_until = now_ms() + FAST_ADV_MS;
        if (ble_gap_adv_active()) (void)ble_gap_adv_stop();
        if (link) {
            (void)presence_core_disconnect(&s_core, link->address, e->conn, now_ms());
            memset(link, 0, sizeof(*link));
        }
        (void)presence_core_disconnect(&s_core, e->address, e->conn, now_ms());
        ESP_LOGI(TAG, "BLE link closed conn=%u reason=0x%x", e->conn, e->status);
        break;
    }
    case EV_NAME: {
        link_t *link = link_by_conn(e->conn);
        if (!link || link->name_done) break;
        link->name_done = true;
        int slot = presence_core_find(&s_core, link->address);
        if (slot < 0 || !s_core.links[slot].connected) break;
        presence_core_t before = s_core;
        if (e->status == 0 && presence_core_apply_peer_name(&s_core, slot, e->name, e->length,
                (s_core.config.custom_names & (1U << slot)) != 0)) {
            if (before.revision != s_core.revision && save_config() != ESP_OK) s_core = before;
            else ESP_LOGI(TAG, "phone slot=%d device name read successfully", slot + 1);
        } else ESP_LOGW(TAG, "phone slot=%d device name unavailable status=%d; kept saved name", slot + 1, e->status);
        break;
    }
    }
}

static void configure_advertising(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.appearance = 0x03C1; fields.appearance_is_present = 1;   /* keyboard */
    fields.uuids16 = (ble_uuid16_t[]){BLE_UUID16_INIT(0x1812)};
    fields.num_uuids16 = 1; fields.uuids16_is_complete = 1;
    struct ble_hs_adv_fields scan = {0};
    const char *name = ble_svc_gap_device_name();
    scan.name = (const uint8_t *)name; scan.name_len = strlen(name); scan.name_is_complete = 1;
    scan.tx_pwr_lvl_is_present = 1; scan.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    if (ble_gap_adv_set_fields(&fields) == 0 && ble_gap_adv_rsp_set_fields(&scan) == 0) s_adv_configured = true;
}

static void presence_task(void *argument)
{
    (void)argument;
    uint64_t pressed_at = 0;
    bool fired = false;
    uint32_t seen_overflows = 0;
    uint64_t rssi_at = 0;
    for (;;) {
        presence_event_t event;
        bool have_event = xQueueReceive(s_events, &event, pdMS_TO_TICKS(50)) == pdTRUE;
        lock();
        if (have_event) process_event(&event);
        uint64_t now = now_ms();
        uint32_t overflows = __atomic_load_n(&s_overflows, __ATOMIC_RELAXED);
        if (overflows != seen_overflows) {
            seen_overflows = overflows;
            for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
                if (s_links[i].used) (void)ble_gap_terminate(s_links[i].conn, BLE_ERR_REM_USER_CONN_TERM);
            ESP_LOGE(TAG, "BLE event overflow; reconnecting links to avoid stale home state");
        }
        presence_core_tick(&s_core, now);
        if (s_synced) tick_forget(now);
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
            if (s_links[i].used && !s_links[i].secured && s_links[i].sec_at && now >= s_links[i].sec_at) {
                s_links[i].sec_at = 0;
                struct ble_gap_conn_desc d;
                if (ble_gap_conn_find(s_links[i].conn, &d) == 0 && d.sec_state.encrypted && d.sec_state.bonded) {
                    /* The phone encrypted with its bond but the ENC_CHANGE event never
                     * reached us; accept the link instead of re-requesting security. */
                    presence_event_t enc = {.kind = EV_ENC, .conn = s_links[i].conn, .status = 0};
                    to_display(&d.peer_id_addr, enc.address);
                    ESP_LOGI(TAG, "conn=%u already encrypted; accepting", s_links[i].conn);
                    process_event(&enc);
                } else {
                    (void)ble_gap_security_initiate(s_links[i].conn);
                }
            }
            if (s_links[i].used && s_links[i].expires && now >= s_links[i].expires) {
                (void)ble_gap_terminate(s_links[i].conn, BLE_ERR_REM_USER_CONN_TERM);
                s_links[i].expires = now + 5000;
            }
        }
        if (now >= rssi_at) {
            rssi_at = now + 5000;
            for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
                int8_t rssi;
                if (!s_links[i].used || !s_links[i].secured ||
                    ble_gap_conn_rssi(s_links[i].conn, &rssi) != 0 || rssi >= 0) continue;
                /* Smoothed: single readings jump by several dB. */
                s_links[i].rssi = s_links[i].rssi ? (int8_t)((3 * s_links[i].rssi + rssi) / 4) : rssi;
            }
        }
        if (s_synced && !s_adv_configured) configure_advertising();
        int connected = 0;
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) connected += s_links[i].used;
        bool want_adv = connected < PRESENCE_PHONE_LIMIT && (count_phones() > 0 || now < s_enroll_until);
        if (s_synced && s_adv_configured && want_adv && !ble_gap_adv_active() && now >= s_adv_retry_at) {
            /* Apple Accessory Design Guidelines 57.5: 20 ms for at least 30 s, then 152.5 ms. */
            bool fast = now < s_fast_adv_until;
            uint16_t itvl = fast ? 32 : 244;   /* units of 0.625 ms */
            struct ble_gap_adv_params params = {.conn_mode = BLE_GAP_CONN_MODE_UND,
                .disc_mode = BLE_GAP_DISC_MODE_GEN, .itvl_min = itvl, .itvl_max = itvl};
            s_adv_retry_at = now + 1000;
            s_advertising = ble_gap_adv_start(s_own_addr_type, NULL,
                fast ? (int32_t)(s_fast_adv_until - now) : BLE_HS_FOREVER, &params, gap_event, NULL) == 0;
        } else if (!want_adv && ble_gap_adv_active()) {
            (void)ble_gap_adv_stop();
            s_advertising = false;
        }
        bool pressed = gpio_get_level(CONFIG_PRESENCE_SETUP_GPIO) == 0;
        presence_client_boot_held_callback_t callback = NULL;
        void *context = NULL;
        if (pressed) {
            if (!pressed_at) pressed_at = now;
            if (!fired && now - pressed_at >= 3000) { fired = true; callback = s_button_callback; context = s_button_context; }
        } else {
            if (pressed_at && !fired && now - pressed_at >= 30 && now - pressed_at < 1500) {
                callback = s_press_callback; context = s_press_context;
            }
            pressed_at = 0; fired = false;
        }
        unlock();
        if (callback) callback(context);
    }
}

/* Bluedroid bonds cannot be carried over. On the first NimBLE boot the old
   phone list is retired (so its HA entities are removed) and phones pair again. */
static void migrate_from_bluedroid(void)
{
    nvs_handle_t handle;
    uint8_t marker = 0;
    if (nvs_open("presence", NVS_READWRITE, &handle) != ESP_OK) return;
    if (nvs_get_u8(handle, "stack", &marker) == ESP_OK && marker == STACK_MARKER) { nvs_close(handle); return; }
    int moved = 0;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        if (!s_core.config.phones[i].used) continue;
        uint8_t address[6]; memcpy(address, s_core.config.phones[i].address, 6);
        if (!(presence_core_begin_forget(&s_core, address) && presence_core_finish_forget(&s_core))) {
            presence_core_cancel_forget(&s_core);
            memset(&s_core.config.phones[i], 0, sizeof(s_core.config.phones[i]));
            s_core.config.custom_names &= ~(1U << i);
        }
        ++moved;
    }
    if (save_config() == ESP_OK && nvs_set_u8(handle, "stack", STACK_MARKER) == ESP_OK) (void)nvs_commit(handle);
    nvs_close(handle);
    if (moved) ESP_LOGW(TAG, "switched to NimBLE: %d phone(s) must be paired again", moved);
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
    migrate_from_bluedroid();

    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.store_status_cb = store_status;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ESP_ERROR_CHECK(presence_server_init());
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    char name[32];
    snprintf(name, sizeof(name), "BlueNest-%02X%02X", mac[4], mac[5]);
    if (ble_svc_gap_device_name_set(name) != 0 || ble_svc_gap_device_appearance_set(0x03C1) != 0) return ESP_FAIL;
    ble_store_config_init();
    gpio_config_t button = {.pin_bit_mask = 1ULL << CONFIG_PRESENCE_SETUP_GPIO,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE};
    ESP_ERROR_CHECK(gpio_config(&button));
    s_initialized = true;
    if (xTaskCreate(presence_task, "presence_ble", 6144, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "presence-only initialized on NimBLE; max_phones=%d", PRESENCE_PHONE_LIMIT);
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
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        int slot = s_links[i].used && s_links[i].secured ? presence_core_find(&s_core, s_links[i].address) : -1;
        if (slot >= 0) out->rssi[slot] = s_links[i].rssi;
    }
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

esp_err_t presence_client_register_button_press_callback(presence_client_boot_held_callback_t callback, void *context)
{ lock(); s_press_callback = callback; s_press_context = context; unlock(); return ESP_OK; }

esp_err_t presence_client_request_enroll(void)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    lock();
    esp_err_t err = count_phones() < PRESENCE_PHONE_LIMIT ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) __atomic_store_n(&s_enroll_until, now_ms() + 120000, __ATOMIC_RELAXED);
    unlock(); return err;
}

uint32_t presence_client_ble_passkey(void) { return 0; }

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
    presence_event_t event = {.kind = EV_FORGET};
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
