/* NimBLE GATT table that makes BlueNest look like a BLE keyboard.
 * iOS keeps bonded HID accessories connected and reconnects them on its own,
 * which is what presence detection relies on. No input report is ever sent.
 * Keyboard only: no pointer report, so iOS AssistiveTouch is not triggered. */
#include "hid_server.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "HID_SERVER";
static bool s_ready;

static const uint8_t s_report_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,       /* Keyboard, report id 1 */
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,                   /* modifiers */
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,                   /* reserved */
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, /* LEDs */
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,                   /* LED padding */
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,       /* key array */
    0xC0,
};
static const uint8_t s_hid_info[] = {0x11, 0x01, 0x00, 0x02};   /* HID 1.11, normally connectable */
static const uint8_t s_input_ref[] = {0x01, 0x01};               /* report 1, input */
static const uint8_t s_output_ref[] = {0x01, 0x02};              /* report 1, output */
static const uint8_t s_pnp_id[] = {0x02, 0x3A, 0x30, 0x01, 0x40, 0x00, 0x01}; /* USB VID 0x303A (Espressif) */
static const char s_manufacturer[] = "Espressif";
static uint8_t s_input_report[8];
static uint8_t s_output_report[1];
static uint8_t s_protocol_mode = 1;                              /* report protocol */
static uint8_t s_battery = 100;

typedef struct { const void *data; uint16_t length; } blob_t;
static const blob_t s_map = {s_report_map, sizeof(s_report_map)};
static const blob_t s_info = {s_hid_info, sizeof(s_hid_info)};
static const blob_t s_in_ref = {s_input_ref, sizeof(s_input_ref)};
static const blob_t s_out_ref = {s_output_ref, sizeof(s_output_ref)};
static const blob_t s_pnp = {s_pnp_id, sizeof(s_pnp_id)};
static const blob_t s_mfr = {s_manufacturer, sizeof(s_manufacturer) - 1};
static const blob_t s_in = {s_input_report, sizeof(s_input_report)};
static const blob_t s_out = {s_output_report, sizeof(s_output_report)};
static const blob_t s_mode = {&s_protocol_mode, 1};
static const blob_t s_batt = {&s_battery, 1};

/* Reads return the blob; writes (LED state, control point, protocol mode) are accepted and ignored. */
static int access_blob(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr;
    const blob_t *blob = arg;
    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
    case BLE_GATT_ACCESS_OP_READ_DSC:
        return os_mbuf_append(ctxt->om, blob->data, blob->length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case BLE_GATT_ACCESS_OP_WRITE_CHR:
    case BLE_GATT_ACCESS_OP_WRITE_DSC:
        return 0;
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

#define RD   (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC)
#define WR   (BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC)
#define WNR  (BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC)

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x1812),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2A4A), .access_cb = access_blob, .arg = (void *)&s_info, .flags = RD},
            {.uuid = BLE_UUID16_DECLARE(0x2A4B), .access_cb = access_blob, .arg = (void *)&s_map, .flags = RD},
            {.uuid = BLE_UUID16_DECLARE(0x2A4C), .access_cb = access_blob, .arg = (void *)&s_mode, .flags = WNR},
            {.uuid = BLE_UUID16_DECLARE(0x2A4E), .access_cb = access_blob, .arg = (void *)&s_mode, .flags = RD | WNR},
            {.uuid = BLE_UUID16_DECLARE(0x2A4D), .access_cb = access_blob, .arg = (void *)&s_in,
             .flags = RD | BLE_GATT_CHR_F_NOTIFY,
             .descriptors = (struct ble_gatt_dsc_def[]) {
                 {.uuid = BLE_UUID16_DECLARE(0x2908), .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                  .access_cb = access_blob, .arg = (void *)&s_in_ref},
                 {0}}},
            {.uuid = BLE_UUID16_DECLARE(0x2A4D), .access_cb = access_blob, .arg = (void *)&s_out,
             .flags = RD | WR | WNR,
             .descriptors = (struct ble_gatt_dsc_def[]) {
                 {.uuid = BLE_UUID16_DECLARE(0x2908), .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                  .access_cb = access_blob, .arg = (void *)&s_out_ref},
                 {0}}},
            {0}},
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180F),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2A19), .access_cb = access_blob, .arg = (void *)&s_batt,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY},
            {0}},
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2A29), .access_cb = access_blob, .arg = (void *)&s_mfr, .flags = BLE_GATT_CHR_F_READ},
            {.uuid = BLE_UUID16_DECLARE(0x2A50), .access_cb = access_blob, .arg = (void *)&s_pnp, .flags = BLE_GATT_CHR_F_READ},
            {0}},
    },
    {0},
};

esp_err_t hid_server_init(void)
{
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) rc = ble_gatts_add_svcs(s_services);
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT table registration failed rc=%d", rc);
        return ESP_FAIL;
    }
    s_ready = true;
    return ESP_OK;
}

bool hid_server_is_ready(void) { return s_ready; }

/* Connection events are handled by presence_client's GAP callback under NimBLE. */
void hid_server_set_link_callback(hid_server_link_callback_t callback) { (void)callback; }
void hid_server_invalidate_cache(const uint8_t address[6]) { (void)address; }
