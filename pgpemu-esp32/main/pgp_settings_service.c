#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "pgp_settings_service.h"
#include "event_log.h"
#include "ha_link.h"

#include "alerts.h"
#include "config_secrets.h"
#include "config_storage.h"
#include "daily_stats.h"
#include "log_tags.h"
#include "pgp_gap.h"
#include "pgp_handshake_multi.h"
#include "secrets.h"
#include "settings.h"

#define SETTINGS_LEN 15 // v13: bytes 8..14 buzz pattern per alert
#define STATUS_LEN 16
#define COMMAND_LEN 3 // most commands are 2 bytes; try buzz (v13) is 3
#define INFO_MAX_LEN 256
#define NAMES_MAX_LEN (ALERT_ACCOUNT_COUNT * ALERT_NAME_LEN)
// 8 accounts; 512 is the most one Bluetooth attribute can hold
#define ALERTS_MAX_LEN 512
#define STATS_MAX_LEN 512
#define VALUE_BUF_LEN 512

#define ALERT_FLAG_VIBRATE 0x01 // long buzz for problems
#define ALERT_FLAG_CATCH 0x02   // short buzz for each catch (settings v4)
#define ALERT_FLAG_NONSTOP 0x04 // problem buzz repeats until fixed or acknowledged (settings v4)
#define ALERT_FLAG_DISCONNECT 0x08 // buzz when an account drops out of the game (settings v5)

#define FLAG_AUTOCATCH 0x01
#define FLAG_AUTOSPIN 0x02
#define FLAG_POWERBANK_PING 0x04
#define FLAG_LED_INTERACTIONS 0x08
#define FLAG_USE_BUTTON 0x10
#define FLAG_USE_LED 0x20
#define FLAG_VERBOSE 0x40
#define FLAG_CATCH_NEW_ONLY 0x80 // v7: with auto-catch, only new Pokemon

#define CMD_RESTART 0x01
#define CMD_ADVERTISE 0x02
#define CMD_ACK_ALERTS 0x03
#define CMD_TEST_ALERTS 0x04
#define CMD_RESET_STATS 0x05
#define CMD_TRY_BUZZ 0x06 // v13: [0x01, 0x06, pattern] buzzes that pattern once

#define STATS_SELECT_DAY 0x01
#define STATS_SET_TIME 0x02

enum
{
    IDX_SET_SVC,
    IDX_SET_SETTINGS,
    IDX_SET_SETTINGS_VAL,
    IDX_SET_STATUS,
    IDX_SET_STATUS_VAL,
    IDX_SET_COMMAND,
    IDX_SET_COMMAND_VAL,
    IDX_SET_INFO,
    IDX_SET_INFO_VAL,
    IDX_SET_NAMES,
    IDX_SET_NAMES_VAL,
    IDX_SET_ALERTS,
    IDX_SET_ALERTS_VAL,
    IDX_SET_STATS,
    IDX_SET_STATS_VAL,
    IDX_SET_EVENTS,
    IDX_SET_EVENTS_VAL,
    IDX_SET_HA,
    IDX_SET_HA_VAL,
    IDX_SET_ALERT,
    IDX_SET_ALERT_VAL,
    IDX_SET_ALERT_CCC,
    SET_LAST_IDX
};

// 5c3a00XX-7e2d-4b8f-a1c9-3f6e8d2b4a10, stored in reversed byte order
#define SETTINGS_UUID(lo) {0x10, 0x4a, 0x2b, 0x8d, 0x6e, 0x3f, 0xc9, 0xa1, 0x8f, 0x4b, 0x2d, 0x7e, (lo), 0x00, 0x3a, 0x5c}
static const uint8_t UUID_SERVICE[ESP_UUID_LEN_128] = SETTINGS_UUID(0x01);
static const uint8_t UUID_SETTINGS[ESP_UUID_LEN_128] = SETTINGS_UUID(0x02);
static const uint8_t UUID_STATUS[ESP_UUID_LEN_128] = SETTINGS_UUID(0x03);
static const uint8_t UUID_COMMAND[ESP_UUID_LEN_128] = SETTINGS_UUID(0x04);
static const uint8_t UUID_INFO[ESP_UUID_LEN_128] = SETTINGS_UUID(0x05);
static const uint8_t UUID_NAMES[ESP_UUID_LEN_128] = SETTINGS_UUID(0x06);
static const uint8_t UUID_ALERTS[ESP_UUID_LEN_128] = SETTINGS_UUID(0x07);
static const uint8_t UUID_STATS[ESP_UUID_LEN_128] = SETTINGS_UUID(0x08);
static const uint8_t UUID_EVENTS[ESP_UUID_LEN_128] = SETTINGS_UUID(0x09);
static const uint8_t UUID_HA[ESP_UUID_LEN_128] = SETTINGS_UUID(0x0a);
static const uint8_t UUID_ALERT[ESP_UUID_LEN_128] = SETTINGS_UUID(0x0b);
static const uint16_t cccd_uuid = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
static const uint8_t prop_read_notify = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static uint8_t alert_ccc_init[2] = {0, 0};

static const uint16_t primary_service_uuid = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t character_declaration_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static const uint8_t prop_read = ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t prop_write = ESP_GATT_CHAR_PROP_BIT_WRITE;
static const uint8_t prop_read_write = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_WRITE;

// initial values only; every read and write is answered by this module
static uint8_t settings_init[SETTINGS_LEN];
static uint8_t status_init[STATUS_LEN];
static uint8_t command_init[COMMAND_LEN];
static uint8_t info_init[1];
static uint8_t names_init[1];
static uint8_t alerts_init_value[1];
static uint8_t stats_init_value[1];
static uint8_t events_init_value[1];
static uint8_t ha_init_value[1];
static uint8_t alert_init_value[1];

static const esp_gatts_attr_db_t gatt_db_settings[SET_LAST_IDX] = {
    [IDX_SET_SVC] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_service_uuid, ESP_GATT_PERM_READ, ESP_UUID_LEN_128, ESP_UUID_LEN_128, (uint8_t *)UUID_SERVICE}},

    [IDX_SET_SETTINGS] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_write}},
    [IDX_SET_SETTINGS_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_SETTINGS, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, SETTINGS_LEN, SETTINGS_LEN, settings_init}},

    [IDX_SET_STATUS] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read}},
    [IDX_SET_STATUS_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_STATUS, ESP_GATT_PERM_READ, STATUS_LEN, STATUS_LEN, status_init}},

    [IDX_SET_COMMAND] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_write}},
    [IDX_SET_COMMAND_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_COMMAND, ESP_GATT_PERM_WRITE, COMMAND_LEN, COMMAND_LEN, command_init}},

    [IDX_SET_INFO] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read}},
    [IDX_SET_INFO_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_INFO, ESP_GATT_PERM_READ, INFO_MAX_LEN, sizeof(info_init), info_init}},

    [IDX_SET_NAMES] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_write}},
    [IDX_SET_NAMES_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_NAMES, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, NAMES_MAX_LEN, sizeof(names_init), names_init}},

    [IDX_SET_ALERTS] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read}},
    [IDX_SET_ALERTS_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_ALERTS, ESP_GATT_PERM_READ, ALERTS_MAX_LEN, sizeof(alerts_init_value), alerts_init_value}},

    [IDX_SET_STATS] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_write}},
    [IDX_SET_STATS_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_STATS, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, STATS_MAX_LEN, sizeof(stats_init_value), stats_init_value}},

    // v9: recent events; write 1 byte = how many of the newest to skip (paging)
    [IDX_SET_EVENTS] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_write}},
    [IDX_SET_EVENTS_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_EVENTS, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, VALUE_BUF_LEN, sizeof(events_init_value), events_init_value}},

    // v10: Home Assistant link (WiFi + MQTT). Read: settings and state, no
    // passwords. Write: [field id][value], see ha_link.h
    [IDX_SET_HA] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_write}},
    [IDX_SET_HA_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_HA, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, VALUE_BUF_LEN, sizeof(ha_init_value), ha_init_value}},

    // v12: the latest problem / battery / disconnect event, notified when it
    // changes (Automate "Bluetooth GATT read", When changed)
    [IDX_SET_ALERT] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ, sizeof(uint8_t), sizeof(uint8_t), (uint8_t *)&prop_read_notify}},
    [IDX_SET_ALERT_VAL] =
        {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)UUID_ALERT, ESP_GATT_PERM_READ, 96, sizeof(alert_init_value), alert_init_value}},
    [IDX_SET_ALERT_CCC] =
        {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&cccd_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, sizeof(alert_ccc_init), sizeof(alert_ccc_init), alert_ccc_init}},
};

static uint16_t handles[SET_LAST_IDX];
static bool handles_ready = false;

// values the running firmware started with; button, LED and slot only change on restart
static bool boot_use_button, boot_use_led;
static uint8_t boot_chosen_device;

static uint8_t last_result = PGP_SETTINGS_RESULT_NONE;
// day the stats characteristic shows: 0 = today, 1 = yesterday, ...
static uint8_t stats_days_ago = 0;
// newest events the event log characteristic leaves out (paging)
static uint8_t events_skip = 0;
// Bluetooth alerts: latest text and which links asked for notifications
static char alert_text[96] = "";
static uint32_t alert_subscribed = 0; // bit per conn_id (0..31)
static esp_gatt_if_t settings_gatts_if = ESP_GATT_IF_NONE;

// GATT callbacks all run in the Bluetooth task, one at a time, so these
// buffers do not need locking. They are static to keep the task stack small.
static esp_gatt_rsp_t rsp;
static uint8_t value_buf[VALUE_BUF_LEN];

void pgp_settings_create_attr_tab(esp_gatt_if_t gatts_if, uint8_t inst_id)
{
    // settings were read from NVS before Bluetooth started and app_main is not
    // writing them any more, so read the fields directly (the mutex may still be held)
    boot_use_button = settings.use_button;
    boot_use_led = settings.use_led;
    boot_chosen_device = settings.chosen_device;

    settings_gatts_if = gatts_if;
    esp_err_t err = esp_ble_gatts_create_attr_tab(gatt_db_settings, gatts_if, SET_LAST_IDX, inst_id);
    if (err)
    {
        ESP_LOGE(BT_GATTS_TAG, "create attr table for settings failed, error code = %x", err);
    }
}

bool pgp_settings_handle_attr_tab(esp_ble_gatts_cb_param_t *param)
{
    if (param->add_attr_tab.svc_uuid.len != ESP_UUID_LEN_128 ||
        memcmp(param->add_attr_tab.svc_uuid.uuid.uuid128, UUID_SERVICE, ESP_UUID_LEN_128) != 0)
    {
        return false;
    }
    if (param->add_attr_tab.status != ESP_GATT_OK || param->add_attr_tab.num_handle != SET_LAST_IDX)
    {
        ESP_LOGE(BT_GATTS_TAG, "settings attribute table failed, status=0x%x handles=%d",
                 param->add_attr_tab.status, param->add_attr_tab.num_handle);
        return true;
    }

    memcpy(handles, param->add_attr_tab.handles, sizeof(handles));
    handles_ready = true;
    esp_err_t err = esp_ble_gatts_start_service(handles[IDX_SET_SVC]);
    if (err != ESP_OK)
    {
        ESP_LOGE(BT_GATTS_TAG, "failed starting settings service: %d", err);
    }
    ESP_LOGI(BT_GATTS_TAG, "settings service ready");
    return true;
}

static bool restart_needed()
{
    return get_setting(&settings.use_button) != boot_use_button ||
           get_setting(&settings.use_led) != boot_use_led ||
           get_setting_uint8(&settings.chosen_device) != boot_chosen_device;
}

static size_t build_settings(uint8_t *out)
{
    memset(out, 0, SETTINGS_LEN);
    out[0] = 2; // format 2 = format 1 + alert hub bytes 4 and 5
    out[4] = (get_setting(&settings.alert_vibrate) ? ALERT_FLAG_VIBRATE : 0) |
             (get_setting(&settings.alert_catch_buzz) ? ALERT_FLAG_CATCH : 0) |
             (get_setting(&settings.alert_nonstop) ? ALERT_FLAG_NONSTOP : 0) |
             (get_setting(&settings.alert_disconnect_buzz) ? ALERT_FLAG_DISCONNECT : 0);
    out[5] = get_setting_uint8(&settings.alert_repeat_min);
    // byte 6 (v6): screen timeout x10 s, 255 = never off (0 is "unchanged" on write)
    uint8_t screen = get_setting_uint8(&settings.alert_screen_timeout);
    out[6] = screen == 0 ? 255 : screen;
    // byte 7 (v8): bit0 skip new Pokemon (catch registered ones only)
    out[7] = (get_setting(&settings.catch_skip_new) ? 0x01 : 0x00) |
             (get_setting(&settings.motion_wake) ? 0x00 : 0x02); // v12: bit1 movement wake off
    // bytes 8..14 (v13): buzz pattern per alert (BUZZ_FOR_*), 0 = off
    for (int i = 0; i < BUZZ_KINDS; i++)
        out[8 + i] = get_setting_uint8(&settings.buzz_pattern[i]);
    out[1] = (get_setting(&settings.autocatch) ? FLAG_AUTOCATCH : 0) |
             (get_setting(&settings.autospin) ? FLAG_AUTOSPIN : 0) |
             (get_setting(&settings.powerbank_ping) ? FLAG_POWERBANK_PING : 0) |
             (get_setting(&settings.led_interactions) ? FLAG_LED_INTERACTIONS : 0) |
             (get_setting(&settings.use_button) ? FLAG_USE_BUTTON : 0) |
             (get_setting(&settings.use_led) ? FLAG_USE_LED : 0) |
             (get_setting(&settings.verbose) ? FLAG_VERBOSE : 0) |
             (get_setting(&settings.catch_new_only) ? FLAG_CATCH_NEW_ONLY : 0);
    out[2] = get_setting_uint8(&settings.target_active_connections);
    out[3] = get_setting_uint8(&settings.chosen_device);
    return SETTINGS_LEN;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static size_t build_status(uint8_t *out)
{
    memset(out, 0, STATUS_LEN);
    out[0] = 1;
    int active = get_active_connections();
    out[1] = active < 0 ? 0 : (uint8_t)active;
    out[2] = get_setting_uint8(&settings.target_active_connections);
    out[3] = get_setting_uint8(&settings.chosen_device);
    put_u32(out + 4, (uint32_t)(esp_timer_get_time() / 1000000));
    put_u32(out + 8, esp_get_free_heap_size());
    out[12] = restart_needed() ? 0x01 : 0x00;
    out[13] = last_result;
    out[14] = CONFIG_BT_ACL_CONNECTIONS;
    return STATUS_LEN;
}

// copy a slot name, replacing the characters the info format uses as separators
static void append_clean(char *dst, size_t dst_len, const char *src)
{
    size_t n = strlen(dst);
    for (; *src && n + 1 < dst_len; src++)
    {
        char c = *src;
        dst[n++] = (c == ';' || c == ',' || c == ':' || c == '=') ? '_' : c;
    }
    dst[n] = 0;
}

static size_t build_info(uint8_t *out)
{
    char *s = (char *)out;
    s[0] = 0;

    strcat(s, "name=");
    append_clean(s, INFO_MAX_LEN, PGP_CLONE_NAME);

    size_t n = strlen(s);
    snprintf(s + n, INFO_MAX_LEN - n, ";mac=%02x:%02x:%02x:%02x:%02x:%02x;slots=",
             PGP_MAC[0], PGP_MAC[1], PGP_MAC[2], PGP_MAC[3], PGP_MAC[4], PGP_MAC[5]);

    bool first = true;
    char slot_name[sizeof(PGP_CLONE_NAME)];
    for (uint8_t i = 0; i <= 9; i++)
    {
        if (!get_secrets_slot_name(i, slot_name, sizeof(slot_name)))
        {
            continue;
        }
        n = strlen(s);
        snprintf(s + n, INFO_MAX_LEN - n, "%s%u:", first ? "" : ",", i);
        append_clean(s, INFO_MAX_LEN, slot_name);
        first = false;
    }

    n = strlen(s);
    snprintf(s + n, INFO_MAX_LEN - n, ";max=%d;chip=%s;fw=pgpemu settings v13",
             CONFIG_BT_ACL_CONNECTIONS, CONFIG_IDF_TARGET);
    return strlen(s);
}

// names: one per account, separated by '\n' (Plus+ 1, Plus+ 2, Phone 1..4)
static size_t build_names(uint8_t *out)
{
    char *s = (char *)out;
    size_t n = 0;
    s[0] = 0;
    if (!xSemaphoreTake(settings.mutex, pdMS_TO_TICKS(1000)))
    {
        return 0;
    }
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
    {
        n += snprintf(s + n, VALUE_BUF_LEN - n, "%s%s", i ? "\n" : "", settings.alert_names[i]);
    }
    xSemaphoreGive(settings.mutex);
    return n;
}

static uint8_t apply_names(const uint8_t *v, uint16_t len)
{
    char names[ALERT_ACCOUNT_COUNT][ALERT_NAME_LEN];
    memset(names, 0, sizeof(names));
    int account = 0, pos = 0;
    for (uint16_t i = 0; i < len; i++)
    {
        char c = (char)v[i];
        if (c == '\n')
        {
            if (++account >= ALERT_ACCOUNT_COUNT)
            {
                return PGP_SETTINGS_RESULT_REJECTED;
            }
            pos = 0;
        }
        else if (c < 0x20 || c > 0x7e || c == ',')
        {
            return PGP_SETTINGS_RESULT_REJECTED; // plain ASCII only: the screen font has nothing else
        }
        else if (pos >= ALERT_NAME_LEN - 1)
        {
            return PGP_SETTINGS_RESULT_REJECTED;
        }
        else
        {
            names[account][pos++] = c;
        }
    }

    if (!xSemaphoreTake(settings.mutex, pdMS_TO_TICKS(1000)))
    {
        return PGP_SETTINGS_RESULT_SAVE_FAILED;
    }
    memcpy(settings.alert_names, names, sizeof(names));
    xSemaphoreGive(settings.mutex);

    bool saved = write_config_storage();
    ESP_LOGI(BT_GATTS_TAG, "alert names from web page saved=%d", saved);
    return saved ? PGP_SETTINGS_RESULT_SAVED : PGP_SETTINGS_RESULT_SAVE_FAILED;
}

static void send_value(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param, const uint8_t *value, size_t len)
{
    if (!param->read.need_rsp)
    {
        return;
    }
    uint16_t offset = param->read.offset;
    memset(&rsp, 0, sizeof(rsp));
    rsp.attr_value.handle = param->read.handle;
    rsp.attr_value.offset = offset;

    esp_gatt_status_t status = ESP_GATT_OK;
    if (offset > len)
    {
        status = ESP_GATT_INVALID_OFFSET;
    }
    else
    {
        size_t n = len - offset;
        if (n > ESP_GATT_MAX_ATTR_LEN)
        {
            n = ESP_GATT_MAX_ATTR_LEN;
        }
        memcpy(rsp.attr_value.value, value + offset, n);
        rsp.attr_value.len = n;
    }
    esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, status, &rsp);
}

bool pgp_settings_handle_read(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    if (!handles_ready)
    {
        return false;
    }
    uint16_t h = param->read.handle;
    size_t len;
    if (h == handles[IDX_SET_SETTINGS_VAL])
    {
        len = build_settings(value_buf);
    }
    else if (h == handles[IDX_SET_STATUS_VAL])
    {
        len = build_status(value_buf);
    }
    else if (h == handles[IDX_SET_INFO_VAL])
    {
        ESP_LOGI(BT_GATTS_TAG, "info read by conn_id=%d", param->read.conn_id);
        len = build_info(value_buf);
    }
    else if (h == handles[IDX_SET_NAMES_VAL])
    {
        len = build_names(value_buf);
    }
    else if (h == handles[IDX_SET_ALERTS_VAL])
    {
        len = alerts_describe((char *)value_buf, VALUE_BUF_LEN);
    }
    else if (h == handles[IDX_SET_STATS_VAL])
    {
        len = daily_stats_describe((char *)value_buf, VALUE_BUF_LEN, stats_days_ago);
    }
    else if (h == handles[IDX_SET_EVENTS_VAL])
    {
        len = event_log_describe((char *)value_buf, VALUE_BUF_LEN, events_skip);
    }
    else if (h == handles[IDX_SET_HA_VAL])
    {
        len = ha_link_describe((char *)value_buf, VALUE_BUF_LEN);
    }
    else if (h == handles[IDX_SET_ALERT_VAL])
    {
        if (param->read.offset == 0) // a long text comes in parts: log the first only
            ESP_LOGI(BT_GATTS_TAG, "alert read by conn_id=%d", param->read.conn_id);
        len = strlen(alert_text);
        memcpy(value_buf, alert_text, len);
    }
    else
    {
        return false;
    }
    send_value(gatts_if, param, value_buf, len);
    return true;
}

static uint8_t apply_settings(const uint8_t *v, uint16_t len)
{
    // format 1: bytes 0..3; format 2 adds the alert hub bytes 4 (flags) and 5 (repeat minutes)
    if (len < 4 || (v[0] != 1 && v[0] != 2) || (v[0] == 2 && len < 6))
    {
        return PGP_SETTINGS_RESULT_REJECTED;
    }
    uint8_t flags = v[1];
    uint8_t target = v[2];
    uint8_t slot = v[3];
    bool has_alert = v[0] == 2;
    uint8_t alert_flags = has_alert ? v[4] : 0;
    uint8_t repeat_min = has_alert ? v[5] : 0;
    // byte 6: 0 = leave as is (pages before v6 send 0), 255 = never off, else x10 s
    uint8_t screen = has_alert && len >= 7 ? v[6] : 0;
    // byte 7 (v8): bit0 skip new Pokemon; pages before v8 send 0 (catch new)
    bool skip_new = has_alert && len >= 8 && (v[7] & 0x01);
    // byte 7 bit1 (v12): movement does not wake the screen; pages before v12 send 0
    bool motion_off = has_alert && len >= 8 && (v[7] & 0x02);
    // bytes 8..14 (v13): buzz patterns; pages before v13 send 8 bytes and keep them
    bool has_patterns = has_alert && len >= 8 + BUZZ_KINDS;
    for (int i = 0; has_patterns && i < BUZZ_KINDS; i++)
    {
        if (v[8 + i] >= BUZZ_PATTERNS)
            return PGP_SETTINGS_RESULT_REJECTED;
    }

    if (target < 1 || target > CONFIG_BT_ACL_CONNECTIONS || !is_valid_secrets_id(slot) || repeat_min > 60)
    {
        return PGP_SETTINGS_RESULT_REJECTED;
    }
    // never switch to an empty slot: without secrets the emulator would not
    // start Bluetooth after the restart, and this page could not reach it
    char name[sizeof(PGP_CLONE_NAME)];
    if (slot != get_setting_uint8(&settings.chosen_device) && !get_secrets_slot_name(slot, name, sizeof(name)))
    {
        return PGP_SETTINGS_RESULT_SLOT_EMPTY;
    }

    if (!xSemaphoreTake(settings.mutex, pdMS_TO_TICKS(1000)))
    {
        return PGP_SETTINGS_RESULT_SAVE_FAILED;
    }
    settings.autocatch = flags & FLAG_AUTOCATCH;
    settings.autospin = flags & FLAG_AUTOSPIN;
    settings.powerbank_ping = flags & FLAG_POWERBANK_PING;
    settings.led_interactions = flags & FLAG_LED_INTERACTIONS;
    settings.use_button = flags & FLAG_USE_BUTTON;
    settings.use_led = flags & FLAG_USE_LED;
    settings.verbose = flags & FLAG_VERBOSE;
    settings.catch_new_only = flags & FLAG_CATCH_NEW_ONLY;
    settings.catch_skip_new = skip_new;
    settings.motion_wake = !motion_off;
    settings.target_active_connections = target;
    settings.chosen_device = slot;
    if (has_alert)
    {
        settings.alert_vibrate = alert_flags & ALERT_FLAG_VIBRATE;
        settings.alert_catch_buzz = alert_flags & ALERT_FLAG_CATCH;
        settings.alert_nonstop = alert_flags & ALERT_FLAG_NONSTOP;
        settings.alert_disconnect_buzz = alert_flags & ALERT_FLAG_DISCONNECT;
        if (screen)
        {
            settings.alert_screen_timeout = screen == 255 ? 0 : screen;
        }
        settings.alert_repeat_min = repeat_min;
        if (has_patterns)
            memcpy(settings.buzz_pattern, v + 8, BUZZ_KINDS);
    }
    xSemaphoreGive(settings.mutex);

    if (flags & FLAG_VERBOSE)
    {
        log_levels_max();
    }
    else
    {
        log_levels_min();
    }

    // follow the new connection target right away
    if (pgp_should_advertise())
    {
        pgp_advertise();
    }
    else
    {
        pgp_advertise_stop();
    }

    bool saved = write_config_storage(); // takes the settings mutex itself
    event_log_add("Settings saved from the page");
    ESP_LOGI(BT_GATTS_TAG, "settings from web page: flags=0x%02x target=%d slot=%d saved=%d",
             flags, target, slot, saved);
    return saved ? PGP_SETTINGS_RESULT_SAVED : PGP_SETTINGS_RESULT_SAVE_FAILED;
}

static void restart_task(void *arg)
{
    // let the write response reach the phone first
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGW(BT_GATTS_TAG, "restarting (settings page)");
    esp_restart();
}

static uint8_t run_command(const uint8_t *v, uint16_t len)
{
    if (len < 2 || len > COMMAND_LEN || v[0] != 0x01)
    {
        return PGP_SETTINGS_RESULT_COMMAND_REJECTED;
    }
    if (v[1] == CMD_TRY_BUZZ)
    {
        if (len != 3 || v[2] >= BUZZ_PATTERNS)
            return PGP_SETTINGS_RESULT_COMMAND_REJECTED;
        alerts_try_buzz(v[2]);
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    }
    if (len != 2)
    {
        return PGP_SETTINGS_RESULT_COMMAND_REJECTED;
    }
    switch (v[1])
    {
    case CMD_RESTART:
        xTaskCreate(restart_task, "settings_restart", 2048, NULL, 5, NULL);
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    case CMD_ADVERTISE:
        pgp_advertise();
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    case CMD_ACK_ALERTS:
        alerts_ack_all();
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    case CMD_TEST_ALERTS:
        alerts_test_toggle();
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    case CMD_RESET_STATS:
        daily_stats_reset();
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    default:
        return PGP_SETTINGS_RESULT_COMMAND_REJECTED;
    }
}

// [0x01, days_ago] picks the day to read; [0x02, epoch u32 LE, tz minutes i16 LE] sets the clock
static uint8_t apply_stats(const uint8_t *v, uint16_t len)
{
    if (len == 2 && v[0] == STATS_SELECT_DAY && v[1] < STATS_DAYS)
    {
        stats_days_ago = v[1];
        return PGP_SETTINGS_RESULT_COMMAND_OK;
    }
    if (len == 7 && v[0] == STATS_SET_TIME)
    {
        uint32_t epoch = v[1] | (v[2] << 8) | (v[3] << 16) | ((uint32_t)v[4] << 24);
        int16_t tz = (int16_t)(v[5] | (v[6] << 8));
        return daily_stats_set_time(epoch, tz) ? PGP_SETTINGS_RESULT_COMMAND_OK : PGP_SETTINGS_RESULT_COMMAND_REJECTED;
    }
    return PGP_SETTINGS_RESULT_COMMAND_REJECTED;
}

bool pgp_settings_handle_write(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    if (!handles_ready)
    {
        return false;
    }
    uint16_t h = param->write.handle;
    if (h == handles[IDX_SET_ALERT_CCC])
    {
        // answered by the stack (auto response): just note the subscription
        bool on = param->write.len >= 1 && (param->write.value[0] & 0x03);
        if (param->write.conn_id < 32)
        {
            if (on)
                alert_subscribed |= 1u << param->write.conn_id;
            else
                alert_subscribed &= ~(1u << param->write.conn_id);
        }
        ESP_LOGI(BT_GATTS_TAG, "alert notifications %s for conn_id=%d", on ? "on" : "off", param->write.conn_id);
        return true;
    }
    if (h != handles[IDX_SET_SETTINGS_VAL] && h != handles[IDX_SET_COMMAND_VAL] && h != handles[IDX_SET_NAMES_VAL] &&
        h != handles[IDX_SET_STATS_VAL] && h != handles[IDX_SET_EVENTS_VAL] && h != handles[IDX_SET_HA_VAL])
    {
        return false;
    }

    esp_gatt_status_t status = ESP_GATT_OK;
    if (param->write.is_prep || param->write.offset != 0)
    {
        // values are tiny, long writes are not supported
        status = ESP_GATT_REQ_NOT_SUPPORTED;
    }
    else if (h == handles[IDX_SET_SETTINGS_VAL])
    {
        last_result = apply_settings(param->write.value, param->write.len);
        alerts_wake(); // show the result of a new screen timeout right away
    }
    else if (h == handles[IDX_SET_NAMES_VAL])
    {
        last_result = apply_names(param->write.value, param->write.len);
    }
    else if (h == handles[IDX_SET_STATS_VAL])
    {
        last_result = apply_stats(param->write.value, param->write.len);
    }
    else if (h == handles[IDX_SET_EVENTS_VAL])
    {
        events_skip = param->write.len >= 1 ? param->write.value[0] : 0;
    }
    else if (h == handles[IDX_SET_HA_VAL])
    {
        last_result = ha_link_set_field(param->write.value, param->write.len) ? PGP_SETTINGS_RESULT_SAVED
                                                                              : PGP_SETTINGS_RESULT_REJECTED;
    }
    else
    {
        last_result = run_command(param->write.value, param->write.len);
    }

    if (param->write.need_rsp)
    {
        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, NULL);
    }
    return true;
}

void pgp_settings_alert_event(const char *text)
{
    if (!text || strcmp(ha_link_event_type(text), "info") == 0)
        return;
    strncpy(alert_text, text, sizeof(alert_text) - 1);
    alert_text[sizeof(alert_text) - 1] = 0;
    if (!handles_ready || settings_gatts_if == ESP_GATT_IF_NONE)
        return;
    for (uint16_t conn = 0; conn < 32; conn++)
    {
        if (alert_subscribed & (1u << conn))
        {
            esp_ble_gatts_send_indicate(settings_gatts_if, conn, handles[IDX_SET_ALERT_VAL],
                                        strlen(alert_text), (uint8_t *)alert_text, false);
        }
    }
}

void pgp_settings_link_closed(uint16_t conn_id)
{
    if (conn_id < 32)
        alert_subscribed &= ~(1u << conn_id);
}
