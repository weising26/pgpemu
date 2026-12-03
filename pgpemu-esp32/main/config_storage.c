#include "config_storage.h"

#include "config_secrets.h"
#include "log_tags.h"
#include "nvs_helper.h"
#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char KEY_AUTOCATCH[] = "catch";
static const char KEY_AUTOSPIN[] = "spin";
static const char KEY_POWERBANK_PING[] = "ping";
static const char KEY_CHOSEN_DEVICE[] = "device";
static const char KEY_CONNECTION_COUNT[] = "conns";
static const char KEY_USE_BUTTON[] = "usebut";
static const char KEY_USE_LED[] = "useled";
static const char KEY_SHOW_LED_INTERACTIONS[] = "ledinter";
static const char KEY_VERBOSE[] = "verbose";
static const char KEY_ALERT_VIBRATE[] = "alertvib";
static const char KEY_ALERT_REPEAT[] = "alertrep";
static const char KEY_ALERT_NONSTOP[] = "alertnonstop";
static const char KEY_ALERT_CATCH[] = "alertcatch";
static const char KEY_ALERT_DISCONNECT[] = "alertdisc";
static const char KEY_CATCH_NEW_ONLY[] = "catchnew";
static const char KEY_CATCH_SKIP_NEW[] = "catchskipnew";
static const char KEY_MOTION_WAKE[] = "motionwake";
static const char KEY_SCREEN_TIMEOUT[] = "screentmo";
static const char KEY_ALERT_NAMES[] = "alertnames";
static const char KEY_BUZZ_PATTERNS[] = "buzzpat";

void init_config_storage()
{
    esp_err_t err;

    // initialize NVS
    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

// use_mutex=false is for use in app_main when the mutex isn't available yet
void read_stored_settings(bool use_mutex)
{
    esp_err_t err;
    int8_t autocatch = 0, autospin = 0, powerbank_ping = 0, use_button = 0, use_led = 0,
           led_interactions = 0, verbose = 0;
    uint8_t chosen_device = 0, connection_count = 0;

    if (use_mutex)
    {
        if (!xSemaphoreTake(settings.mutex, portMAX_DELAY))
        {
            ESP_LOGE(CONFIG_STORAGE_TAG, "cannot get settings mutex");
            return;
        }
    }

    // open config partition
    nvs_handle_t user_settings_handle;
    err = nvs_open("user_settings", NVS_READONLY, &user_settings_handle);
    if (err != ESP_OK)
    {
        if (err == ESP_ERR_NVS_NOT_FOUND)
        {
            ESP_LOGW(CONFIG_STORAGE_TAG, "user settings partition doesn't exist, using default settings");
        }
        else
        {
            ESP_ERROR_CHECK(err); // panic
        }

        xSemaphoreGive(settings.mutex);
        return;
    }

    // read bool settings
    err = nvs_get_i8(user_settings_handle, KEY_AUTOCATCH, &autocatch);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_AUTOCATCH))
    {
        settings.autocatch = (bool)autocatch;
    }
    err = nvs_get_i8(user_settings_handle, KEY_AUTOSPIN, &autospin);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_AUTOSPIN))
    {
        settings.autospin = (bool)autospin;
    }
    err = nvs_get_i8(user_settings_handle, KEY_POWERBANK_PING, &powerbank_ping);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_POWERBANK_PING))
    {
        settings.powerbank_ping = (bool)powerbank_ping;
    }
    err = nvs_get_i8(user_settings_handle, KEY_USE_BUTTON, &use_button);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_USE_BUTTON))
    {
        settings.use_button = (bool)use_button;
    }
    err = nvs_get_i8(user_settings_handle, KEY_USE_LED, &use_led);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_USE_LED))
    {
        settings.use_led = (bool)use_led;
    }
    err = nvs_get_i8(user_settings_handle, KEY_SHOW_LED_INTERACTIONS, &led_interactions);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_SHOW_LED_INTERACTIONS))
    {
        settings.led_interactions = (bool)led_interactions;
    }
    err = nvs_get_i8(user_settings_handle, KEY_VERBOSE, &verbose);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_VERBOSE))
    {
        settings.verbose = (bool)verbose;
    }

    // read uint8_t settings
    err = nvs_get_u8(user_settings_handle, KEY_CHOSEN_DEVICE, &chosen_device);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_CHOSEN_DEVICE))
    {
        if (is_valid_secrets_id(chosen_device))
        {
            settings.chosen_device = chosen_device;
        }
        else
        {
            ESP_LOGE(CONFIG_STORAGE_TAG, "invalid chosen device %d", chosen_device);
        }
    }
    err = nvs_get_u8(user_settings_handle, KEY_CONNECTION_COUNT, &connection_count);
    if (nvs_read_check(CONFIG_STORAGE_TAG, err, KEY_CONNECTION_COUNT))
    {
        if (connection_count <= CONFIG_BT_ACL_CONNECTIONS && connection_count > 0)
        {
            settings.target_active_connections = connection_count;
        }
        else
        {
            ESP_LOGE(CONFIG_STORAGE_TAG, "invalid target active connections: %d (1-%d allowed)",
                     connection_count, CONFIG_BT_ACL_CONNECTIONS);
        }
    }

    // alert hub settings (missing on devices set up before the alert hub existed)
    int8_t alert_vibrate = 0;
    uint8_t alert_repeat = 0;
    if (nvs_get_i8(user_settings_handle, KEY_ALERT_VIBRATE, &alert_vibrate) == ESP_OK)
    {
        settings.alert_vibrate = (bool)alert_vibrate;
    }
    if (nvs_get_u8(user_settings_handle, KEY_ALERT_REPEAT, &alert_repeat) == ESP_OK)
    {
        settings.alert_repeat_min = alert_repeat;
    }
    int8_t alert_flag = 0;
    if (nvs_get_i8(user_settings_handle, KEY_ALERT_NONSTOP, &alert_flag) == ESP_OK)
    {
        settings.alert_nonstop = (bool)alert_flag;
    }
    if (nvs_get_i8(user_settings_handle, KEY_ALERT_CATCH, &alert_flag) == ESP_OK)
    {
        settings.alert_catch_buzz = (bool)alert_flag;
    }
    if (nvs_get_i8(user_settings_handle, KEY_ALERT_DISCONNECT, &alert_flag) == ESP_OK)
    {
        settings.alert_disconnect_buzz = (bool)alert_flag;
    }
    if (nvs_get_i8(user_settings_handle, KEY_CATCH_NEW_ONLY, &alert_flag) == ESP_OK)
    {
        settings.catch_new_only = (bool)alert_flag;
    }
    if (nvs_get_i8(user_settings_handle, KEY_CATCH_SKIP_NEW, &alert_flag) == ESP_OK)
    {
        settings.catch_skip_new = (bool)alert_flag;
    }
    if (nvs_get_i8(user_settings_handle, KEY_MOTION_WAKE, &alert_flag) == ESP_OK)
    {
        settings.motion_wake = (bool)alert_flag;
    }
    uint8_t screen_timeout = 0;
    if (nvs_get_u8(user_settings_handle, KEY_SCREEN_TIMEOUT, &screen_timeout) == ESP_OK)
    {
        settings.alert_screen_timeout = screen_timeout;
    }
    // names from firmware with fewer phone slots (6 accounts) are kept: the
    // rows keep their order and the new ones start empty
    size_t names_size = sizeof(settings.alert_names);
    memset(settings.alert_names, 0, sizeof(settings.alert_names));
    if (nvs_get_blob(user_settings_handle, KEY_ALERT_NAMES, settings.alert_names, &names_size) != ESP_OK ||
        names_size > sizeof(settings.alert_names) || names_size % ALERT_NAME_LEN != 0)
    {
        memset(settings.alert_names, 0, sizeof(settings.alert_names));
    }
    for (int i = 0; i < (int)(sizeof(settings.alert_names) / ALERT_NAME_LEN); i++)
    {
        settings.alert_names[i][ALERT_NAME_LEN - 1] = 0;
    }
    // buzz patterns (v13): kept only if every entry is a known pattern;
    // firmware before v13 has none and keeps the defaults
    uint8_t patterns[BUZZ_KINDS];
    size_t patterns_size = sizeof(patterns);
    if (nvs_get_blob(user_settings_handle, KEY_BUZZ_PATTERNS, patterns, &patterns_size) == ESP_OK &&
        patterns_size == sizeof(patterns))
    {
        bool ok = true;
        for (int i = 0; i < BUZZ_KINDS; i++)
            ok = ok && patterns[i] < BUZZ_PATTERNS;
        if (ok)
            memcpy(settings.buzz_pattern, patterns, sizeof(patterns));
    }

    nvs_close(user_settings_handle);

    if (use_mutex)
    {
        xSemaphoreGive(settings.mutex);
    }

    ESP_LOGI(CONFIG_STORAGE_TAG, "user settings read from nvs");
}

bool write_config_storage()
{
    esp_err_t err;
    if (!xSemaphoreTake(settings.mutex, portMAX_DELAY))
    {
        ESP_LOGE(CONFIG_STORAGE_TAG, "cannot get settings mutex");
        return false;
    }

    // open config partition
    nvs_handle_t user_settings_handle;
    err = nvs_open("user_settings", NVS_READWRITE, &user_settings_handle);
    ESP_ERROR_CHECK(err);

    bool all_ok = true;

    // bools
    err = nvs_set_i8(user_settings_handle, KEY_AUTOCATCH, settings.autocatch);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_AUTOCATCH);
    err = nvs_set_i8(user_settings_handle, KEY_AUTOSPIN, settings.autospin);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_AUTOSPIN);
    err = nvs_set_i8(user_settings_handle, KEY_POWERBANK_PING, settings.powerbank_ping);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_POWERBANK_PING);
    err = nvs_set_i8(user_settings_handle, KEY_USE_BUTTON, settings.use_button);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_USE_BUTTON);
    err = nvs_set_i8(user_settings_handle, KEY_USE_LED, settings.use_led);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_USE_LED);
    err = nvs_set_i8(user_settings_handle, KEY_SHOW_LED_INTERACTIONS, settings.led_interactions);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_SHOW_LED_INTERACTIONS);
    err = nvs_set_i8(user_settings_handle, KEY_VERBOSE, settings.verbose);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_VERBOSE);

    // uint8s
    err = nvs_set_u8(user_settings_handle, KEY_CHOSEN_DEVICE, settings.chosen_device);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_CHOSEN_DEVICE);
    err = nvs_set_u8(user_settings_handle, KEY_CONNECTION_COUNT, settings.target_active_connections);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_CONNECTION_COUNT);

    // alert hub
    err = nvs_set_i8(user_settings_handle, KEY_ALERT_VIBRATE, settings.alert_vibrate);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_VIBRATE);
    err = nvs_set_u8(user_settings_handle, KEY_ALERT_REPEAT, settings.alert_repeat_min);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_REPEAT);
    err = nvs_set_i8(user_settings_handle, KEY_ALERT_NONSTOP, settings.alert_nonstop);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_NONSTOP);
    err = nvs_set_i8(user_settings_handle, KEY_ALERT_CATCH, settings.alert_catch_buzz);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_CATCH);
    err = nvs_set_i8(user_settings_handle, KEY_ALERT_DISCONNECT, settings.alert_disconnect_buzz);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_DISCONNECT);
    err = nvs_set_i8(user_settings_handle, KEY_CATCH_NEW_ONLY, settings.catch_new_only);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_CATCH_NEW_ONLY);
    err = nvs_set_i8(user_settings_handle, KEY_CATCH_SKIP_NEW, settings.catch_skip_new);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_CATCH_SKIP_NEW);
    err = nvs_set_i8(user_settings_handle, KEY_MOTION_WAKE, settings.motion_wake);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_MOTION_WAKE);
    err = nvs_set_u8(user_settings_handle, KEY_SCREEN_TIMEOUT, settings.alert_screen_timeout);
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_SCREEN_TIMEOUT);
    err = nvs_set_blob(user_settings_handle, KEY_ALERT_NAMES, settings.alert_names, sizeof(settings.alert_names));
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_ALERT_NAMES);
    err = nvs_set_blob(user_settings_handle, KEY_BUZZ_PATTERNS, settings.buzz_pattern, sizeof(settings.buzz_pattern));
    all_ok = all_ok && nvs_write_check(CONFIG_STORAGE_TAG, err, KEY_BUZZ_PATTERNS);

    // give it back in any of the following cases
    xSemaphoreGive(settings.mutex);

    err = nvs_commit(user_settings_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(CONFIG_STORAGE_TAG, "commit failed");
        nvs_close(user_settings_handle);
        return false;
    }

    nvs_close(user_settings_handle);
    return all_ok;
}
