#ifndef SETTINGS_H
#define SETTINGS_H

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// max length of an alert account name, including the terminating 0
#define ALERT_NAME_LEN 13

// alert hub: which buzz pattern each alert plays (settings v13), see alerts.c
enum
{
    BUZZ_FOR_BOX_FULL = 0,
    BUZZ_FOR_NO_BALLS,
    BUZZ_FOR_BAG_FULL,
    BUZZ_FOR_LOW_BATTERY,
    BUZZ_FOR_CATCH,
    BUZZ_FOR_DISCONNECT,
    BUZZ_FOR_CONNECT,
    BUZZ_KINDS
};
#define BUZZ_PATTERNS 10 // pattern 0 = off

typedef struct
{
    // any read/write must lock this
    SemaphoreHandle_t mutex;

    // set which PGP device presets stored in NVS should be cloned
    uint8_t chosen_device;

    // set how many client connections are allowed at the same time
    uint8_t target_active_connections;

    // gotcha functions
    bool autocatch, autospin;
    // with autocatch: catch only Pokemon not yet in the Pokedex (yellow light)
    bool catch_new_only;
    // with autocatch: leave new Pokemon alone, catch registered ones only
    bool catch_skip_new;
    // alert hub: a Plus+ that was still for 2 min and moves wakes the screen
    bool motion_wake;

    // waste a bit of power to keep your powerbank from turning us off
    bool powerbank_ping;

    // do you have an input button? only checked on boot
    bool use_button;

    // do you have an LED? only checked on boot
    bool use_led;

    // show pokestop/pokemon interactions using the LED (errors like "bag full" are always shown)
    bool led_interactions;

    // verbose log messages
    bool verbose;

    // alert hub: buzz the vibration motor for new problems
    bool alert_vibrate;

    // alert hub: buzz again every N minutes while a problem is not acknowledged (0 = never)
    uint8_t alert_repeat_min;

    // alert hub: keep buzzing (every few seconds) until the problem is fixed or acknowledged;
    // alert_repeat_min is used only when this is off
    bool alert_nonstop;

    // alert hub: short buzz for every caught Pokemon
    bool alert_catch_buzz;

    // alert hub: buzz when an account that was in game drops out
    bool alert_disconnect_buzz;

    // alert hub: screen turns off after this many x10 s without a new alert,
    // BOOT press or Plus+ movement (0 = never off)
    uint8_t alert_screen_timeout;

    // alert hub: display names, see ALERT_ACCOUNT_COUNT in alerts.h
    char alert_names[8][ALERT_NAME_LEN]; // ALERT_ACCOUNT_COUNT

    // alert hub: buzz pattern per alert (BUZZ_FOR_*), 0 = off
    uint8_t buzz_pattern[BUZZ_KINDS];
} Settings;

// storage full: long, out of balls: medium, bag full: two taps, low battery:
// three taps, catch: short, disconnected: short-long code, connected: two taps
#define BUZZ_PATTERN_DEFAULTS {3, 2, 4, 5, 1, 7, 4}

extern Settings settings;

void init_settings();
void settings_ready();
bool toggle_setting(bool *var);
bool get_setting(bool *var);
uint8_t get_setting_uint8(uint8_t *var);
bool set_setting_uint8(uint8_t *var, const uint8_t val);
bool set_chosen_device(uint8_t id);

#endif /* SETTINGS_H */
