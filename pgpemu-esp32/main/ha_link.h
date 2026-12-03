#ifndef HA_LINK_H
#define HA_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Home Assistant link: joins WiFi and publishes to an MQTT broker (e.g. the
// Mosquitto add-on) with Home Assistant discovery, so every account shows up
// as entities by itself. Off until WiFi and the broker are set on the settings
// page. See ALERT-HUB.md, "Home Assistant".
//
// Topics (base "gohub"):
//   gohub/status   online / offline (retained, last will)
//   gohub/state    JSON with every row (retained), on change and every 60 s
//   gohub/event    {"event_type": problem|battery|disconnect|info, "text": ...}
//   gohub/cmd/ack  any payload: acknowledge alerts (stop buzzing)

// field ids for the settings page (first byte of a write)
typedef enum
{
    HA_FIELD_SSID = 1,
    HA_FIELD_WIFI_PASS = 2,
    HA_FIELD_BROKER = 3, // mqtt://host:1883
    HA_FIELD_MQTT_USER = 4,
    HA_FIELD_MQTT_PASS = 5,
    HA_FIELD_ENABLE = 6, // value "1" / "0": save everything and (re)connect
    // away from home (v11): a second WiFi (phone hotspot) and Automate
    HA_FIELD_HOTSPOT_SSID = 7,
    HA_FIELD_HOTSPOT_PASS = 8,
    HA_FIELD_AUTOMATE_TO = 9,     // Google account the Automate app uses
    HA_FIELD_AUTOMATE_SECRET = 10, // from llamalab.com/automate/cloud
    HA_FIELD_AUTOMATE_DEVICE = 11, // optional: brand of the phone, case-sensitive
    HA_FIELD_AUTOMATE_MODE = 12,  // "0" off, "1" when Home Assistant isn't reachable, "2" always
    HA_FIELD_HOTSPOT_ON = 13,     // v12: "1" use the hotspot when away, "0" don't (keeps it saved)
} ha_field_t;

// reads the saved settings and connects if enabled; call once after Bluetooth
void ha_link_init();

// a settings page write: [field id][value]; returns false if rejected
bool ha_link_set_field(const uint8_t *v, uint16_t len);

// ASCII for the settings page (no passwords):
// "enabled=1;ssid=..;broker=..;user=..;pass_set=1;wifi=..;ip=..;mqtt=..;
//  hotspot=..;net=home|hotspot;am_to=..;am_secret_set=1;am_device=..;am_mode=1;am_last=.."
size_t ha_link_describe(char *out, size_t len);

// an event-log line, also sent to Home Assistant when connected
void ha_link_event(const char *text);

// "problem", "battery", "disconnect" or "info" for an event-log line
const char *ha_link_event_type(const char *text);

#endif /* HA_LINK_H */
