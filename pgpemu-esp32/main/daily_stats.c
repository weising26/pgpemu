#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "daily_stats.h"

#include "alerts.h"

static const char STATS_TAG[] = "daily_stats";
static const char NVS_NAMESPACE[] = "dstats";
static const char NVS_KEY[] = "v2";     // 8 accounts (phones 1-6)
static const char NVS_KEY_V1[] = "v1";  // 6 accounts (phones 1-4), read once and moved
#define V1_ACCOUNTS 6

// save at most this often while counting; a power cut loses at most this much
static const int64_t SAVE_PERIOD_US = 5LL * 60 * 1000000;
#define RTC_CLOCK_MAGIC 0x5c3a7d01u

typedef struct
{
    uint32_t day[STATS_DAYS]; // local day number held by each slot (day % STATS_DAYS), 0 = empty
    uint16_t count[STATS_DAYS][ALERT_ACCOUNT_COUNT][STAT_KINDS];
    uint16_t pending[ALERT_ACCOUNT_COUNT][STAT_KINDS]; // counted before the date was known
} stats_store_t;

static stats_store_t store;

// phone rows: which phone (Bluetooth name) each stats row belongs to
#define PHONE_ROWS (ALERT_ACCOUNT_COUNT - ALERT_ACC_LOCAL0)
typedef struct
{
    char name[PHONE_ROWS][ALERT_PHONE_NAME_LEN];
    uint32_t last_used[PHONE_ROWS]; // use counter, larger = seen more recently
    uint32_t counter;
} phone_rows_t;
static phone_rows_t phones;
static const char NVS_KEY_PHONES[] = "phones";
static int8_t slot_row[PHONE_ROWS]; // slot -> phone row, -1 = not known yet
static bool phones_dirty = false;
static bool tz_saved = false;
static int16_t saved_tz = 0;

typedef struct
{
    uint32_t day[STATS_DAYS];
    uint16_t count[STATS_DAYS][V1_ACCOUNTS][STAT_KINDS];
    uint16_t pending[V1_ACCOUNTS][STAT_KINDS];
} stats_store_v1_t;
static SemaphoreHandle_t lock = NULL;

static bool clock_known = false;
static int64_t local_offset_s = 0; // local time (s) = uptime (s) + offset

static bool dirty = false;
static bool save_soon = false;
static int64_t last_save_us = 0;

// survives a software restart (not a power cut), so the clock does too
static RTC_NOINIT_ATTR uint32_t rtc_magic;
static RTC_NOINIT_ATTR int64_t rtc_local_s;

static int64_t uptime_s()
{
    return esp_timer_get_time() / 1000000;
}

static uint32_t today()
{
    return (uint32_t)((uptime_s() + local_offset_s) / 86400);
}

// slot for a day, cleared if it held an older day
static int slot_for(uint32_t day)
{
    int s = day % STATS_DAYS;
    if (store.day[s] != day)
    {
        memset(store.count[s], 0, sizeof(store.count[s]));
        store.day[s] = day;
    }
    return s;
}

static void add(uint16_t *c, uint32_t n)
{
    uint32_t v = *c + n;
    *c = v > 0xffff ? 0xffff : (uint16_t)v;
}

static void save()
{
    stats_store_t copy;
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(&copy, &store, sizeof(copy));
    static phone_rows_t pcopy;
    bool save_phones = phones_dirty;
    memcpy(&pcopy, &phones, sizeof(pcopy));
    phones_dirty = false;
    dirty = false;
    save_soon = false;
    xSemaphoreGive(lock);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK)
    {
        err = nvs_set_blob(h, NVS_KEY, &copy, sizeof(copy));
        if (err == ESP_OK && save_phones)
            err = nvs_set_blob(h, NVS_KEY_PHONES, &pcopy, sizeof(pcopy));
        if (err == ESP_OK)
            err = nvs_commit(h);
        nvs_close(h);
    }
    last_save_us = esp_timer_get_time();
    if (err != ESP_OK)
    {
        ESP_LOGE(STATS_TAG, "save failed: %s", esp_err_to_name(err));
    }
}

static void on_shutdown()
{
    // esp_restart(): keep the clock and the latest counts
    if (clock_known)
    {
        rtc_local_s = uptime_s() + local_offset_s;
        rtc_magic = RTC_CLOCK_MAGIC;
    }
    if (dirty)
    {
        save();
    }
}

void daily_stats_init()
{
    if (lock)
        return;
    lock = xSemaphoreCreateMutex();
    memset(&store, 0, sizeof(store));
    memset(&phones, 0, sizeof(phones));
    memset(slot_row, -1, sizeof(slot_row));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
    {
        size_t len = sizeof(store);
        if (nvs_get_blob(h, NVS_KEY, &store, &len) != ESP_OK || len != sizeof(store))
        {
            memset(&store, 0, sizeof(store));
            // stats saved by firmware with 4 phone slots: move them over
            static stats_store_v1_t old;
            size_t old_len = sizeof(old);
            if (nvs_get_blob(h, NVS_KEY_V1, &old, &old_len) == ESP_OK && old_len == sizeof(old))
            {
                memcpy(store.day, old.day, sizeof(store.day));
                for (int d = 0; d < STATS_DAYS; d++)
                    for (int a = 0; a < V1_ACCOUNTS; a++)
                        memcpy(store.count[d][a], old.count[d][a], sizeof(store.count[d][a]));
                for (int a = 0; a < V1_ACCOUNTS; a++)
                    memcpy(store.pending[a], old.pending[a], sizeof(store.pending[a]));
                dirty = true; // saved under the new key on the next save
                ESP_LOGI(STATS_TAG, "moved stats from the 4-phone layout");
            }
        }
        if (nvs_get_i16(h, "tz", &saved_tz) == ESP_OK)
            tz_saved = true;
        size_t plen = sizeof(phones);
        if (nvs_get_blob(h, NVS_KEY_PHONES, &phones, &plen) != ESP_OK || plen != sizeof(phones))
            memset(&phones, 0, sizeof(phones));
        for (int i = 0; i < PHONE_ROWS; i++)
            phones.name[i][ALERT_PHONE_NAME_LEN - 1] = 0;
        nvs_close(h);
    }

    if (rtc_magic == RTC_CLOCK_MAGIC && esp_reset_reason() == ESP_RST_SW)
    {
        local_offset_s = rtc_local_s - uptime_s();
        clock_known = true;
        ESP_LOGI(STATS_TAG, "clock kept across restart, day %u", (unsigned)today());
    }
    rtc_magic = 0;

    esp_register_shutdown_handler(on_shutdown);
    ESP_LOGI(STATS_TAG, "ready (%s)", clock_known ? "clock known" : "waiting for the settings page to send the time");
}

// lock held: the stats row for this phone name (takes a row if needed)
static int row_for_name_locked(const char *name)
{
    int pick = -1;
    for (int i = 0; i < PHONE_ROWS; i++)
        if (phones.name[i][0] && strcmp(phones.name[i], name) == 0)
            pick = i;
    bool fresh = pick < 0;
    for (int i = 0; pick < 0 && i < PHONE_ROWS; i++)
        if (!phones.name[i][0])
            pick = i; // unused row (rows from before names keep their counts)
    if (pick < 0)
    {
        pick = 0; // all rows taken: the phone seen longest ago gives its row up
        for (int i = 1; i < PHONE_ROWS; i++)
            if (phones.last_used[i] < phones.last_used[pick])
                pick = i;
        int a = ALERT_ACC_LOCAL0 + pick;
        for (int d = 0; d < STATS_DAYS; d++)
            memset(store.count[d][a], 0, sizeof(store.count[d][a]));
        memset(store.pending[a], 0, sizeof(store.pending[a]));
        dirty = true;
        ESP_LOGI(STATS_TAG, "row %d: %s replaces %s", pick, name, phones.name[pick]);
    }
    if (fresh)
    {
        strncpy(phones.name[pick], name, ALERT_PHONE_NAME_LEN - 1);
        phones.name[pick][ALERT_PHONE_NAME_LEN - 1] = 0;
    }
    phones.last_used[pick] = ++phones.counter;
    phones_dirty = true;
    dirty = true;
    return pick;
}

void daily_stats_phone_named(int slot, const char *name)
{
    if (!lock || slot < 0 || slot >= PHONE_ROWS || !name || !name[0])
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    slot_row[slot] = (int8_t)row_for_name_locked(name);
    xSemaphoreGive(lock);
}

void daily_stats_phone_gone(int slot)
{
    if (!lock || slot < 0 || slot >= PHONE_ROWS)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    slot_row[slot] = -1;
    xSemaphoreGive(lock);
}

void daily_stats_count(int account, stat_event_t event)
{
    if (!lock || account < 0 || account >= ALERT_ACCOUNT_COUNT || event >= STAT_KINDS)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (account >= ALERT_ACC_LOCAL0)
    {
        int slot = account - ALERT_ACC_LOCAL0;
        if (slot_row[slot] < 0)
        {
            // name not read (yet): count it for "Phone <slot+1>"
            char fallback[ALERT_PHONE_NAME_LEN];
            snprintf(fallback, sizeof(fallback), "Phone %d", slot + 1);
            slot_row[slot] = (int8_t)row_for_name_locked(fallback);
        }
        account = ALERT_ACC_LOCAL0 + slot_row[slot];
    }
    if (clock_known)
        add(&store.count[slot_for(today())][account][event], 1);
    else
        add(&store.pending[account][event], 1);
    dirty = true;
    xSemaphoreGive(lock);
}

bool daily_stats_set_time(uint32_t epoch, int16_t tz_minutes)
{
    // 2024-01-01 .. 2100; UTC-14:00 .. UTC+14:00
    if (!lock || epoch < 1704067200u || epoch > 4102444800u || tz_minutes < -840 || tz_minutes > 840)
        return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    local_offset_s = (int64_t)epoch + (int64_t)tz_minutes * 60 - uptime_s();
    if (!tz_saved || tz_minutes != saved_tz)
    {
        // kept so the clock can come from the internet (ha_link) after a power cut
        nvs_handle_t h;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK)
        {
            nvs_set_i16(h, "tz", tz_minutes);
            nvs_commit(h);
            nvs_close(h);
        }
        saved_tz = tz_minutes;
        tz_saved = true;
    }
    bool was_known = clock_known;
    clock_known = true;

    int s = slot_for(today());
    bool had_pending = false;
    for (int a = 0; a < ALERT_ACCOUNT_COUNT; a++)
    {
        for (int k = 0; k < STAT_KINDS; k++)
        {
            if (store.pending[a][k])
            {
                add(&store.count[s][a][k], store.pending[a][k]);
                store.pending[a][k] = 0;
                had_pending = true;
            }
        }
    }
    if (had_pending)
    {
        dirty = true;
        save_soon = true;
    }
    uint32_t d = today();
    xSemaphoreGive(lock);

    if (!was_known || had_pending)
    {
        ESP_LOGI(STATS_TAG, "clock set from settings page: day %u, UTC%+d min%s", (unsigned)d, tz_minutes,
                 had_pending ? ", earlier counts added to today" : "");
    }
    return true;
}

bool daily_stats_clock_known()
{
    return clock_known;
}

bool daily_stats_saved_tz(int16_t *tz_minutes)
{
    if (tz_saved && tz_minutes)
        *tz_minutes = saved_tz;
    return tz_saved;
}

void daily_stats_reset()
{
    if (!lock)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    memset(&store, 0, sizeof(store));
    dirty = true;
    save_soon = true;
    xSemaphoreGive(lock);
    ESP_LOGW(STATS_TAG, "all daily stats cleared");
}

void daily_stats_tick()
{
    if (!lock || !dirty)
        return;
    if (save_soon || esp_timer_get_time() - last_save_us >= SAVE_PERIOD_US)
    {
        save();
    }
}

size_t daily_stats_describe(char *out, size_t len, uint8_t days_ago)
{
    if (!out || len == 0)
        return 0;
    out[0] = 0;
    if (!lock || days_ago >= STATS_DAYS)
        return 0;

    uint16_t rows[ALERT_ACCOUNT_COUNT][STAT_KINDS];
    char names[PHONE_ROWS][ALERT_PHONE_NAME_LEN];
    long day = -1, now_day = -1;
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(names, phones.name, sizeof(names));
    if (clock_known)
    {
        now_day = today();
        day = now_day - days_ago;
        int s = day % STATS_DAYS;
        if (store.day[s] == (uint32_t)day)
            memcpy(rows, store.count[s], sizeof(rows));
        else
            memset(rows, 0, sizeof(rows));
    }
    else if (days_ago == 0)
    {
        memcpy(rows, store.pending, sizeof(rows));
    }
    else
    {
        memset(rows, 0, sizeof(rows));
    }
    xSemaphoreGive(lock);

    size_t n = 0;
    int w = snprintf(out, len, "day,%ld,%d,%ld\n", day, clock_known ? 1 : 0, now_day);
    if (w < 0 || (size_t)w >= len)
        return 0;
    n = w;
    for (int a = 0; a < ALERT_ACCOUNT_COUNT; a++)
    {
        w = snprintf(out + n, len - n, "%d,%u,%u,%u,%u,%u,%u,%s\n", a,
                     rows[a][STAT_CAUGHT], rows[a][STAT_FLED], rows[a][STAT_SPUN],
                     rows[a][STAT_BOX_FULL], rows[a][STAT_NO_BALLS], rows[a][STAT_BAG_FULL],
                     a >= ALERT_ACC_LOCAL0 ? names[a - ALERT_ACC_LOCAL0] : "");
        if (w < 0 || (size_t)w >= len - n)
            break;
        n += w;
    }
    return n;
}
