#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "alert_link.h"

#include "alerts.h"
#include "daily_stats.h"
#include "event_log.h"

static const char LINK_TAG[] = "alert_link";
static const int ALERT_LINE_MAX = 48;

typedef struct
{
    uart_port_t port;
    int account;
} link_t;

static link_t links[2];

void alert_link_handle_line(int account, const char *line)
{
    // "A1 HB 1" / "A1 EV BOX_FULL"
    if (strncmp(line, "A1 ", 3) != 0)
    {
        return; // noise, or a boot message from the Plus+
    }
    const char *kind = line + 3;
    if (strncmp(kind, "HB ", 3) == 0)
    {
        alerts_remote_heartbeat(account, kind[3] == '1');
    }
    else if (strncmp(kind, "NAME", 4) == 0 && (kind[4] == ' ' || kind[4] == 0))
    {
        // the board's name from its settings page; empty = none
        const char *name = kind[4] ? kind + 5 : "";
        char clean[ALERT_PHONE_NAME_LEN];
        size_t n = 0;
        for (; *name && n + 1 < sizeof(clean); name++)
            clean[n++] = (*name == ',' || *name < 0x20 || *name > 0x7e) ? ' ' : *name;
        while (n > 0 && clean[n - 1] == ' ')
            n--;
        clean[n] = 0;
        alerts_set_phone_name(account, clean);
    }
    else if (strncmp(kind, "RAW ", 4) == 0)
    {
        // the light pattern behind the Plus+'s last problem, for checking
        event_log_add("Plus+ %d light: %.24s", account + 1, kind + 4);
    }
    else if (strncmp(kind, "BAT ", 4) == 0)
    {
        alerts_remote_battery(account, (uint16_t)atoi(kind + 4));
    }
    else if (strncmp(kind, "OFF", 3) == 0)
    {
        alerts_remote_off(account);
    }
    else if (strcmp(kind, "EV MOVE") == 0)
    {
        // the Plus+ moved (Sense motion sensor): wake the screen, at most every
        // 5 min. Says nothing about the game, so it is not a heartbeat.
        alerts_wake_motion(account);
    }
    else if (strncmp(kind, "EV ", 3) == 0)
    {
        const char *ev = kind + 3;
        alert_problem_t problem = alerts_problem_from_code(ev);
        if (problem != ALERT_NONE)
        {
            alerts_report_problem(account, problem);
            daily_stats_count(account, problem == ALERT_BOX_FULL   ? STAT_BOX_FULL
                                       : problem == ALERT_NO_BALLS ? STAT_NO_BALLS
                                                                   : STAT_BAG_FULL);
        }
        else if (strcmp(ev, "CAUGHT") == 0 || strcmp(ev, "FLED") == 0 || strcmp(ev, "ITEMS") == 0)
        {
            alerts_report_success(account, ev[0] == 'C' ? ALERT_OK_CAUGHT : ev[0] == 'F' ? ALERT_OK_FLED : ALERT_OK_SPUN);
            daily_stats_count(account, ev[0] == 'C' ? STAT_CAUGHT : ev[0] == 'F' ? STAT_FLED : STAT_SPUN);
        }
        // any event also proves the board is alive and in game
        alerts_remote_heartbeat(account, true);
        ESP_LOGI(LINK_TAG, "Plus+ %d: %s", account + 1, ev);
    }
}

static void link_task(void *arg)
{
    link_t *link = (link_t *)arg;
    char line[ALERT_LINE_MAX];
    int pos = 0;
    uint8_t c;

    while (true)
    {
        if (uart_read_bytes(link->port, &c, 1, portMAX_DELAY) != 1)
        {
            continue;
        }
        if (c == '\n' || c == '\r')
        {
            if (pos > 0)
            {
                line[pos] = 0;
                alert_link_handle_line(link->account, line);
            }
            pos = 0;
        }
        else if (c >= 0x20 && c < 0x7f && pos < ALERT_LINE_MAX - 1)
        {
            line[pos++] = (char)c;
        }
        else
        {
            pos = 0; // garbage (e.g. the other board powering up): drop the line
        }
    }
}

static void start_link(int index, uart_port_t port, int rx_gpio, int account)
{
    if (rx_gpio < 0)
    {
        return;
    }
    uart_config_t cfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_APB,
    };
    if (uart_driver_install(port, 512, 0, 0, NULL, 0) != ESP_OK ||
        uart_param_config(port, &cfg) != ESP_OK ||
        uart_set_pin(port, UART_PIN_NO_CHANGE, rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK)
    {
        ESP_LOGE(LINK_TAG, "UART%d setup on GPIO%d failed", port, rx_gpio);
        return;
    }
    // idle-high line: the pull-up keeps an unplugged input from reading noise
    gpio_set_pull_mode(rx_gpio, GPIO_PULLUP_ONLY);

    links[index].port = port;
    links[index].account = account;
    xTaskCreate(link_task, index == 0 ? "alert_link1" : "alert_link2", 2560, &links[index], 7, NULL);
    ESP_LOGI(LINK_TAG, "Plus+ %d input on GPIO%d (UART%d)", index + 1, rx_gpio, port);
}

void alert_link_init(int rx_gpio_plus1, int rx_gpio_plus2)
{
    start_link(0, UART_NUM_1, rx_gpio_plus1, ALERT_ACC_PLUS1);
    start_link(1, UART_NUM_2, rx_gpio_plus2, ALERT_ACC_PLUS2);
}
