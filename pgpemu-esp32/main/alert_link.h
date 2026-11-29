#ifndef ALERT_LINK_H
#define ALERT_LINK_H

// Receives the alert lines from the two Plus+ boards (their D6 TX) on UART1
// and UART2, 115200 8N1, receive only:
//   A1 HB <0|1>     heartbeat, 1 = connected to Pokemon GO
//   A1 EV <event>   BAG_FULL, BOX_FULL, NO_BALLS, CAUGHT, FLED, ITEMS
// A pin of -1 (GPIO_NUM_NC) leaves that input off.
void alert_link_init(int rx_gpio_plus1, int rx_gpio_plus2);

// parse one received line for an account (also used by tests)
void alert_link_handle_line(int account, const char *line);

#endif /* ALERT_LINK_H */
