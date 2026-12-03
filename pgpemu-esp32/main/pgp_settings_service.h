#ifndef PGP_SETTINGS_SERVICE_H
#define PGP_SETTINGS_SERVICE_H

#include <stdbool.h>

#include "esp_gatts_api.h"

// Settings service for the phone settings web page (Web Bluetooth).
//
// Service 5c3a0001-7e2d-4b8f-a1c9-3f6e8d2b4a10, registered after the three
// Pokemon GO Plus services so their handles do not move, and never advertised.
//
// Characteristics (all little-endian):
//   5c3a0002 settings  read/write  8 bytes:
//       [0] format: reads return 2; writes may be 1 (bytes 4..5 ignored) or 2
//       [1] flags: bit0 autocatch, bit1 autospin, bit2 powerbank ping,
//                  bit3 LED shows catch/spin, bit4 button, bit5 LED, bit6 verbose log
//       [2] target connections (1..max)
//       [3] secrets slot (0..9, must hold secrets)
//       [4] alert flags (format 2): bit0 buzz on problems, bit1 buzz on catch (v4),
//           bit2 nonstop: repeat the problem buzz until fixed or acknowledged (v4),
//           bit3 buzz when an account drops out of the game (v5)
//       [6] screen stays on, x10 s; 255 = never off; on write 0 = unchanged (v6)
//       [5] alert repeat minutes 0..60, 0 = never (format 2)
//       [6..7] reserved, 0
//     A write applies the values and saves them to NVS. Button, LED and slot
//     changes take effect after a restart.
//   5c3a0003 status    read  16 bytes:
//       [0] format = 1, [1] active connections, [2] target connections,
//       [3] slot in use, [4..7] uptime s, [8..11] free heap bytes,
//       [12] flags: bit0 restart needed, [13] last result (see PGP_SETTINGS_RESULT_*),
//       [14] max connections, [15] 0
//   5c3a0004 command   write  2 bytes: [0x01, cmd]
//       cmd 0x01 restart, 0x02 start advertising, 0x03 acknowledge alerts,
//       0x04 toggle simulated alerts (test), 0x05 clear all daily stats
//   5c3a0005 info      read  ASCII: name, mac, filled slots, firmware
//   5c3a0006 names     read/write  ASCII alert account names joined by '\n':
//       Plus+ 1, Plus+ 2, Phone 1..4; each up to 12 printable chars, no ','
//   5c3a0007 alerts    read  ASCII, one line per visible account:
//       "index,name,state,problems,acked,age_s,disconnect_alert" (see alerts_describe)
//   5c3a0008 stats     read/write
//       write [0x01, days_ago 0..6] to pick the day a read returns (0 = today)
//       write [0x02, epoch u32, tz minutes i16] to set the clock (local day = epoch + tz)
//       read ASCII (see daily_stats_describe):
//         "day,<day number or -1>,<clock known>,<today or -1>\n" then per account
//         "index,caught,fled,spun,box_full,no_balls,bag_full\n"

enum
{
    PGP_SETTINGS_RESULT_NONE = 0,
    PGP_SETTINGS_RESULT_SAVED = 1,
    PGP_SETTINGS_RESULT_SAVE_FAILED = 2,
    PGP_SETTINGS_RESULT_REJECTED = 3,
    PGP_SETTINGS_RESULT_SLOT_EMPTY = 4,
    PGP_SETTINGS_RESULT_COMMAND_OK = 5,
    PGP_SETTINGS_RESULT_COMMAND_REJECTED = 6,
};

// call from ESP_GATTS_REG_EVT, after the other attribute tables
void pgp_settings_create_attr_tab(esp_gatt_if_t gatts_if, uint8_t inst_id);

// call from ESP_GATTS_CREAT_ATTR_TAB_EVT; true if this was the settings table
bool pgp_settings_handle_attr_tab(esp_ble_gatts_cb_param_t *param);

// call from ESP_GATTS_READ_EVT / ESP_GATTS_WRITE_EVT; true if the event was
// for a settings characteristic and has been answered
bool pgp_settings_handle_read(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);
bool pgp_settings_handle_write(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

// v12: problem / battery / disconnect events as a notifying characteristic
// (5c3a000b), e.g. for Automate's "Bluetooth GATT read" with "When changed"
void pgp_settings_alert_event(const char *text);
// a link closed: forget its notification subscription
void pgp_settings_link_closed(uint16_t conn_id);

#endif /* PGP_SETTINGS_SERVICE_H */
