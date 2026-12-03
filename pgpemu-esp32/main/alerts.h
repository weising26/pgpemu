#ifndef ALERTS_H
#define ALERTS_H

#include <stdbool.h>
#include <stddef.h>

// Alert hub: collects "can't catch / can't spin" problems from the Plus+
// boards (alert_link.c) and from this device's own phones (pgp_led_handler.c),
// shows them on the OLED and buzzes the vibration motor. See ALERT-HUB.md.

#define ALERT_ACCOUNT_COUNT 8 // Plus+ 1, Plus+ 2, phones 1-6
#define ALERT_ACC_PLUS1 0
#define ALERT_ACC_PLUS2 1
#define ALERT_ACC_LOCAL0 2 // + client slot 0..3 of this device

typedef enum
{
    ALERT_NONE = 0,
    ALERT_BAG_FULL,
    ALERT_BOX_FULL,
    ALERT_NO_BALLS,
} alert_problem_t;

// starts the alert task, the OLED, the vibration output and the Plus+ inputs
void alerts_init();

typedef enum
{
    ALERT_OK_CAUGHT = 0,
    ALERT_OK_FLED,
    ALERT_OK_SPUN,
} alert_success_t;

// a problem seen on an account (repeats of the same problem are ignored).
// An account can have several problems at once (bag and storage full).
void alerts_report_problem(int account, alert_problem_t problem);
// a catch, flee or PokeStop spin worked: clears the problems that this proves
// fixed (catch or flee: storage full, out of balls; spin: bag full, out of balls).
// A catch also gives the short catch buzz.
void alerts_report_success(int account, alert_success_t what);

// local phone connected/disconnected (account = ALERT_ACC_LOCAL0 + slot)
void alerts_local_connection(int account, bool connected);
// the phone's own Bluetooth name (e.g. "Redmi Pad SE"), or a Plus+ board's
// name from its settings page (A1 NAME): shown on the row instead of
// "Phone 1" / "Plus+ 1". An empty name goes back to the usual one.
#define ALERT_PHONE_NAME_LEN 17 // 16 characters
void alerts_set_phone_name(int account, const char *name);
// a Plus+ turned its alert link off (A1 OFF): hide its row, no alerts
void alerts_remote_off(int account);
// battery voltage reported by a Plus+ board (A1 BAT <mV>); 0 = no battery
void alerts_remote_battery(int account, uint16_t mv);
#define ALERT_BATTERY_LOW_MV 3450  // warn below this
#define ALERT_BATTERY_OK_MV 3600   // and clear above this
// heartbeat from a Plus+ board: game = connected to Pokemon GO
void alerts_remote_heartbeat(int account, bool game);

// stop buzzing and mark every current problem as seen
void alerts_ack_all();
// turn the screen on (it sleeps after the "screen stays on" time); true if it was off
bool alerts_wake();
// a Plus+ moved: wakes the screen only if that board had been still for
// 2 min (picked up), and only with "movement wakes the screen" on. Moving all
// the time (in a bag, walking) never wakes it.
void alerts_wake_motion(int account);
bool alerts_has_unacked();

// toggle simulated problems on both Plus+ rows, to test screen and motor
void alerts_test_toggle();
// make Plus+ 1 drop out of the game once, to test the disconnect alert
void alerts_test_disconnect();
// play each alert's chosen buzz once (storage full, out of balls, item bag
// full, low battery, catch, disconnected, connected); blocks ~25 s
void alerts_buzz_demo();
// settings page "try": play buzz pattern 1..BUZZ_PATTERNS-1 once, from the
// alert task (returns at once)
void alerts_try_buzz(int pattern);

// one line per visible account: "index,name,state,problems,acked,age_s,disc\n"
// state: 1 ok (in game), 2 Plus+ not in game since boot, 3 Plus+ not heard
// (no signal), 4 disconnected (was in game, isn't now), 5 phone slot waiting.
// disc: 1 while a disconnect is not acknowledged. Problems of an account in
// state 3 or 4 are kept but not shown or buzzed until it is back in game.
// problems: NONE, or codes joined with '+' (e.g. "BAG_FULL+BOX_FULL");
// age_s: how long the oldest of them has been there
size_t alerts_describe(char *out, size_t len);

const char *alerts_problem_code(alert_problem_t problem);
alert_problem_t alerts_problem_from_code(const char *code);

#endif /* ALERTS_H */
