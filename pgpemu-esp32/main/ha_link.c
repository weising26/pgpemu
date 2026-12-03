#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_sntp.h"
#include "mqtt_client.h"
#include <time.h>
#include "nvs.h"

#include "alerts.h"
#include "daily_stats.h"
#include "event_log.h"
#include "ha_link.h"

static const char *TAG = "ha_link";
static const char NVS_NS[] = "halink";
#define BASE "gohub"

typedef struct
{
    uint8_t enabled;
    char ssid[33];
    char wifi_pass[65];
    char broker[97];
    char user[33];
    char mqtt_pass[65];
} ha_config_t;

static ha_config_t cfg;     // saved / in use
static ha_config_t pending; // being edited by the settings page

// away from home (settings v11), a separate NVS blob so the first one keeps
// its size
typedef struct
{
    char hot_ssid[33];
    char hot_pass[65];
    char am_to[65];
    char am_secret[129];
    char am_device[33];
    uint8_t am_mode; // 0 off, 1 when Home Assistant isn't reachable, 2 always
} ha_config2_t;
static ha_config2_t cfg2, pending2;
static int net_index = 0;   // 0 home WiFi, 1 hotspot
static int net_fails = 0;   // failed tries on the current network
static char am_last[40] = "";
static uint8_t hot_on = 1, pending_hot_on = 1; // use the hotspot (NVS "hoton")
// away from home the network isn't there: after 5 quick tries, wait 30 s,
// 1, 2, 4 then every 5 min between tries, so the radio isn't searching nonstop
static int retry_count = 0;
static volatile TickType_t reconnect_at = 0;
static volatile bool reconnect_pending = false;
static SemaphoreHandle_t lock = NULL;
static QueueHandle_t events = NULL;

static bool wifi_inited = false;
static bool wifi_up = false;
static bool mqtt_up = false;
static char ip_text[16] = "";
static esp_mqtt_client_handle_t mqtt = NULL;
static volatile bool restart_request = false;
static volatile bool publish_discovery = false;
static char dev_id[20] = "gohub";
static bool sntp_started = false;

// internet time: the daily stats need the date, which the hub otherwise only
// gets when a settings page connects
static void time_synced(struct timeval *tv)
{
    int16_t tz;
    if (!daily_stats_saved_tz(&tz))
        return; // no time zone known yet: wait for the settings page
    bool was_known = daily_stats_clock_known();
    if (daily_stats_set_time((uint32_t)tv->tv_sec, tz) && !was_known)
        event_log_add("Clock set from the internet");
}

// ---------- settings

static void load_config()
{
    memset(&cfg, 0, sizeof(cfg));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK)
    {
        size_t len = sizeof(cfg);
        if (nvs_get_blob(h, "cfg", &cfg, &len) != ESP_OK || len != sizeof(cfg))
            memset(&cfg, 0, sizeof(cfg));
        nvs_close(h);
    }
    cfg.ssid[sizeof(cfg.ssid) - 1] = cfg.wifi_pass[sizeof(cfg.wifi_pass) - 1] = 0;
    cfg.broker[sizeof(cfg.broker) - 1] = cfg.user[sizeof(cfg.user) - 1] = cfg.mqtt_pass[sizeof(cfg.mqtt_pass) - 1] = 0;
    pending = cfg;

    memset(&cfg2, 0, sizeof(cfg2));
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK)
    {
        size_t len = sizeof(cfg2);
        if (nvs_get_blob(h, "cfg2", &cfg2, &len) != ESP_OK || len != sizeof(cfg2))
            memset(&cfg2, 0, sizeof(cfg2));
        nvs_close(h);
    }
    cfg2.hot_ssid[sizeof(cfg2.hot_ssid) - 1] = cfg2.hot_pass[sizeof(cfg2.hot_pass) - 1] = 0;
    cfg2.am_to[sizeof(cfg2.am_to) - 1] = cfg2.am_secret[sizeof(cfg2.am_secret) - 1] = 0;
    cfg2.am_device[sizeof(cfg2.am_device) - 1] = 0;
    pending2 = cfg2;
    uint8_t v = 1;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK)
    {
        if (nvs_get_u8(h, "hoton", &v) != ESP_OK)
            v = 1;
        nvs_close(h);
    }
    hot_on = pending_hot_on = v ? 1 : 0;
}

static bool save_config()
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK)
    {
        err = nvs_set_blob(h, "cfg", &cfg, sizeof(cfg));
        if (err == ESP_OK)
            err = nvs_set_blob(h, "cfg2", &cfg2, sizeof(cfg2));
        if (err == ESP_OK)
            err = nvs_set_u8(h, "hoton", hot_on);
        if (err == ESP_OK)
            err = nvs_commit(h);
        nvs_close(h);
    }
    return err == ESP_OK;
}

static bool copy_field(char *dst, size_t dst_len, const uint8_t *v, uint16_t len)
{
    if (len >= dst_len)
        return false;
    for (uint16_t i = 0; i < len; i++)
        if (v[i] < 0x20 || v[i] > 0x7e)
            return false;
    memcpy(dst, v, len);
    dst[len] = 0;
    return true;
}

bool ha_link_set_field(const uint8_t *v, uint16_t len)
{
    if (!lock || len < 1)
        return false;
    const uint8_t *val = v + 1;
    uint16_t vlen = len - 1;
    bool ok = true;
    xSemaphoreTake(lock, portMAX_DELAY);
    switch (v[0])
    {
    case HA_FIELD_SSID:
        ok = copy_field(pending.ssid, sizeof(pending.ssid), val, vlen);
        break;
    case HA_FIELD_WIFI_PASS:
        ok = copy_field(pending.wifi_pass, sizeof(pending.wifi_pass), val, vlen);
        break;
    case HA_FIELD_BROKER:
        ok = copy_field(pending.broker, sizeof(pending.broker), val, vlen) &&
             (vlen == 0 || strncmp(pending.broker, "mqtt://", 7) == 0);
        break;
    case HA_FIELD_MQTT_USER:
        ok = copy_field(pending.user, sizeof(pending.user), val, vlen);
        break;
    case HA_FIELD_MQTT_PASS:
        ok = copy_field(pending.mqtt_pass, sizeof(pending.mqtt_pass), val, vlen);
        break;
    case HA_FIELD_HOTSPOT_SSID:
        ok = copy_field(pending2.hot_ssid, sizeof(pending2.hot_ssid), val, vlen);
        break;
    case HA_FIELD_HOTSPOT_PASS:
        ok = copy_field(pending2.hot_pass, sizeof(pending2.hot_pass), val, vlen);
        break;
    case HA_FIELD_AUTOMATE_TO:
        ok = copy_field(pending2.am_to, sizeof(pending2.am_to), val, vlen);
        break;
    case HA_FIELD_AUTOMATE_SECRET:
        ok = copy_field(pending2.am_secret, sizeof(pending2.am_secret), val, vlen);
        break;
    case HA_FIELD_AUTOMATE_DEVICE:
        ok = copy_field(pending2.am_device, sizeof(pending2.am_device), val, vlen);
        break;
    case HA_FIELD_AUTOMATE_MODE:
        ok = vlen == 1 && val[0] >= '0' && val[0] <= '2';
        if (ok)
            pending2.am_mode = val[0] - '0';
        break;
    case HA_FIELD_HOTSPOT_ON:
        ok = vlen == 1 && (val[0] == '0' || val[0] == '1');
        if (ok)
            pending_hot_on = val[0] == '1';
        break;
    case HA_FIELD_ENABLE:
        pending.enabled = vlen >= 1 && val[0] == '1';
        cfg = pending;
        cfg2 = pending2;
        hot_on = pending_hot_on;
        ok = save_config();
        restart_request = true; // the link task reconnects with the new settings
        break;
    default:
        ok = false;
    }
    if (!ok)
    {
        pending = cfg; // drop a half-edited set
        pending2 = cfg2;
        pending_hot_on = hot_on;
    }
    xSemaphoreGive(lock);
    return ok;
}

size_t ha_link_describe(char *out, size_t len)
{
    if (!out || !len)
        return 0;
    if (!lock)
    {
        out[0] = 0;
        return 0;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    int n = snprintf(out, len, "enabled=%d;ssid=%s;broker=%s;user=%s;wifi_pass_set=%d;mqtt_pass_set=%d;wifi=%s;ip=%s;mqtt=%s;"
                               "hotspot=%s;hotspot_on=%d;hotspot_pass_set=%d;net=%s;am_to=%s;am_secret_set=%d;am_device=%s;am_mode=%d;am_last=%s",
                     cfg.enabled, cfg.ssid, cfg.broker, cfg.user, cfg.wifi_pass[0] != 0, cfg.mqtt_pass[0] != 0,
                     !cfg.enabled ? "off" : wifi_up ? "connected" : "connecting", ip_text,
                     !cfg.enabled || !cfg.broker[0] ? "off" : mqtt_up ? "connected" : "connecting",
                     cfg2.hot_ssid, hot_on, cfg2.hot_pass[0] != 0, net_index ? "hotspot" : "home", cfg2.am_to,
                     cfg2.am_secret[0] != 0, cfg2.am_device, cfg2.am_mode, am_last);
    xSemaphoreGive(lock);
    return n < 0 ? 0 : ((size_t)n >= len ? len - 1 : (size_t)n);
}

// ---------- events to Home Assistant

void ha_link_event(const char *text)
{
    // queued whenever there is WiFi: Home Assistant and/or Automate take it
    if (!events || !wifi_up)
        return;
    char item[EVENT_TEXT_LEN];
    strncpy(item, text, sizeof(item) - 1);
    item[sizeof(item) - 1] = 0;
    xQueueSend(events, item, 0); // full: drop
}

const char *ha_link_event_type(const char *t);
static const char *event_type(const char *t)
{
    return ha_link_event_type(t);
}

const char *ha_link_event_type(const char *t)
{
    if (strstr(t, "cleared") || strstr(t, "not seen"))
        return "info";
    if (strstr(t, "battery low"))
        return "battery";
    if (strstr(t, "storage full") || strstr(t, "bag full") || strstr(t, "out of Poke"))
        return "problem";
    if (strstr(t, "disconnected") || strstr(t, "left the game") || strstr(t, "no signal"))
        return "disconnect";
    return "info";
}

static void json_str(char *out, size_t len, const char *s)
{
    size_t n = 0;
    for (; *s && n + 2 < len; s++)
    {
        if (*s == '"' || *s == '\\')
            out[n++] = '\\';
        out[n++] = *s;
    }
    out[n] = 0;
}

// ---------- state JSON from the alert list and today's stats

typedef struct
{
    char name[ALERT_PHONE_NAME_LEN];
    int state; // 0 = not shown
    char problems[40];
    bool acked, disc;
    unsigned bat;
    unsigned caught, fled, spun;
} row_t;

static const char *state_text(const row_t *r)
{
    switch (r->state)
    {
    case 1:
        return "ok";
    case 2:
        return "not in game";
    case 3:
        return "no signal";
    case 4:
        return "disconnected";
    case 5:
        return "waiting";
    default:
        return "unused";
    }
}

static void problems_text(const char *codes, char *out, size_t len)
{
    out[0] = 0;
    if (!strcmp(codes, "NONE"))
        return;
    if (strstr(codes, "BOX_FULL"))
        strncat(out, "storage full", len - strlen(out) - 1);
    if (strstr(codes, "NO_BALLS"))
        strncat(out, out[0] ? " + out of balls" : "out of balls", len - strlen(out) - 1);
    if (strstr(codes, "BAG_FULL"))
        strncat(out, out[0] ? " + item bag full" : "item bag full", len - strlen(out) - 1);
}

static size_t build_state(char *out, size_t len)
{
    static row_t rows[ALERT_ACCOUNT_COUNT];
    static char text[512];
    memset(rows, 0, sizeof(rows));

    alerts_describe(text, sizeof(text));
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
    {
        char *f[8] = {0};
        int k = 0;
        for (char *p = line; k < 8; k++)
        {
            f[k] = p;
            char *c = strchr(p, ',');
            if (!c)
                break;
            *c = 0;
            p = c + 1;
        }
        int i = atoi(f[0]);
        if (i < 0 || i >= ALERT_ACCOUNT_COUNT || !f[2])
            continue;
        row_t *r = &rows[i];
        strncpy(r->name, f[1] ? f[1] : "", sizeof(r->name) - 1);
        r->state = atoi(f[2]);
        strncpy(r->problems, f[3] ? f[3] : "NONE", sizeof(r->problems) - 1);
        r->acked = f[4] && f[4][0] == '1';
        r->disc = f[6] && f[6][0] == '1';
        r->bat = f[7] ? (unsigned)atoi(f[7]) : 0;
    }

    // Plus+ rows match by index; phone stats rows follow the phone (by name),
    // not the slot, so a phone row takes the counts of the stats row named like it
    daily_stats_describe(text, sizeof(text), 0);
    bool head = true;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
    {
        if (head)
        {
            head = false;
            continue;
        }
        unsigned i, c, fl, s;
        if (sscanf(line, "%u,%u,%u,%u", &i, &c, &fl, &s) != 4 || i >= ALERT_ACCOUNT_COUNT)
            continue;
        if (i < ALERT_ACC_LOCAL0)
        {
            rows[i].caught = c;
            rows[i].fled = fl;
            rows[i].spun = s;
            continue;
        }
        const char *name = line;
        for (int commas = 0; *name && commas < 7; name++)
            if (*name == ',')
                commas++;
        if (!*name)
            continue; // row not used by a phone yet
        for (int r = ALERT_ACC_LOCAL0; r < ALERT_ACCOUNT_COUNT; r++)
        {
            if (rows[r].state && !strcmp(rows[r].name, name))
            {
                rows[r].caught = c;
                rows[r].fled = fl;
                rows[r].spun = s;
            }
        }
    }

    int n = snprintf(out, len, "{\"rows\":[");
    for (int i = 0; i < ALERT_ACCOUNT_COUNT && n > 0 && (size_t)n < len; i++)
    {
        const row_t *r = &rows[i];
        char name[2 * ALERT_PHONE_NAME_LEN], probs[48];
        json_str(name, sizeof(name), r->name);
        problems_text(r->problems, probs, sizeof(probs));
        bool dropped = r->state == 3 || r->state == 4;
        bool problem = probs[0] && !dropped;
        const char *status = problem ? probs : state_text(r);
        char bat[12];
        if (r->bat)
            snprintf(bat, sizeof(bat), "%u.%02u", r->bat / 1000, (r->bat % 1000) / 10);
        else
            strcpy(bat, "null");
        n += snprintf(out + n, len - n,
                      "%s{\"name\":\"%s\",\"status\":\"%s\",\"problem\":%s,\"alert\":%s,\"battery\":%s,"
                      "\"caught\":%u,\"fled\":%u,\"spun\":%u}",
                      i ? "," : "", name, status, problem ? "true" : "false",
                      (problem && !r->acked) || r->disc ? "true" : "false", bat,
                      r->caught, r->fled, r->spun);
    }
    if (n > 0 && (size_t)n < len)
        n += snprintf(out + n, len - n, "]}");
    return n < 0 || (size_t)n >= len ? 0 : (size_t)n;
}

// ---------- discovery

static void publish(const char *topic, const char *payload, bool retain)
{
    if (mqtt)
        esp_mqtt_client_publish(mqtt, topic, payload, 0, 1, retain);
}

static void discovery()
{
    static char topic[96], payload[640], dev[160];
    snprintf(dev, sizeof(dev),
             "\"dev\":{\"ids\":[\"%s\"],\"name\":\"GO Plus Hub\",\"mf\":\"DIY\",\"mdl\":\"XIAO ESP32-S3 pgpemu alert hub\"},"
             "\"avty_t\":\"" BASE "/status\"",
             dev_id);
    static const char *const LABELS[ALERT_ACCOUNT_COUNT] = {"Plus+ 1", "Plus+ 2", "Phone 1", "Phone 2",
                                                            "Phone 3", "Phone 4", "Phone 5", "Phone 6"};
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
    {
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/row%d_status/config", dev_id, i);
        snprintf(payload, sizeof(payload),
                 "{\"name\":\"%s status\",\"uniq_id\":\"%s_row%d_status\",\"stat_t\":\"" BASE "/state\","
                 "\"val_tpl\":\"{{ value_json.rows[%d].status }}\",\"json_attr_t\":\"" BASE "/state\","
                 "\"json_attr_tpl\":\"{{ value_json.rows[%d] | tojson }}\",\"ic\":\"mdi:pokeball\",%s}",
                 LABELS[i], dev_id, i, i, i, dev);
        publish(topic, payload, true);

        snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/row%d_alert/config", dev_id, i);
        snprintf(payload, sizeof(payload),
                 "{\"name\":\"%s alert\",\"uniq_id\":\"%s_row%d_alert\",\"stat_t\":\"" BASE "/state\","
                 "\"val_tpl\":\"{{ 'ON' if value_json.rows[%d].alert else 'OFF' }}\",\"dev_cla\":\"problem\",%s}",
                 LABELS[i], dev_id, i, i, dev);
        publish(topic, payload, true);

        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/row%d_caught/config", dev_id, i);
        snprintf(payload, sizeof(payload),
                 "{\"name\":\"%s caught today\",\"uniq_id\":\"%s_row%d_caught\",\"stat_t\":\"" BASE "/state\","
                 "\"val_tpl\":\"{{ value_json.rows[%d].caught }}\",\"stat_cla\":\"total\",\"ic\":\"mdi:counter\",%s}",
                 LABELS[i], dev_id, i, i, dev);
        publish(topic, payload, true);

        if (i < ALERT_ACC_LOCAL0)
        {
            snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/row%d_battery/config", dev_id, i);
            snprintf(payload, sizeof(payload),
                     "{\"name\":\"%s battery\",\"uniq_id\":\"%s_row%d_battery\",\"stat_t\":\"" BASE "/state\","
                     "\"val_tpl\":\"{{ value_json.rows[%d].battery }}\",\"dev_cla\":\"voltage\",\"unit_of_meas\":\"V\","
                     "\"stat_cla\":\"measurement\",%s}",
                     LABELS[i], dev_id, i, i, dev);
            publish(topic, payload, true);
        }
    }
    snprintf(topic, sizeof(topic), "homeassistant/event/%s/events/config", dev_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Hub event\",\"uniq_id\":\"%s_events\",\"stat_t\":\"" BASE "/event\","
             "\"evt_typ\":[\"problem\",\"battery\",\"disconnect\",\"info\"],%s}",
             dev_id, dev);
    publish(topic, payload, true);

    snprintf(topic, sizeof(topic), "homeassistant/button/%s/ack/config", dev_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Stop buzzing\",\"uniq_id\":\"%s_ack\",\"cmd_t\":\"" BASE "/cmd/ack\",\"ic\":\"mdi:vibrate-off\",%s}",
             dev_id, dev);
    publish(topic, payload, true);
    ESP_LOGI(TAG, "Home Assistant discovery sent");
}

// ---------- WiFi and MQTT

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    switch ((esp_mqtt_event_id_t)id)
    {
    case MQTT_EVENT_CONNECTED:
        mqtt_up = true;
        esp_mqtt_client_publish(mqtt, BASE "/status", "online", 0, 1, true);
        esp_mqtt_client_subscribe(mqtt, BASE "/cmd/#", 1);
        publish_discovery = true;
        event_log_add("Home Assistant: MQTT connected");
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (mqtt_up)
            event_log_add("Home Assistant: MQTT disconnected");
        mqtt_up = false;
        break;
    case MQTT_EVENT_DATA:
        if (e->topic_len == (int)strlen(BASE "/cmd/ack") && !strncmp(e->topic, BASE "/cmd/ack", e->topic_len))
        {
            alerts_ack_all();
            event_log_add("Alerts acknowledged from Home Assistant");
        }
        break;
    default:
        break;
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
    {
        if (wifi_up)
            event_log_add("WiFi disconnected");
        wifi_up = false;
        ip_text[0] = 0;
        if (!cfg.enabled)
            return;
        // two networks (home, then the phone hotspot): after 3 failed tries
        // on one, try the other
        if (++net_fails >= 3 && cfg.ssid[0] && cfg2.hot_ssid[0] && hot_on)
        {
            net_fails = 0;
            net_index = !net_index;
            wifi_config_t w = {0};
            strncpy((char *)w.sta.ssid, net_index ? cfg2.hot_ssid : cfg.ssid, sizeof(w.sta.ssid));
            strncpy((char *)w.sta.password, net_index ? cfg2.hot_pass : cfg.wifi_pass, sizeof(w.sta.password));
            esp_wifi_set_config(WIFI_IF_STA, &w);
        }
        if (++retry_count <= 5)
        {
            esp_wifi_connect();
        }
        else
        {
            int step = retry_count - 6; // 0, 1, 2, ...
            uint32_t wait_s = step >= 4 ? 300 : 30u << step;
            if (wait_s > 300)
                wait_s = 300;
            reconnect_at = xTaskGetTickCount() + pdMS_TO_TICKS(wait_s * 1000);
            reconnect_pending = true;
            if (retry_count == 6)
                event_log_add("WiFi not found: trying less often");
        }
    }
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *ev = data;
        snprintf(ip_text, sizeof(ip_text), IPSTR, IP2STR(&ev->ip_info.ip));
        wifi_up = true;
        net_fails = 0;
        retry_count = 0;
        reconnect_pending = false;
        event_log_add("%s connected %s", net_index ? "Hotspot" : "WiFi", ip_text);
        if (!sntp_started)
        {
            sntp_setoperatingmode(SNTP_OPMODE_POLL);
            sntp_setservername(0, "pool.ntp.org");
            sntp_set_time_sync_notification_cb(time_synced);
            sntp_init();
            sntp_started = true;
        }
    }
}

static void stop_all()
{
    if (mqtt)
    {
        if (mqtt_up)
            esp_mqtt_client_publish(mqtt, BASE "/status", "offline", 0, 1, true);
        esp_mqtt_client_stop(mqtt);
        esp_mqtt_client_destroy(mqtt);
        mqtt = NULL;
    }
    mqtt_up = false;
    if (wifi_inited)
    {
        esp_wifi_disconnect();
        esp_wifi_stop();
    }
    wifi_up = false;
    ip_text[0] = 0;
}

static void start_all()
{
    if (!cfg.enabled || (!cfg.ssid[0] && !cfg2.hot_ssid[0]))
        return;
    if (!wifi_inited)
    {
        esp_netif_init();
        esp_err_t err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGE(TAG, "event loop failed: %d", err);
            return;
        }
        esp_netif_create_default_wifi_sta();
        wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
        if (esp_wifi_init(&wc) != ESP_OK)
        {
            ESP_LOGE(TAG, "WiFi init failed");
            return;
        }
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_wifi_set_mode(WIFI_MODE_STA);
        // Bluetooth (the phones and Plus+ game) comes first
        esp_coex_preference_set(ESP_COEX_PREFER_BT);
        wifi_inited = true;
    }
    if (!cfg.ssid[0] && (!cfg2.hot_ssid[0] || !hot_on))
        return;
    net_index = cfg.ssid[0] ? 0 : 1; // home first
    net_fails = 0;
    retry_count = 0;
    reconnect_pending = false;
    wifi_config_t w = {0};
    strncpy((char *)w.sta.ssid, net_index ? cfg2.hot_ssid : cfg.ssid, sizeof(w.sta.ssid));
    strncpy((char *)w.sta.password, net_index ? cfg2.hot_pass : cfg.wifi_pass, sizeof(w.sta.password));
    esp_wifi_set_config(WIFI_IF_STA, &w);
    esp_wifi_start();
    esp_wifi_connect();
    if (!cfg.broker[0])
    {
        event_log_add("WiFi link starting (no MQTT broker)");
        return; // WiFi for Automate only
    }

    esp_mqtt_client_config_t mc = {
        .uri = cfg.broker,
        .username = cfg.user[0] ? cfg.user : NULL,
        .password = cfg.mqtt_pass[0] ? cfg.mqtt_pass : NULL,
        .client_id = dev_id,
        .lwt_topic = BASE "/status",
        .lwt_msg = "offline",
        .lwt_qos = 1,
        .lwt_retain = 1,
        .keepalive = 60,
        .buffer_size = 2048,
    };
    mqtt = esp_mqtt_client_init(&mc);
    if (mqtt)
    {
        esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL);
        esp_mqtt_client_start(mqtt); // retries until WiFi and the broker answer
    }
    event_log_add("Home Assistant link starting");
}

// ---------- Automate (LlamaLab cloud message)

static void url_append(char *out, size_t len, const char *key, const char *val)
{
    size_t n = strlen(out);
    n += snprintf(out + n, len > n ? len - n : 0, "%s%s=", n ? "&" : "", key);
    for (; *val && n + 4 < len; val++)
    {
        unsigned char c = (unsigned char)*val;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out[n++] = c;
        else
            n += snprintf(out + n, len - n, "%%%02X", c);
    }
    out[n < len ? n : len - 1] = 0;
}

// one HTTPS POST to https://llamalab.com/automate/cloud/message (webform);
// the "Cloud message receive" block in Automate gets the text as Payload
static void automate_send(const char *text)
{
    static char body[1200];
    body[0] = 0;
    url_append(body, sizeof(body), "secret", cfg2.am_secret);
    url_append(body, sizeof(body), "to", cfg2.am_to);
    if (cfg2.am_device[0])
        url_append(body, sizeof(body), "device", cfg2.am_device);
    url_append(body, sizeof(body), "priority", "high");
    url_append(body, sizeof(body), "payload", text);

    esp_http_client_config_t hc = {
        .url = "https://llamalab.com/automate/cloud/message",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c)
        return;
    esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_post_field(c, body, strlen(body));
    esp_err_t err = esp_http_client_perform(c);
    int status = err == ESP_OK ? esp_http_client_get_status_code(c) : 0;
    esp_http_client_cleanup(c);
    if (err == ESP_OK && status == 200)
        snprintf(am_last, sizeof(am_last), "sent");
    else if (err == ESP_OK)
        snprintf(am_last, sizeof(am_last), "refused (HTTP %d)", status);
    else
        snprintf(am_last, sizeof(am_last), "no connection");
    ESP_LOGI(TAG, "Automate message: %s", am_last);
}

static void link_task(void *arg)
{
    static char state[1400], last[1400];
    TickType_t last_pub = 0;
    char ev[EVENT_TEXT_LEN];
    xSemaphoreTake(lock, portMAX_DELAY);
    start_all();
    xSemaphoreGive(lock);
    while (true)
    {
        if (reconnect_pending && (int32_t)(xTaskGetTickCount() - reconnect_at) >= 0)
        {
            reconnect_pending = false;
            if (cfg.enabled && !wifi_up)
                esp_wifi_connect();
        }
        if (restart_request)
        {
            restart_request = false;
            xSemaphoreTake(lock, portMAX_DELAY);
            stop_all();
            start_all();
            xSemaphoreGive(lock);
            last[0] = 0;
        }
        // events: to Home Assistant when connected; problems, battery and
        // disconnects also to Automate (when Home Assistant isn't reachable,
        // or always), several at once in one message
        static char am_text[600];
        am_text[0] = 0;
        while (xQueueReceive(events, ev, 0) == pdTRUE)
        {
            if (mqtt_up)
            {
                char text[2 * EVENT_TEXT_LEN], payload[160];
                json_str(text, sizeof(text), ev);
                snprintf(payload, sizeof(payload), "{\"event_type\":\"%s\",\"text\":\"%s\"}", event_type(ev), text);
                publish(BASE "/event", payload, false);
            }
            if (strcmp(event_type(ev), "info") != 0 && strlen(am_text) + strlen(ev) + 2 < sizeof(am_text))
            {
                if (am_text[0])
                    strcat(am_text, "\n");
                strcat(am_text, ev);
            }
        }
        if (am_text[0] && wifi_up && cfg2.am_mode && cfg2.am_secret[0] && cfg2.am_to[0] &&
            (cfg2.am_mode == 2 || !mqtt_up))
        {
            automate_send(am_text);
        }

        if (mqtt_up)
        {
            if (publish_discovery)
            {
                publish_discovery = false;
                discovery();
                last[0] = 0;
            }
            TickType_t now = xTaskGetTickCount();
            size_t n = build_state(state, sizeof(state));
            if (n && (strcmp(state, last) != 0 || now - last_pub >= pdMS_TO_TICKS(60000)))
            {
                publish(BASE "/state", state, true);
                strcpy(last, state);
                last_pub = now;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void ha_link_init()
{
    if (lock)
        return;
    lock = xSemaphoreCreateMutex();
    events = xQueueCreate(16, EVENT_TEXT_LEN);
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK)
        snprintf(dev_id, sizeof(dev_id), "gohub_%02x%02x%02x", mac[3], mac[4], mac[5]);
    load_config();
    xTaskCreate(link_task, "ha_link", 10240, NULL, 4, NULL); // HTTPS (Automate) needs the room
}
