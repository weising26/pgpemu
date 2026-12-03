#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "event_log.h"
#include "ha_link.h"
#include "pgp_settings_service.h"

static const char TAG[] = "event_log";

typedef struct
{
    uint32_t t_s;
    char text[EVENT_TEXT_LEN];
} event_t;

static event_t events[EVENT_LOG_SIZE];
static uint32_t total = 0; // events ever added; newest is at (total - 1) % SIZE
static SemaphoreHandle_t lock = NULL;

static uint32_t uptime_s()
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

void event_log_init()
{
    if (!lock)
        lock = xSemaphoreCreateMutex();
}

void event_log_add(const char *fmt, ...)
{
    if (!lock)
        return;
    char text[EVENT_TEXT_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    // one line per event on the page: no newlines or commas inside
    for (char *c = text; *c; c++)
    {
        if (*c == '\n' || *c == '\r')
            *c = ' ';
        else if (*c == ',')
            *c = ';';
    }
    if (xSemaphoreTake(lock, pdMS_TO_TICKS(50)) != pdTRUE)
        return;
    event_t *e = &events[total % EVENT_LOG_SIZE];
    e->t_s = uptime_s();
    strcpy(e->text, text);
    total++;
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "%s", text);
    ha_link_event(text);            // also to Home Assistant when connected
    pgp_settings_alert_event(text); // and to Bluetooth listeners (Automate)
}

size_t event_log_describe(char *out, size_t len, uint8_t skip)
{
    if (!out || len == 0)
        return 0;
    out[0] = 0;
    if (!lock)
        return 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    uint32_t have = total < EVENT_LOG_SIZE ? total : EVENT_LOG_SIZE;
    int n = snprintf(out, len, "now,%u,%u\n", (unsigned)uptime_s(), (unsigned)total);
    for (uint32_t i = skip; n > 0 && (size_t)n < len && i < have; i++)
    {
        const event_t *e = &events[(total - 1 - i) % EVENT_LOG_SIZE];
        int w = snprintf(out + n, len - n, "%u,%s\n", (unsigned)e->t_s, e->text);
        if (w < 0 || (size_t)w >= len - n)
            break; // the page asks again with a larger skip for older events
        n += w;
    }
    xSemaphoreGive(lock);
    return n < 0 ? 0 : (size_t)n;
}
