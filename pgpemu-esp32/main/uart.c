#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "mbedtls/base64.h"

// Where the serial menu lives: the console's USB Serial/JTAG port (ESP32-S3,
// ESP32-C3 USB-C boards like the XIAO ESP32-S3) or UART0 (classic ESP32).
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#define PGP_SERIAL_USB_JTAG 1
#else
#define PGP_SERIAL_USB_JTAG 0
#endif

#include "uart.h"

#include "alerts.h"
#include "config_secrets.h"
#include "config_storage.h"
#include "daily_stats.h"
#include "log_tags.h"
#include "oled.h"
#include "pgp_gap.h"
#include "pgp_gatts.h"
#include "pgp_handshake_multi.h"
#include "secrets.h"
#include "settings.h"
#include "stats.h"

static const int BUF_SIZE = 1024;
#if !PGP_SERIAL_USB_JTAG
static const uart_port_t EX_UART_NUM = UART_NUM_0;
static const int RD_BUF_SIZE = BUF_SIZE;
static QueueHandle_t uart0_queue;
#endif

// scratchpad for reading/writing to nvs
static char tmp_clone_name[sizeof(PGP_CLONE_NAME)];
static uint8_t tmp_mac[sizeof(PGP_MAC)];
static uint8_t tmp_device_key[sizeof(PGP_DEVICE_KEY)];
static uint8_t tmp_blob[sizeof(PGP_BLOB)];

#if !PGP_SERIAL_USB_JTAG
static void uart_event_task(void *pvParameters);
#endif
static void handle_command(uint8_t cmd);
static void uart_secrets_handler();
static void uart_target_connections_handler();
static bool decode_to_buf(char targetType, uint8_t *inBuf, int inBytes);
static void uart_restart_command();

// read up to len bytes from the serial menu port
static int serial_read(uint8_t *buf, uint32_t len, TickType_t ticks_to_wait)
{
#if PGP_SERIAL_USB_JTAG
    return usb_serial_jtag_read_bytes(buf, len, ticks_to_wait);
#else
    return uart_read_bytes(EX_UART_NUM, buf, len, ticks_to_wait);
#endif
}

// write raw bytes to the serial menu port
static void serial_write(const char *data, size_t len)
{
#if PGP_SERIAL_USB_JTAG
    // Go through stdout, the same path the log uses, so markers like "!" are
    // never interleaved with log lines that are being written at that moment.
    fwrite(data, 1, len, stdout);
    fflush(stdout);
#else
    uart_write_bytes(EX_UART_NUM, data, len);
#endif
}

#if PGP_SERIAL_USB_JTAG
static void usb_serial_task(void *pvParameters)
{
    uint8_t cmd;
    for (;;)
    {
        // one byte at a time, so commands typed or sent quickly are not lost
        if (serial_read(&cmd, 1, portMAX_DELAY) == 1)
        {
            handle_command(cmd);
        }
    }
    vTaskDelete(NULL);
}

void init_uart()
{
    // Only the receive side goes through the driver; output keeps using the
    // console (stdout), see serial_write(). The RX buffer holds a whole
    // base64 blob line from secrets_upload.py.
    usb_serial_jtag_driver_config_t usb_config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb_config.rx_buffer_size = BUF_SIZE;
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_config));

    xTaskCreate(usb_serial_task, "usb_serial_task", 4096, NULL, 12, NULL);
}
#else
void init_uart()
{
    /* Configure parameters of an UART driver,
     * communication pins and install the driver */
    uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .use_ref_tick = 0};

    uart_param_config(EX_UART_NUM, &uart_config);

    // Set UART pins (using UART0 default pins ie no changes.)
    uart_set_pin(EX_UART_NUM, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    // Install UART driver, and get the queue.
    uart_driver_install(EX_UART_NUM, BUF_SIZE * 2, BUF_SIZE * 2, 20, &uart0_queue, 0);

    // Create a task to handler UART event from ISR
    xTaskCreate(uart_event_task, "uart_event_task", 4096, NULL, 12, NULL);
}
#endif

#if !PGP_SERIAL_USB_JTAG
static void uart_event_task(void *pvParameters)
{
    uart_event_t event;

    uint8_t *dtmp = (uint8_t *)malloc(RD_BUF_SIZE);
    for (;;)
    {
        // Waiting for UART event.
        if (xQueueReceive(uart0_queue, (void *)&event, portMAX_DELAY))
        {
            bzero(dtmp, RD_BUF_SIZE);
            ESP_LOGD(UART_TAG, "uart[%d] event:", EX_UART_NUM);

            switch (event.type)
            {
            // Event of UART receving data
            /*We'd better handler data event fast, there would be much more data events than
            other types of events. If we take too much time on data event, the queue might
            be full.*/
            case UART_DATA:
                ESP_LOGD(UART_TAG, "[UART DATA]: %d bytes", event.size);
                uart_read_bytes(EX_UART_NUM, dtmp, event.size, portMAX_DELAY);

                handle_command(dtmp[0]);

                break;
            // Event of HW FIFO overflow detected
            case UART_FIFO_OVF:
                ESP_LOGW(UART_TAG, "hw fifo overflow");
                // If fifo overflow happened, you should consider adding flow control for your application.
                // The ISR has already reset the rx FIFO,
                // As an example, we directly flush the rx buffer here in order to read more data.
                uart_flush_input(EX_UART_NUM);
                xQueueReset(uart0_queue);
                break;
            // Event of UART ring buffer full
            case UART_BUFFER_FULL:
                ESP_LOGW(UART_TAG, "ring buffer full");
                // If buffer full happened, you should consider encreasing your buffer size
                // As an example, we directly flush the rx buffer here in order to read more data.
                uart_flush_input(EX_UART_NUM);
                xQueueReset(uart0_queue);
                break;
            // Event of UART RX break detected
            case UART_BREAK:
                ESP_LOGI(UART_TAG, "uart rx break");
                break;
            // Event of UART parity check error
            case UART_PARITY_ERR:
                ESP_LOGI(UART_TAG, "uart parity error");
                break;
            // Event of UART frame error
            case UART_FRAME_ERR:
                ESP_LOGI(UART_TAG, "uart frame error");
                break;
            // Others
            default:
                ESP_LOGI(UART_TAG, "uart event type: %d", event.type);
                break;
            }
        }
    }

    free(dtmp);
    dtmp = NULL;
    vTaskDelete(NULL);
}
#endif

// one-character commands of the serial menu
static void handle_command(uint8_t cmd)
{
    if (cmd == 't')
    {
        // show connection status
        dump_client_connection_times();
    }
    else if (cmd == 'C')
    {
        // show full client details
        dump_client_states();
    }
    else if (cmd == 's')
    {
        // toggle autospin
        if (!toggle_setting(&settings.autospin))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "autospin %s", get_setting(&settings.autospin) ? "on" : "off");
    }
    else if (cmd == 'c')
    {
        // toggle autocatch
        if (!toggle_setting(&settings.autocatch))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "autocatch %s", get_setting(&settings.autocatch) ? "on" : "off");
    }
    else if (cmd == 'p')
    {
        // toggle ping
        if (!toggle_setting(&settings.powerbank_ping))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "powerbank ping %s", get_setting(&settings.powerbank_ping) ? "on" : "off");
    }
    else if (cmd == 'i')
    {
        // toggle show led interactions
        if (!toggle_setting(&settings.led_interactions))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "show led interactions %s", get_setting(&settings.led_interactions) ? "on" : "off");
    }
    else if (cmd == 'B')
    {
        // toggle input button
        if (!toggle_setting(&settings.use_button))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "input button %s", get_setting(&settings.use_button) ? "available" : "not available");
    }
    else if (cmd == 'O')
    {
        // toggle output led
        if (!toggle_setting(&settings.use_led))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        ESP_LOGI(UART_TAG, "output led %s", get_setting(&settings.use_led) ? "available" : "not available");
    }
    else if (cmd == 'l')
    {
        // toggle verbose logging
        if (!toggle_setting(&settings.verbose))
        {
            ESP_LOGE(UART_TAG, "failed!");
        }
        bool new_state = get_setting(&settings.verbose);
        if (new_state)
        {
            log_levels_max();
        }
        else
        {
            log_levels_min();
        }
        ESP_LOGI(UART_TAG, "verbose %s", new_state ? "on" : "off");
    }
    else if (cmd == 'A')
    {
        ESP_LOGI(UART_TAG, "starting advertising");
        pgp_advertise();
    }
    else if (cmd == 'a')
    {
        ESP_LOGI(UART_TAG, "stopping advertising");
        pgp_advertise_stop();
    }
    else if (cmd == 'S')
    {
        ESP_LOGI(UART_TAG, "saving configuration to nvs");
        bool ok = write_config_storage();
        if (ok)
        {
            ESP_LOGI(UART_TAG, "success!");
        }
    }
    else if (cmd == 'r')
    {
        ESP_LOGI(UART_TAG, "runtime: %d min", stats_get_runtime());
    }
    else if (cmd == 'R')
    {
        // restart esp32
        uart_restart_command();
    }
    else if (cmd == 'T')
    {
        // show task list
        char buf[1024]; // "min. 40 bytes per task"
        vTaskList(buf);

        ESP_LOGI(UART_TAG, "Task List:\nTask Name\tStatus\tPrio\tHWM\tTask\tAffinity\n%s", buf);
        ESP_LOGI(UART_TAG, "Heap free: %d bytes", esp_get_free_heap_size());
    }
    else if (cmd == 'z')
    {
        // simulate problems on the Plus+ rows (again to clear them)
        alerts_test_toggle();
    }
    else if (cmd == 'k')
    {
        alerts_ack_all();
    }
    else if (cmd == 'v')
    {
        // play each buzz once, to feel the difference
        alerts_buzz_demo();
    }
    else if (cmd == 'j')
    {
        // Plus+ 1 drops out of the game once (disconnect alert test)
        alerts_test_disconnect();
    }
    else if (cmd == 'o')
    {
        alerts_wake();
        // switch the screen size 128x32 / 128x64 (saved)
        oled_toggle_height();
    }
    else if (cmd == 'd')
    {
        alerts_wake();
        oled_selftest();
    }
    else if (cmd == 'y')
    {
        // today's daily stats per account
        static char stats_buf[320];
        daily_stats_describe(stats_buf, sizeof(stats_buf), 0);
        ESP_LOGI(UART_TAG, "Daily stats (index,caught,fled,spun,box_full,no_balls,bag_full):\n%s", stats_buf);
    }
    else if (cmd == 'X')
    {
        // enter secrets mode
        uart_secrets_handler();
    }
    else if (cmd == 'm')
    {
        uart_target_connections_handler();
    }
    else if (cmd == 'h' || cmd == '?')
    {
        ESP_LOGI(UART_TAG, "Device: %s", PGP_CLONE_NAME);
        ESP_LOGI(UART_TAG, "User Settings (lost on restart unless saved):");
        ESP_LOGI(UART_TAG, "- s - toggle PGP autospin");
        ESP_LOGI(UART_TAG, "- c - toggle PGP autocatch");
        ESP_LOGI(UART_TAG, "- p - toggle powerbank ping");
        ESP_LOGI(UART_TAG, "- i - toggle showing autospin/catch actions on LED");
        ESP_LOGI(UART_TAG, "- l - toggle verbose logging");
        ESP_LOGI(UART_TAG, "- m... - set maximum client connections (eg. 3 clients max. with 'm3', up to %d)", CONFIG_BT_ACL_CONNECTIONS);
        ESP_LOGI(UART_TAG, "- S - save user settings permanently");
        ESP_LOGI(UART_TAG, "Hardware Settings (only read at boot time, use 'S' to save):");
        ESP_LOGI(UART_TAG, "- B - toggle input button available");
        ESP_LOGI(UART_TAG, "- O - toggle output RGB LED available");
        ESP_LOGI(UART_TAG, "Commands:");
        ESP_LOGI(UART_TAG, "- h,? - help");
        ESP_LOGI(UART_TAG, "- X... - edit secrets mode (select eg. slot 2 with 'X2!')");
        ESP_LOGI(UART_TAG, "- A - start BT advertising");
        ESP_LOGI(UART_TAG, "- a - stop BT advertising");
        ESP_LOGI(UART_TAG, "- t - show BT connection times");
        ESP_LOGI(UART_TAG, "- C - show BT client states");
        ESP_LOGI(UART_TAG, "- r - show runtime counter");
        ESP_LOGI(UART_TAG, "- T - show FreeRTOS task list");
        ESP_LOGI(UART_TAG, "- R - restart");
        ESP_LOGI(UART_TAG, "Alert hub:");
        ESP_LOGI(UART_TAG, "- z - simulate problems on the Plus+ rows (again to clear)");
        ESP_LOGI(UART_TAG, "- k - acknowledge alerts (same as the BOOT button)");
        ESP_LOGI(UART_TAG, "- v - play each buzz once: storage full, out of balls, item bag full, catch, disconnected");
        ESP_LOGI(UART_TAG, "- j - make Plus+ 1 drop out of the game once (disconnect alert test)");
        ESP_LOGI(UART_TAG, "- d - screen self-test (all pixels on for 2 s)");
        ESP_LOGI(UART_TAG, "- o - switch screen size 128x32 / 128x64 (saved)");
        ESP_LOGI(UART_TAG, "- y - show today's daily stats");
    }
}

static void uart_secrets_handler()
{
    // uart rx buffer
    uint8_t buf[512];
    // pos in that buffer
    int pos = 0;

    // our signal that we're ready
    serial_write("\n!\n", 3);
    fflush(stdout);

    // secrets slot id
    uint8_t chosen_slot = 9;
    // indicate if a slot was explicitly chosen
    bool slot_chosen = false;

    char state = 0;
    bool isLineBreak = false;
    bool running = true;
    while (running)
    {
        // read one byte at a time to the current buffer position
        int size = serial_read(buf + pos, 1, 10000 / portTICK_PERIOD_MS);
        if (size != 1)
        {
            // timeout, leave secrets mode
            break;
        }
        isLineBreak = (*(buf + pos) == '\n' || *(buf + pos) == '\r');

        switch (state)
        {
        case 0:
            // we received a command byte

            // reset buf pos
            pos = 0;
            switch (buf[0])
            {
            case '\n':
            case '\r':
            case 'X':
                // ignore
                break;

            case '?':
            case 'h':
                // help/list slots
                ESP_LOGW(UART_TAG, "Secrets Mode");
                ESP_LOGI(UART_TAG, "User Commands:");
                ESP_LOGI(UART_TAG, "- h,? - help");
                ESP_LOGI(UART_TAG, "- q - leave secrets mode");
                ESP_LOGI(UART_TAG, "- 0-9 - select secrets slot");
                ESP_LOGI(UART_TAG, "- ! - activate selected slot and restart");
                ESP_LOGI(UART_TAG, "- l - list slots");
                ESP_LOGI(UART_TAG, "- C - clear slot");
                ESP_LOGI(UART_TAG, "- there are additional commands but they are for use in secrets_upload.py only!");
                break;

            case 'l':
                show_secrets_slots();
                break;

            case '!':
                // activate selected slot and restart
                if (!slot_chosen)
                {
                    ESP_LOGE(UART_TAG, "no slot chosen!");
                }
                else
                {
                    ESP_LOGW(UART_TAG, "SETTING SLOT=%d AND RESTARTING", chosen_slot);
                    if (set_chosen_device(chosen_slot))
                    {
                        if (write_config_storage())
                        {
                            uart_restart_command();
                        }
                        else
                        {
                            ESP_LOGE(UART_TAG, "failed writing to nvs");
                        }
                    }
                    else
                    {
                        ESP_LOGE(UART_TAG, "failed editing settings");
                    }
                }
                break;

            case 's':
            {
                // get CRC of scratch buffer
                uint32_t crc = get_secrets_crc32(tmp_mac, tmp_device_key, tmp_blob);
                ESP_LOGI(UART_TAG, "slot=tmp crc=%08x", crc);
                break;
            }

            case 'S':
                // read nvs slot to scratch buffer and get CRC of that
                if (slot_chosen)
                {
                    if (read_secrets_id(chosen_slot, tmp_clone_name, tmp_mac, tmp_device_key, tmp_blob))
                    {
                        uint32_t crc = get_secrets_crc32(tmp_mac, tmp_device_key, tmp_blob);
                        ESP_LOGI(UART_TAG, "slot=%d crc=%08x", chosen_slot, crc);
                    }
                    else
                    {
                        ESP_LOGE(UART_TAG, "failed reading slot=%d", chosen_slot);
                    }
                }
                break;

            case '0':
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
            case '7':
            case '8':
            case '9':
                // select secrets slot
                chosen_slot = buf[0] - '0';
                slot_chosen = true;
                ESP_LOGW(UART_TAG, "slot=%d", chosen_slot);
                break;

            case 'N':
                // set name
            case 'M':
                // set mac
            case 'K':
                // set device key
            case 'B':
                // set blob
                state = buf[0];
                ESP_LOGW(UART_TAG, "set=%c", state);
                break;

            case 'C':
                // clear secret
                if (slot_chosen)
                {
                    ESP_LOGW(UART_TAG, "clear=%d", delete_secrets_id(chosen_slot));
                }
                break;

            case 'W':
                // write secret
                if (slot_chosen)
                {
                    ESP_LOGW(UART_TAG, "write=%d", write_secrets_id(chosen_slot, tmp_clone_name, tmp_mac, tmp_device_key, tmp_blob));
                }
                break;

            case 'q':
                // quit
            default:
                if (buf[0] != 'q')
                {
                    ESP_LOGE(UART_TAG, "invalid command '%c'", buf[0]);
                }
                running = false;
            }
            fflush(stdout);
            break;

        case 'N':
            // set name
            if (pos >= (sizeof(PGP_CLONE_NAME) - 1))
            {
                ESP_LOGE(UART_TAG, "name too long");
                running = false;
            }
            else if (isLineBreak)
            {
                // copy name to global var
                ESP_LOGW(UART_TAG, "N=[OK]");
                // overwrite \n with termination byte
                buf[pos] = 0;
                memcpy(tmp_clone_name, buf, pos + 1);
                // back to command mode
                state = 0;
                pos = 0;
            }
            else
            {
                pos++;
            }
            break;

        case 'M':
            // set mac
        case 'K':
            // set device key
        case 'B':
            // set blob
            if (pos >= (sizeof(buf) - 1))
            {
                // this shouldn't happen normally because our buf is generously oversized
                ESP_LOGE(UART_TAG, "data too long");
                running = false;
            }
            else if (isLineBreak)
            {
                // base64 decode and write to the correct global variable from secrets.c
                if (decode_to_buf(state, buf, pos))
                {
                    ESP_LOGW(UART_TAG, "%c=[OK]", state);
                }
                else
                {
                    ESP_LOGW(UART_TAG, "%c=[FAIL]", state);
                }
                // back to command mode
                state = 0;
                pos = 0;
            }
            else
            {
                pos++;
            }
            break;

        default:
            ESP_LOGE(UART_TAG, "invalid state");
            running = false;
        }
    }

    // our signal that we're done
    serial_write("\nX\n", 3);
    fflush(stdout);
}

// get a base64 encoded buffer (inBuf) with inBytes and write it to the target secret
static bool decode_to_buf(char targetType, uint8_t *inBuf, int inBytes)
{
    int len;
    uint8_t *outBuf;

    switch (targetType)
    {
    case 'M':
        // set mac
        outBuf = tmp_mac;
        len = sizeof(tmp_mac);
        break;

    case 'K':
        // set device key
        outBuf = tmp_device_key;
        len = sizeof(tmp_device_key);
        break;

    case 'B':
        // set blob
        outBuf = tmp_blob;
        len = sizeof(tmp_blob);
        break;

    default:
        ESP_LOGE(UART_TAG, "invalid targetType=%c", targetType);
        return false;
    }

    size_t writtenLen = 0;
    int res = mbedtls_base64_decode(outBuf, len, &writtenLen, inBuf, inBytes);

    if (res != 0)
    {
        ESP_LOGE(UART_TAG, "mbedtls_base64_decode returned %d", res);
        return false;
    }

    if (writtenLen != len)
    {
        ESP_LOGE(UART_TAG, "wrong writtenLen! inBytes=%d -base64-> wanted=%d, got=%d", inBytes, len, writtenLen);
        return false;
    }

    return true;
}

static void uart_restart_command()
{
    ESP_LOGI(UART_TAG, "restarting");
    fflush(stdout);
    esp_restart();
}

static void uart_target_connections_handler()
{
    uint8_t buf;
    int size = serial_read(&buf, 1, 10000 / portTICK_PERIOD_MS);
    if (size != 1)
    {
        // timeout
        ESP_LOGE(UART_TAG, "[m]aximum active connections setting timeout");
        return;
    }
    else if (buf < '1' || buf > '9')
    {
        ESP_LOGE(UART_TAG, "only ascii numbers 1-%d are allowed", CONFIG_BT_ACL_CONNECTIONS);
        return;
    }

    int new_value = buf - '0';
    if (new_value < 1 || new_value > CONFIG_BT_ACL_CONNECTIONS)
    {
        ESP_LOGE(UART_TAG, "out of range: 1-%d", CONFIG_BT_ACL_CONNECTIONS);
        return;
    }

    if (set_setting_uint8(&settings.target_active_connections, new_value))
    {
        ESP_LOGI(UART_TAG, "target_active_connections now %d (press 'S' to save permanently)", new_value);
    }
    else
    {
        ESP_LOGE(UART_TAG, "failed editing setting");
    }
}