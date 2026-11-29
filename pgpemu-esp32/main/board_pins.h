#ifndef BOARD_PINS_H
#define BOARD_PINS_H

#include "sdkconfig.h"
#include "driver/gpio.h"

// Pin map per chip target.
//
// RGB LED: one pin per colour, active-low (LED from 3V3 through a resistor
// to the pin, the pin pulls low to light it), the same as upstream pgpemu.

#if CONFIG_IDF_TARGET_ESP32S3
// Seeed XIAO ESP32-S3
//   Button: the on-board BOOT button (GPIO0). No wiring needed. An external
//           button from GPIO0 to GND also works.
//   LEDs:   D8 = GPIO7 (red), D9 = GPIO8 (green), D10 = GPIO9 (blue)
//   Status: the on-board orange user LED (GPIO21, lights when driven low)
//           mirrors the RGB LED: on whenever any colour is on.
#define BOARD_GPIO_BUTTON GPIO_NUM_0
#define BOARD_GPIO_LED_RED GPIO_NUM_7
#define BOARD_GPIO_LED_GREEN GPIO_NUM_8
#define BOARD_GPIO_LED_BLUE GPIO_NUM_9
#define BOARD_GPIO_LED_STATUS GPIO_NUM_21

// Alert hub (see ALERT-HUB.md)
//   OLED SSD1306 I2C: D4 = GPIO5 (SDA), D5 = GPIO6 (SCL)
//   Vibration motor module IN: D3 = GPIO4 (high = buzz)
//   Plus+ #1 alert line (its D6 TX): D1 = GPIO2, UART1 RX
//   Plus+ #2 alert line (its D6 TX): D2 = GPIO3, UART2 RX
#define BOARD_GPIO_OLED_SDA GPIO_NUM_5
#define BOARD_GPIO_OLED_SCL GPIO_NUM_6
#define BOARD_GPIO_VIBRATION GPIO_NUM_4
#define BOARD_GPIO_ALERT_RX1 GPIO_NUM_2
#define BOARD_GPIO_ALERT_RX2 GPIO_NUM_3
#else
// Upstream ESP32-WROOM-32 layout
#define BOARD_GPIO_BUTTON GPIO_NUM_14
#define BOARD_GPIO_LED_RED GPIO_NUM_27
#define BOARD_GPIO_LED_GREEN GPIO_NUM_26
#define BOARD_GPIO_LED_BLUE GPIO_NUM_25
#define BOARD_GPIO_LED_STATUS GPIO_NUM_NC

// no alert hub hardware on the upstream board layout
#define BOARD_GPIO_OLED_SDA GPIO_NUM_NC
#define BOARD_GPIO_OLED_SCL GPIO_NUM_NC
#define BOARD_GPIO_VIBRATION GPIO_NUM_NC
#define BOARD_GPIO_ALERT_RX1 GPIO_NUM_NC
#define BOARD_GPIO_ALERT_RX2 GPIO_NUM_NC
#endif

#endif /* BOARD_PINS_H */
