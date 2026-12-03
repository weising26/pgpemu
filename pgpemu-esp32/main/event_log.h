#ifndef EVENT_LOG_H
#define EVENT_LOG_H

#include <stddef.h>
#include <stdint.h>

// Recent events (phone connected, problem found or cleared, can't spin, Plus+
// battery low, ...) kept in RAM so the settings page can show them without a
// USB cable. Lost on restart.

#define EVENT_LOG_SIZE 48
#define EVENT_TEXT_LEN 44

void event_log_init();

// printf-style; safe from any task
void event_log_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// ASCII for the settings page, newest first:
//   "now,<uptime s>,<total events>\n" then "<uptime s at the event>,<text>\n"
// skip: how many of the newest events to leave out (to page further back)
size_t event_log_describe(char *out, size_t len, uint8_t skip);

#endif /* EVENT_LOG_H */
