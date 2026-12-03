#include <stdbool.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "pgp_gap.h"

#include "log_tags.h"
#include "pgp_handshake_multi.h"
#include "pgp_gatts.h"
#include "settings.h"

uint8_t adv_config_done = 0;

static esp_ble_adv_params_t adv_params = {
    .adv_int_min = 0x20,
    .adv_int_max = 0x40,
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .peer_addr = {0},
    .peer_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

// Bluetooth links open right now, finished GO Plus handshake or not (a settings
// page, a phone still pairing, a link Android opened by itself). Each takes one
// of the CONFIG_BT_ACL_CONNECTIONS slots.
static int open_links = 0;
static volatile bool advertising = false;

bool pgp_should_advertise()
{
    int target_active_connections = get_setting_uint8(&settings.target_active_connections);
    return get_active_connections() < target_active_connections &&
           open_links < CONFIG_BT_ACL_CONNECTIONS;
}

void advertise_if_needed()
{
    if (pgp_should_advertise())
    {
        pgp_advertise();
    }
    else
    {
        ESP_LOGI(BT_GAP_TAG, "not advertising again: %d phones (target %d), %d links open",
                 get_active_connections(), get_setting_uint8(&settings.target_active_connections), open_links);
    }
}

void pgp_link_opened()
{
    // the controller stops advertising when a link opens: start it again
    // while slots are free, so a link that never finishes the handshake
    // doesn't hide the device from every other phone
    advertising = false;
    open_links++;
    advertise_if_needed();
}

void pgp_link_closed()
{
    if (open_links > 0)
    {
        open_links--;
    }
    advertise_if_needed();
}

int pgp_open_links()
{
    return open_links;
}

bool pgp_is_advertising()
{
    return advertising;
}

void pgp_advertise()
{
    if (open_links >= CONFIG_BT_ACL_CONNECTIONS)
    {
        ESP_LOGW(BT_GAP_TAG, "not advertising: all %d Bluetooth links in use", CONFIG_BT_ACL_CONNECTIONS);
        return;
    }
    esp_ble_gap_start_advertising(&adv_params);
}

void pgp_advertise_stop()
{
    esp_ble_gap_stop_advertising();
}

void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event)
    {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        adv_config_done &= (~ADV_CONFIG_FLAG);
        if (adv_config_done == 0)
        {
            pgp_advertise();
        }
        break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
        adv_config_done &= (~SCAN_RSP_CONFIG_FLAG);
        if (adv_config_done == 0)
        {
            pgp_advertise();
        }
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        /* advertising start complete event to indicate advertising start successfully or failed */
        if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS)
        {
            ESP_LOGE(BT_GAP_TAG, "advertising start failed");
        }
        else
        {
            advertising = true;
            ESP_LOGI(BT_GAP_TAG, "advertising start successful");
        }
        break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        if (param->adv_stop_cmpl.status != ESP_BT_STATUS_SUCCESS)
        {
            ESP_LOGE(BT_GAP_TAG, "advertising stop failed");
        }
        else
        {
            advertising = false;
            ESP_LOGI(BT_GAP_TAG, "advertising stop successful");
        }
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        {
            const uint8_t *a = param->ble_security.auth_cmpl.bd_addr;
            ESP_LOGI(BT_GAP_TAG, "pairing/encryption with %02x:%02x:%02x:%02x:%02x:%02x: %s (reason 0x%x)",
                     a[0], a[1], a[2], a[3], a[4], a[5],
                     param->ble_security.auth_cmpl.success ? "ok" : "failed",
                     param->ble_security.auth_cmpl.fail_reason);
        }
        // the link is encrypted: a paired phone listens for Service Changed now
        if (param->ble_security.auth_cmpl.success)
        {
            pgp_gatts_service_changed_if_needed(param->ble_security.auth_cmpl.bd_addr);
        }
        break;
    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        ESP_LOGI(BT_GAP_TAG, "update connection params status=%d, min_int=%d, max_int=%d, conn_int=%d, latency=%d, timeout=%d",
                 param->update_conn_params.status,
                 param->update_conn_params.min_int,
                 param->update_conn_params.max_int,
                 param->update_conn_params.conn_int,
                 param->update_conn_params.latency,
                 param->update_conn_params.timeout);
        break;
    default:
        break;
    }
}