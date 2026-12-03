#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_gatt_defs.h"
#include "esp_log.h"
#include "esp_system.h"

#include "alerts.h"
#include "daily_stats.h"
#include "event_log.h"
#include "led_output.h"
#include "log_tags.h"
#include "pgp_autobutton.h"
#include "pgp_handshake_multi.h"
#include "settings.h"

static const int led_duration_ms = 200;

// What the last "in range" light on each phone slot was for. A blinking red
// right after a PokeStop light means the stop couldn't be spun (moving too
// fast, out of range, no connection); after a Pokemon light it means out of
// Poke Balls.
enum
{
    PROMPT_NONE = 0,
    PROMPT_POKEMON,
    PROMPT_STOP
};
static uint8_t last_prompt[CONFIG_BT_ACL_CONNECTIONS];
static TickType_t last_prompt_at[CONFIG_BT_ACL_CONNECTIONS];
static const TickType_t PROMPT_CONTEXT = pdMS_TO_TICKS(60000);

static void note_prompt(int slot, uint8_t kind)
{
    if (slot >= 0 && slot < CONFIG_BT_ACL_CONNECTIONS)
    {
        last_prompt[slot] = kind;
        last_prompt_at[slot] = xTaskGetTickCount();
    }
}

// the light behind a problem, for checking a wrong detection on the page
static void log_raw(int slot, const uint8_t *buffer, int len)
{
    char hex[2 * 12 + 1];
    int n = 0;
    for (int i = 3; i < len && n + 2 < (int)sizeof(hex); i++)
        n += snprintf(hex + n, sizeof(hex) - n, "%02x", buffer[i]);
    hex[n] = 0;
    event_log_add("Phone %d light: %s", slot + 1, hex);
}

// what the red light answers: the last "in range" light within 60 s
static uint8_t prompt_context(int slot)
{
    if (slot < 0 || slot >= CONFIG_BT_ACL_CONNECTIONS || xTaskGetTickCount() - last_prompt_at[slot] >= PROMPT_CONTEXT)
        return PROMPT_NONE;
    return last_prompt[slot];
}

void handle_led_notify_from_app(esp_gatt_if_t gatts_if, uint16_t conn_id, const uint8_t *buffer)
{
    int number_of_patterns = buffer[3] & 0x1f;
    int priority = (buffer[3] >> 5) & 0x7;

    ESP_LOGD(LEDHANDLER_TAG, "LED: Pattern count=%d, priority=%d", number_of_patterns, priority);

    // total duration / 50 ms
    int pattern_duration = 0;
    // number of shakes when catching
    int count_ballshake = 0;
    // how many times does each color occur in the pattern?
    int count_red = 0;
    int count_green = 0;
    int count_blue = 0;
    int count_yellow = 0;
    int count_white = 0;
    int count_other = 0; // colors like pink which aren't used
    int count_off = 0, count_notoff = 0;

    // 1 pattern = 3 bytes
    for (int i = 0; i < number_of_patterns; i++)
    {
        int p = 4 + 3 * i;
        const uint8_t *pat = &buffer[p];

        uint8_t duration = pat[0];
        uint8_t red = pat[1] & 0xf;
        uint8_t green = (pat[1] >> 4) & 0xf;
        uint8_t blue = pat[2] & 0xf;
        bool interpolate = (pat[2] & 0x80) != 0;
        char inter_ch = interpolate ? 'i' : ' ';
        bool vibration = (pat[2] & 0x70) != 0;
        char vib_ch = vibration ? 'v' : ' ';
        ESP_LOGD(LEDHANDLER_TAG, "*(%3d) #%x%x%x %c%c", duration, red, green, blue, vib_ch, inter_ch);

        pattern_duration += duration;

        // parse colors roughly
        if (!red && !green && !blue)
        {
            count_off++;
        }
        else
        {
            count_notoff++;

            // special hack to detect blinking white at the start (beginning of catch animation)
            // this pattern is up to 3 times:
            // D (629037) PGPEMU: *(3) #888
            // D (629037) PGPEMU: *(9) #000
            // D (629047) PGPEMU: *(16) #000
            if (i <= 3 * 3)
            {
                if (red && green && blue)
                {
                    count_ballshake++;
                }
            }

            if (red && !green && !blue)
            {
                count_red++;
            }
            else if (!red && green && !blue)
            {
                count_green++;
            }
            else if (!red && !green && blue)
            {
                count_blue++;
            }
            else if (red && green && !blue)
            {
                count_yellow++;
            }
            else if (red && green && blue)
            {
                count_white++;
            }
            else
            {
                count_other++;
            }
        }
    }

    ESP_LOGI(LEDHANDLER_TAG, "LED pattern total duration: %d ms, conn_id=%d, Event:", pattern_duration * 50, conn_id);

    const bool show_interactions = get_setting(&settings.led_interactions);
    bool press_button = false;

    // alert hub account of this phone (-1 if the connection is unknown)
    int slot = get_client_slot(conn_id);
    int alert_account = slot >= 0 ? ALERT_ACC_LOCAL0 + slot : -1;
    // problem patterns: also log the raw bytes, to check what the game sent
    const int raw_len = 4 + 3 * number_of_patterns;

    if (count_off && !count_notoff)
    {
        ESP_LOGD(LEDHANDLER_TAG, "Turn LEDs off.");
    }
    else if (count_white && count_white == count_notoff)
    {
        // only white
        ESP_LOGW(LEDHANDLER_TAG, "Can't spin Pokestop. Bag is full.");
        show_rgb_event(true, false, false, 3 * led_duration_ms);
        ESP_LOG_BUFFER_HEX_LEVEL(LEDHANDLER_TAG, buffer, raw_len, ESP_LOG_WARN);
        alerts_report_problem(alert_account, ALERT_BAG_FULL);
        log_raw(slot, buffer, raw_len);
        daily_stats_count(alert_account, STAT_BAG_FULL);
    }
    else if (count_red && count_off && count_red == count_notoff)
    {
        // blinking just red
        ESP_LOG_BUFFER_HEX_LEVEL(LEDHANDLER_TAG, buffer, raw_len, ESP_LOG_WARN);
        show_rgb_event(true, false, false, 1 * led_duration_ms);
        // Red is only a Pokemon problem right after a Pokemon light (green or
        // yellow, then red). After a PokeStop light it means the stop couldn't
        // be spun; with neither before it, it is only logged.
        uint8_t ctx = prompt_context(slot);
        if (ctx == PROMPT_POKEMON)
        {
            ESP_LOGW(LEDHANDLER_TAG, "Pokeballs are empty.");
            alerts_report_problem(alert_account, ALERT_NO_BALLS);
            daily_stats_count(alert_account, STAT_NO_BALLS);
        }
        else if (ctx == PROMPT_STOP)
        {
            ESP_LOGW(LEDHANDLER_TAG, "Can't spin Pokestop (too fast, out of range or no connection).");
            event_log_add("Phone %d: can't spin PokeStop", slot + 1);
        }
        else
        {
            ESP_LOGW(LEDHANDLER_TAG, "Blinking red with no Pokemon or Pokestop light before it: not alerted.");
            event_log_add("Phone %d: red light (no alert)", slot + 1);
        }
        log_raw(slot, buffer, raw_len);
        note_prompt(slot, PROMPT_NONE);
    }
    else if (count_red && !count_off && count_red == count_notoff)
    {
        // only red (solid)
        ESP_LOG_BUFFER_HEX_LEVEL(LEDHANDLER_TAG, buffer, raw_len, ESP_LOG_WARN);
        show_rgb_event(true, false, false, 3 * led_duration_ms);
        // storage full is green then red; see the blinking red case above
        uint8_t ctx = prompt_context(slot);
        if (ctx == PROMPT_POKEMON)
        {
            ESP_LOGW(LEDHANDLER_TAG, "Can't catch Pokemon. Box is full.");
            alerts_report_problem(alert_account, ALERT_BOX_FULL);
            daily_stats_count(alert_account, STAT_BOX_FULL);
        }
        else if (ctx == PROMPT_STOP)
        {
            ESP_LOGW(LEDHANDLER_TAG, "Can't spin Pokestop (solid red after a stop light).");
            event_log_add("Phone %d: can't spin PokeStop", slot + 1);
        }
        else
        {
            ESP_LOGW(LEDHANDLER_TAG, "Solid red with no Pokemon or Pokestop light before it: not alerted.");
            event_log_add("Phone %d: red light (no alert)", slot + 1);
        }
        log_raw(slot, buffer, raw_len);
        note_prompt(slot, PROMPT_NONE);
    }
    else if (count_green && count_green == count_notoff)
    {
        // blinking green
        ESP_LOGI(LEDHANDLER_TAG, "Pokemon in range!");
        note_prompt(slot, PROMPT_POKEMON);
        if (get_setting(&settings.autocatch) && !get_setting(&settings.catch_new_only))
        {
            press_button = true;
        }
        else if (get_setting(&settings.autocatch))
        {
            ESP_LOGI(LEDHANDLER_TAG, "registered Pokemon, catch registered is off: no button press");
        }
    }
    else if (count_yellow && count_yellow == count_notoff)
    {
        // blinking yellow
        ESP_LOGI(LEDHANDLER_TAG, "New Pokemon in range!");
        note_prompt(slot, PROMPT_POKEMON);
        // catch mode Off now also leaves new Pokemon alone (it used to catch them)
        press_button = get_setting(&settings.autocatch) && !get_setting(&settings.catch_skip_new);
        if (!press_button && get_setting(&settings.autocatch))
        {
            ESP_LOGI(LEDHANDLER_TAG, "new Pokemon, catch new is off: no button press");
        }
    }
    else if (count_blue && count_blue == count_notoff)
    {
        // blinking blue
        ESP_LOGI(LEDHANDLER_TAG, "Pokestop in range!");
        note_prompt(slot, PROMPT_STOP);
        if (get_setting(&settings.autospin))
        {
            press_button = true;
        }
    }
    else if (count_ballshake)
    {
        if (count_blue && count_green)
        {
            if (show_interactions) {
                show_rgb_event(false, true, false, led_duration_ms); // green
            }
            ESP_LOGI(LEDHANDLER_TAG, "Caught Pokemon after %d ball shakes.", count_ballshake);
            alerts_report_success(alert_account, ALERT_OK_CAUGHT);
            daily_stats_count(alert_account, STAT_CAUGHT);
        }
        else if (count_red)
        {
            if (show_interactions) {
                show_rgb_event(true, false, true, led_duration_ms); // pink
            }
            ESP_LOGI(LEDHANDLER_TAG, "Pokemon fled after %d ball shakes.", count_ballshake);
            alerts_report_success(alert_account, ALERT_OK_FLED);
            daily_stats_count(alert_account, STAT_FLED);
        }
        else
        {
            ESP_LOGE(LEDHANDLER_TAG, "I don't know what the Pokemon did after %d ball shakes.", count_ballshake);
        }
    }
    else if (count_red && count_green && count_blue && !count_off)
    {
        if (show_interactions) {
            show_rgb_event(false, false, true, led_duration_ms); // blue
        }
        // blinking grb-grb...
        ESP_LOGI(LEDHANDLER_TAG, "Got items from Pokestop.");
        alerts_report_success(alert_account, ALERT_OK_SPUN);
        daily_stats_count(alert_account, STAT_SPUN);
    }
    else
    {
        if (get_setting(&settings.autospin) || get_setting(&settings.autocatch))
        {
            ESP_LOGE(LEDHANDLER_TAG, "Unhandled Color pattern, pushing button in any case");
            press_button = true;
        }
        else
        {
            ESP_LOGE(LEDHANDLER_TAG, "Unhandled Color pattern");
        }
    }

    if (press_button)
    {
        int pattern_ms = pattern_duration * 50;

        // random button press delay between 1000 and 2500 ms
        int delay = 1000 + esp_random() % 1501;
        if (delay < pattern_ms)
        {
            ESP_LOGD(LEDHANDLER_TAG, "queueing push button after %d ms, conn_id=%d", delay, conn_id);

            button_queue_item_t item;
            item.gatts_if = gatts_if;
            item.conn_id = conn_id;
            item.delay = delay;
            xQueueSend(button_queue, &item, portMAX_DELAY);
        }
    }
}