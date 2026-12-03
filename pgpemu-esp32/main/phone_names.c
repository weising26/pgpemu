#include <string.h>

#include "esp_gatt_defs.h"
#include "esp_gattc_api.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "alerts.h"
#include "daily_stats.h"
#include "phone_names.h"
#include "pgp_handshake_multi.h"

static const char *TAG = "phone_names";

// any id other than the GATT server's ESP_APP_ID
#define PHONE_NAMES_APP_ID 0x56
#define MAX_LINKS CONFIG_BT_ACL_CONNECTIONS
#define MAX_READ_TRIES 2

typedef struct
{
    bool used;
    esp_bd_addr_t bda;
    esp_ble_addr_type_t addr_type;
    uint16_t server_conn; // GATTS conn_id (the GO Plus side)
    bool want;            // handshake done: read the name
    bool client_open;
    uint16_t client_conn; // GATTC conn_id on the same link
    int tries;
    bool pending; // a read is on its way
    bool done;
} link_t;

static link_t links[MAX_LINKS];
static esp_gatt_if_t client_if = ESP_GATT_IF_NONE;

static link_t *by_server_conn(uint16_t conn_id)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].used && links[i].server_conn == conn_id)
            return &links[i];
    return NULL;
}

static link_t *by_bda(const uint8_t *bda)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].used && memcmp(links[i].bda, bda, sizeof(esp_bd_addr_t)) == 0)
            return &links[i];
    return NULL;
}

static link_t *by_client_conn(uint16_t conn_id)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].used && links[i].client_open && links[i].client_conn == conn_id)
            return &links[i];
    return NULL;
}

static void request_name(link_t *l)
{
    if (l->done || l->pending || !l->client_open || l->tries >= MAX_READ_TRIES)
        return;
    l->tries++;
    l->pending = true;
    esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_16, .uuid = {.uuid16 = ESP_GATT_UUID_GAP_DEVICE_NAME}};
    esp_err_t err = esp_ble_gattc_read_by_type(client_if, l->client_conn, 0x0001, 0xFFFF, &uuid, ESP_GATT_AUTH_REQ_NONE);
    if (err != ESP_OK)
    {
        l->pending = false;
        ESP_LOGW(TAG, "conn_id=%d: name read not sent (%d)", l->server_conn, err);
    }
}

// keep printable ASCII (the screen font and the page's list format), no commas
static void clean_name(const uint8_t *in, int len, char *out, size_t out_len)
{
    size_t n = 0;
    for (int i = 0; i < len && n < out_len - 1; i++)
    {
        uint8_t c = in[i];
        if (c == 0)
            break;
        if (c == ',' || c < 0x20 || c > 0x7e)
            c = ' ';
        if (c == ' ' && (n == 0 || out[n - 1] == ' '))
            continue; // no leading or double spaces
        out[n++] = (char)c;
    }
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = 0;
}

static void got_name(link_t *l, const uint8_t *value, int len)
{
    char name[ALERT_PHONE_NAME_LEN];
    clean_name(value, len, name, sizeof(name));
    l->done = true;
    if (!name[0])
    {
        ESP_LOGW(TAG, "conn_id=%d: phone sent an empty name", l->server_conn);
        return;
    }
    int slot = get_client_slot(l->server_conn);
    ESP_LOGI(TAG, "conn_id=%d (phone %d): \"%s\"", l->server_conn, slot + 1, name);
    if (slot >= 0)
    {
        alerts_set_phone_name(ALERT_ACC_LOCAL0 + slot, name);
        daily_stats_phone_named(slot, name);
    }
}

static void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if, esp_ble_gattc_cb_param_t *p)
{
    switch (event)
    {
    case ESP_GATTC_REG_EVT:
        if (p->reg.status == ESP_GATT_OK && p->reg.app_id == PHONE_NAMES_APP_ID)
        {
            client_if = gattc_if;
            ESP_LOGI(TAG, "ready");
        }
        break;
    case ESP_GATTC_OPEN_EVT:
    {
        link_t *l = by_bda(p->open.remote_bda);
        if (!l)
            break;
        if (p->open.status != ESP_GATT_OK)
        {
            ESP_LOGW(TAG, "conn_id=%d: client open failed (%d)", l->server_conn, p->open.status);
            break;
        }
        l->client_open = true;
        l->client_conn = p->open.conn_id;
        request_name(l);
        break;
    }
    case ESP_GATTC_DIS_SRVC_CMPL_EVT:
    {
        // some stacks answer only after the automatic service discovery
        link_t *l = by_client_conn(p->dis_srvc_cmpl.conn_id);
        if (l)
            request_name(l);
        break;
    }
    case ESP_GATTC_READ_CHAR_EVT:
    {
        link_t *l = by_client_conn(p->read.conn_id);
        if (!l)
            break;
        l->pending = false;
        if (p->read.status != ESP_GATT_OK)
        {
            ESP_LOGW(TAG, "conn_id=%d: name read failed (%d)", l->server_conn, p->read.status);
            break;
        }
        got_name(l, p->read.value, p->read.value_len);
        break;
    }
    case ESP_GATTC_DISCONNECT_EVT:
    {
        link_t *l = by_bda(p->disconnect.remote_bda);
        if (l)
            l->client_open = false;
        break;
    }
    default:
        break;
    }
}

bool phone_names_init()
{
    memset(links, 0, sizeof(links));
    esp_err_t err = esp_ble_gattc_register_callback(gattc_event_handler);
    if (err == ESP_OK)
        err = esp_ble_gattc_app_register(PHONE_NAMES_APP_ID);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "GATT client register failed (%d)", err);
        return false;
    }
    return true;
}

void phone_names_link_opened(uint16_t conn_id, const esp_bd_addr_t bda, esp_ble_addr_type_t addr_type)
{
    link_t *l = by_server_conn(conn_id);
    for (int i = 0; !l && i < MAX_LINKS; i++)
        if (!links[i].used)
            l = &links[i];
    if (!l)
        return;
    memset(l, 0, sizeof(*l));
    l->used = true;
    l->server_conn = conn_id;
    memcpy(l->bda, bda, sizeof(esp_bd_addr_t));
    l->addr_type = addr_type;
}

void phone_names_link_closed(uint16_t conn_id)
{
    link_t *l = by_server_conn(conn_id);
    if (l)
        memset(l, 0, sizeof(*l));
}

void phone_names_fetch(uint16_t conn_id)
{
    link_t *l = by_server_conn(conn_id);
    if (!l || l->want || client_if == ESP_GATT_IF_NONE)
        return;
    l->want = true;
    // a GATT client on the link the phone already opened (no new connection)
    esp_err_t err = esp_ble_gattc_open(client_if, l->bda, l->addr_type, true);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "conn_id=%d: client open not sent (%d)", conn_id, err);
}
