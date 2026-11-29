#ifndef PHONE_NAMES_H
#define PHONE_NAMES_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_gap_ble_api.h"

// Reads each connected phone's own Bluetooth name (its GAP Device Name, e.g.
// "Redmi Pad SE") over the link it already has open, and shows it on the
// phone's row instead of "Phone 1".., using a GATT client on the same link.

// register the GATT client (after Bluedroid is enabled)
bool phone_names_init();

// a Bluetooth link opened / closed (GATTS connect / disconnect)
void phone_names_link_opened(uint16_t conn_id, const esp_bd_addr_t bda, esp_ble_addr_type_t addr_type);
void phone_names_link_closed(uint16_t conn_id);

// the phone on this link finished the GO Plus handshake: read its name
void phone_names_fetch(uint16_t conn_id);

#endif /* PHONE_NAMES_H */
