#ifndef PGP_GAP_H
#define PGP_GAP_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_gap_ble_api.h"

static const uint8_t ADV_CONFIG_FLAG = (1 << 0);
static const uint8_t SCAN_RSP_CONFIG_FLAG = (1 << 1);
extern uint8_t adv_config_done;

// start BT advertising if we have fewer connections than configured
void advertise_if_needed();

// true while there are fewer phones than configured and a Bluetooth link is free
bool pgp_should_advertise();

// a Bluetooth link opened / closed (GATTS connect / disconnect): keeps
// advertising going while slots are free
void pgp_link_opened();
void pgp_link_closed();

// links open right now, handshake finished or not
int pgp_open_links();

// whether the device is advertising right now
bool pgp_is_advertising();

// explicitly start BT advertising
void pgp_advertise();

// explicitly stop BT advertising
void pgp_advertise_stop();

void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);

#endif /* PGP_GAP_H */
