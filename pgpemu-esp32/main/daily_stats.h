#ifndef DAILY_STATS_H
#define DAILY_STATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Daily catch / flee / spin counts per alert hub account (see ALERT-HUB.md).
//
// The hub has no clock. The settings page sends the phone's time and time
// zone when it connects; days roll over at that local midnight. Until then,
// counts go to a holding bucket that is added to "today" once the time is known.
// A software restart keeps the clock (RTC memory); a power cut does not.

#define STATS_DAYS 7

typedef enum
{
    STAT_CAUGHT = 0,
    STAT_FLED,
    STAT_SPUN,
    STAT_BOX_FULL,
    STAT_NO_BALLS,
    STAT_BAG_FULL,
    STAT_KINDS
} stat_event_t;

// loads the saved counts; call once after NVS is ready
void daily_stats_init();

// count one event for an alert account (ALERT_ACC_*); ignored if account < 0.
// Phone accounts count for the phone on that slot (see below), not the slot.
void daily_stats_count(int account, stat_event_t event);

// Phone rows follow the phone, by its Bluetooth name: the phone on a slot is
// named once known; until then it counts as "Phone <slot+1>". A new name takes
// an unused row, or the row of the phone seen longest ago (its counts cleared).
void daily_stats_phone_named(int slot, const char *name);
// the phone on this slot left
void daily_stats_phone_gone(int slot);

// epoch: Unix time in seconds (UTC); tz_minutes: local offset east of UTC
bool daily_stats_set_time(uint32_t epoch, int16_t tz_minutes);
bool daily_stats_clock_known();
// the time zone the settings page sent last (kept in NVS); false if never sent
bool daily_stats_saved_tz(int16_t *tz_minutes);

// clears every day
void daily_stats_reset();

// saves to NVS when something changed (at most every few minutes); call regularly
void daily_stats_tick();

// ASCII for the settings page, days_ago 0..STATS_DAYS-1:
//   "day,<local day number or -1>,<clock known 0/1>,<today or -1>\n"
//   then one line per account: "<index>,<caught>,<fled>,<spun>,<box full>,<no balls>,<bag full>,<phone name>\n"
//   (the phone name is empty for the Plus+ rows and for phone rows not used yet)
// While the clock is unknown, days_ago 0 shows the holding bucket (day -1).
size_t daily_stats_describe(char *out, size_t len, uint8_t days_ago);

#endif /* DAILY_STATS_H */
