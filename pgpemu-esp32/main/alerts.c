#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "alerts.h"

#include "alert_link.h"
#include "board_pins.h"
#include "daily_stats.h"
#include "oled.h"
#include "settings.h"

static const char ALERTS_TAG[] = "alerts";

// a Plus+ that has not sent a heartbeat for this long shows "no signal"
static const TickType_t REMOTE_TIMEOUT = pdMS_TO_TICKS(15000);
static const TickType_t TASK_PERIOD = pdMS_TO_TICKS(250);
static const TickType_t SCREEN_PERIOD = pdMS_TO_TICKS(1000);

// Buzz patterns: on/off times in ms, 0-terminated.
// Pokemon storage full is the strongest, item bag full only taps once.
static const uint16_t BUZZ_BOX_FULL[] = {2500, 0};          // 2.5 s
static const uint16_t BUZZ_NO_BALLS[] = {1500, 0};          // 1.5 s
static const uint16_t BUZZ_BAG_FULL[] = {120, 150, 120, 0}; // two short taps, once
static const uint16_t BUZZ_CATCH[] = {300, 0};              // one short buzz
// disconnect: short long short long, short short long long (once)
#define BZ_S 150
#define BZ_L 500
#define BZ_GAP 150
static const uint16_t BUZZ_DISCONNECT[] = {BZ_S, BZ_GAP, BZ_L, BZ_GAP, BZ_S, BZ_GAP, BZ_L, BZ_GAP,
                                           BZ_S, BZ_GAP, BZ_S, BZ_GAP, BZ_L, BZ_GAP, BZ_L, 0};
// "Nonstop": storage full and out of balls buzz in bursts until fixed or
// acknowledged: 15 s of the pattern, 1 min quiet, 15 s again, ...
static const TickType_t BOX_FULL_PERIOD = pdMS_TO_TICKS(3500); // 2.5 s on, 1 s off
static const TickType_t NO_BALLS_PERIOD = pdMS_TO_TICKS(5000); // 1.5 s on, 3.5 s off
static const TickType_t BURST_ON = pdMS_TO_TICKS(15000);       // 15 s buzzing
static const TickType_t BURST_CYCLE = pdMS_TO_TICKS(75000);    // then 60 s quiet
// The game shows storage full / out of balls again at every encounter or spin
// while it lasts. One not shown again for this long clears itself, so an
// account whose storage was emptied stops buzzing without waiting for a catch.
static const TickType_t URGENT_EXPIRY = pdMS_TO_TICKS(5 * 60000);

#define PROBLEM_BIT(p) ((uint8_t)(1u << (p)))
#define PROBLEM_KINDS 4 // index = alert_problem_t (0 = ALERT_NONE unused)
// problems that keep buzzing; item bag full only taps once
#define URGENT_PROBLEMS (PROBLEM_BIT(ALERT_BOX_FULL) | PROBLEM_BIT(ALERT_NO_BALLS))

typedef struct
{
    bool seen;      // Plus+: heard at least once; local: unused (slots always shown)
    bool game;      // connected to Pokemon GO
    bool was_playing; // was in game since boot: losing the game now means "disconnected"
    bool disc_alert;  // dropped out of the game, not acknowledged yet
    TickType_t last_heard;
    uint8_t problems; // PROBLEM_BIT(alert_problem_t) for each current problem
    bool acked;       // all current problems acknowledged
    TickType_t since[PROBLEM_KINDS];     // first seen
    TickType_t last_seen[PROBLEM_KINDS]; // last reported by the game
    char phone_name[ALERT_PHONE_NAME_LEN]; // phone rows: the phone's Bluetooth name
} account_t;

// account states, also sent to the settings page (alerts_describe)
enum
{
    ST_HIDDEN = 0,
    ST_OK = 1,           // in game
    ST_NO_GAME = 2,      // Plus+ heard, not in game since boot
    ST_NO_SIGNAL = 3,    // Plus+ not heard for REMOTE_TIMEOUT
    ST_DISCONNECTED = 4, // was in game, isn't now
    ST_WAITING = 5,      // phone slot, no phone connected since boot
};
#define ST_DROPPED(s) ((s) == ST_NO_SIGNAL || (s) == ST_DISCONNECTED)

static account_t accounts[ALERT_ACCOUNT_COUNT];
static SemaphoreHandle_t lock = NULL;

// set by a new problem (PROBLEM_BIT) / a catch, taken by the task
static uint8_t pending_problem = 0;
static bool pending_catch = false;
static int prev_state[ALERT_ACCOUNT_COUNT]; // task only: last ST_* per account

// screen sleep
static volatile bool wake_request = true; // set by alerts_wake(), taken by the task
static volatile bool screen_on = true;
static TickType_t last_activity = 0;
static TickType_t last_buzz = 0;
static TickType_t burst_start = 0; // start of the current 15 s / 1 min cycle
static bool test_active = false;

static const alert_problem_t ALL_PROBLEMS[] = {ALERT_BAG_FULL, ALERT_BOX_FULL, ALERT_NO_BALLS};

static const char *const DEFAULT_NAMES[ALERT_ACCOUNT_COUNT] = {
    "Plus+ 1", "Plus+ 2", "Phone 1", "Phone 2", "Phone 3", "Phone 4", "Phone 5", "Phone 6"};

const char *alerts_problem_code(alert_problem_t problem)
{
    switch (problem)
    {
    case ALERT_BAG_FULL:
        return "BAG_FULL";
    case ALERT_BOX_FULL:
        return "BOX_FULL";
    case ALERT_NO_BALLS:
        return "NO_BALLS";
    default:
        return "NONE";
    }
}

static const char *problem_label(alert_problem_t problem)
{
    switch (problem)
    {
    case ALERT_BAG_FULL:
        return "ITEM FULL"; // item bag full: can't spin
    case ALERT_BOX_FULL:
        return "PKMN FULL"; // Pokemon storage full: can't catch
    case ALERT_NO_BALLS:
        return "NO BALLS";
    default:
        return "";
    }
}

alert_problem_t alerts_problem_from_code(const char *code)
{
    if (!code)
        return ALERT_NONE;
    if (strcmp(code, "BAG_FULL") == 0)
        return ALERT_BAG_FULL;
    if (strcmp(code, "BOX_FULL") == 0)
        return ALERT_BOX_FULL;
    if (strcmp(code, "NO_BALLS") == 0)
        return ALERT_NO_BALLS;
    return ALERT_NONE;
}

static bool valid(int account)
{
    return account >= 0 && account < ALERT_ACCOUNT_COUNT && lock != NULL;
}

// a phone row shows the phone's own Bluetooth name once known, else the name
// set on the page, else "Phone N"
static void get_name(int account, const account_t *a, char *out, size_t len)
{
    out[0] = 0;
    if (a && a->phone_name[0])
    {
        strncpy(out, a->phone_name, len - 1);
        out[len - 1] = 0;
        return;
    }
    if (xSemaphoreTake(settings.mutex, pdMS_TO_TICKS(100)))
    {
        strncpy(out, settings.alert_names[account], len - 1);
        out[len - 1] = 0;
        xSemaphoreGive(settings.mutex);
    }
    if (!out[0])
    {
        strncpy(out, DEFAULT_NAMES[account], len - 1);
        out[len - 1] = 0;
    }
}

void alerts_report_problem(int account, alert_problem_t problem)
{
    if (!valid(account) || problem == ALERT_NONE)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    account_t *a = &accounts[account];
    a->seen = true;
    a->last_seen[problem] = xTaskGetTickCount();
    if (!(a->problems & PROBLEM_BIT(problem)))
    {
        a->problems |= PROBLEM_BIT(problem);
        a->acked = false;
        a->since[problem] = xTaskGetTickCount();
        pending_problem |= PROBLEM_BIT(problem);
        ESP_LOGW(ALERTS_TAG, "account %d: %s", account, alerts_problem_code(problem));
    }
    xSemaphoreGive(lock);
}

// lock held
static void clear_problems(int account, uint8_t mask)
{
    account_t *a = &accounts[account];
    for (int k = 0; k < sizeof(ALL_PROBLEMS) / sizeof(ALL_PROBLEMS[0]); k++)
    {
        alert_problem_t p = ALL_PROBLEMS[k];
        if (a->problems & mask & PROBLEM_BIT(p))
        {
            ESP_LOGI(ALERTS_TAG, "account %d: %s cleared", account, alerts_problem_code(p));
        }
    }
    a->problems &= ~mask;
    if (!a->problems)
    {
        a->acked = false;
    }
}

void alerts_report_success(int account, alert_success_t what)
{
    if (!valid(account))
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    // a throw proves there was storage room and a ball. A spin proves there was
    // bag space, and usually brings balls (the Plus "no balls" light also means
    // "PokeStop out of range", which a working spin rules out).
    uint8_t fixed = what == ALERT_OK_SPUN ? PROBLEM_BIT(ALERT_BAG_FULL) | PROBLEM_BIT(ALERT_NO_BALLS)
                                          : PROBLEM_BIT(ALERT_BOX_FULL) | PROBLEM_BIT(ALERT_NO_BALLS);
    clear_problems(account, fixed);
    if (what == ALERT_OK_CAUGHT)
    {
        pending_catch = true;
    }
    xSemaphoreGive(lock);
}

void alerts_local_connection(int account, bool connected)
{
    if (!valid(account))
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    // a phone slot is not tied to one account across reconnects, so a
    // disconnect clears the slot's problems; the row then shows "disconnected"
    bool disc_alert = accounts[account].disc_alert;
    char phone_name[ALERT_PHONE_NAME_LEN];
    memcpy(phone_name, accounts[account].phone_name, sizeof(phone_name));
    memset(&accounts[account], 0, sizeof(account_t));
    if (!connected)
    {
        // keep the name: the row says which phone dropped out
        memcpy(accounts[account].phone_name, phone_name, sizeof(phone_name));
    }
    accounts[account].seen = true;
    accounts[account].game = connected;
    accounts[account].was_playing = true;
    accounts[account].disc_alert = !connected && disc_alert;
    accounts[account].last_heard = xTaskGetTickCount();
    xSemaphoreGive(lock);
}

void alerts_set_phone_name(int account, const char *name)
{
    if (!valid(account) || !name)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    strncpy(accounts[account].phone_name, name, ALERT_PHONE_NAME_LEN - 1);
    accounts[account].phone_name[ALERT_PHONE_NAME_LEN - 1] = 0;
    xSemaphoreGive(lock);
}

void alerts_remote_off(int account)
{
    if (!valid(account) || account >= ALERT_ACC_LOCAL0)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    char name[ALERT_PHONE_NAME_LEN];
    memcpy(name, accounts[account].phone_name, sizeof(name));
    memset(&accounts[account], 0, sizeof(account_t)); // not seen: row hidden
    memcpy(accounts[account].phone_name, name, sizeof(name));
    prev_state[account] = 0;
    xSemaphoreGive(lock);
    ESP_LOGI(ALERTS_TAG, "account %d: alert link turned off on the Plus+", account);
}

void alerts_remote_heartbeat(int account, bool game)
{
    if (!valid(account))
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    accounts[account].seen = true;
    accounts[account].game = game;
    accounts[account].was_playing = accounts[account].was_playing || game;
    accounts[account].last_heard = xTaskGetTickCount();
    xSemaphoreGive(lock);
}

bool alerts_wake()
{
    bool was_off = !screen_on;
    wake_request = true;
    return was_off;
}

void alerts_ack_all()
{
    if (!lock)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
    {
        if (accounts[i].problems)
        {
            accounts[i].acked = true;
        }
        accounts[i].disc_alert = false;
    }
    pending_problem = 0;
    xSemaphoreGive(lock);
    ESP_LOGI(ALERTS_TAG, "problems acknowledged");
}

bool alerts_has_unacked()
{
    if (!lock)
        return false;
    bool any = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
    {
        any = any || (accounts[i].problems && !accounts[i].acked) || accounts[i].disc_alert;
    }
    xSemaphoreGive(lock);
    return any;
}

void alerts_test_toggle()
{
    if (!lock)
        return;
    if (!test_active)
    {
        ESP_LOGI(ALERTS_TAG, "test: simulated problems on both Plus+ rows");
        // show unseen rows without pretending they are in game (a fake "in
        // game" would turn into a disconnect alert at the next real heartbeat)
        xSemaphoreTake(lock, portMAX_DELAY);
        for (int i = ALERT_ACC_PLUS1; i <= ALERT_ACC_PLUS2; i++)
        {
            if (!accounts[i].seen)
            {
                accounts[i].seen = true;
                accounts[i].last_heard = xTaskGetTickCount();
            }
        }
        xSemaphoreGive(lock);
        alerts_report_problem(ALERT_ACC_PLUS1, ALERT_BOX_FULL);
        alerts_report_problem(ALERT_ACC_PLUS1, ALERT_BAG_FULL);
        alerts_report_problem(ALERT_ACC_PLUS2, ALERT_NO_BALLS);
        test_active = true;
    }
    else
    {
        ESP_LOGI(ALERTS_TAG, "test: cleared");
        xSemaphoreTake(lock, portMAX_DELAY);
        clear_problems(ALERT_ACC_PLUS1, 0xff);
        clear_problems(ALERT_ACC_PLUS2, 0xff);
        xSemaphoreGive(lock);
        test_active = false;
    }
}

void alerts_test_disconnect()
{
    if (!lock)
        return;
    ESP_LOGI(ALERTS_TAG, "test: Plus+ 1 in game, then disconnected (its next heartbeat restores the real state)");
    alerts_remote_heartbeat(ALERT_ACC_PLUS1, true);
    vTaskDelay(pdMS_TO_TICKS(1000)); // let the alert task see it in game
    alerts_remote_heartbeat(ALERT_ACC_PLUS1, false);
}

// "NONE" or e.g. "BAG_FULL+BOX_FULL"
static void problem_codes(uint8_t problems, char *out, size_t len)
{
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < sizeof(ALL_PROBLEMS) / sizeof(ALL_PROBLEMS[0]); k++)
    {
        if (problems & PROBLEM_BIT(ALL_PROBLEMS[k]))
        {
            n += snprintf(out + n, len - n, "%s%s", n ? "+" : "", alerts_problem_code(ALL_PROBLEMS[k]));
            if (n >= len)
                break;
        }
    }
    if (!out[0])
        snprintf(out, len, "NONE");
}

// how long the oldest current problem has been there, 0 without problems
static uint32_t oldest_age_s(const account_t *a, TickType_t now)
{
    TickType_t oldest = 0;
    for (int k = 0; k < sizeof(ALL_PROBLEMS) / sizeof(ALL_PROBLEMS[0]); k++)
    {
        alert_problem_t p = ALL_PROBLEMS[k];
        if ((a->problems & PROBLEM_BIT(p)) && now - a->since[p] > oldest)
            oldest = now - a->since[p];
    }
    return oldest * portTICK_PERIOD_MS / 1000;
}

// phone slots shown on the screen and page: the "phones at once" setting
static int phone_slots()
{
    int n = get_setting_uint8(&settings.target_active_connections);
    return n > ALERT_ACCOUNT_COUNT - ALERT_ACC_LOCAL0 ? ALERT_ACCOUNT_COUNT - ALERT_ACC_LOCAL0 : n;
}

// ST_* state of an account
static int account_state(const account_t *a, int i, TickType_t now)
{
    if (i >= ALERT_ACC_LOCAL0)
    {
        if (a->game)
            return ST_OK;
        if (a->was_playing)
            return ST_DISCONNECTED;
        return i - ALERT_ACC_LOCAL0 < phone_slots() ? ST_WAITING : ST_HIDDEN;
    }
    if (!a->seen)
        return ST_HIDDEN;
    if (now - a->last_heard > REMOTE_TIMEOUT)
        return ST_NO_SIGNAL;
    if (a->game)
        return ST_OK;
    return a->was_playing ? ST_DISCONNECTED : ST_NO_GAME;
}

size_t alerts_describe(char *out, size_t len)
{
    if (!out || len == 0)
        return 0;
    out[0] = 0;
    if (!lock)
        return 0;

    account_t copy[ALERT_ACCOUNT_COUNT];
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(copy, accounts, sizeof(copy));
    xSemaphoreGive(lock);

    TickType_t now = xTaskGetTickCount();
    size_t n = 0;
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
    {
        int state = account_state(&copy[i], i, now);
        if (state == 0 && !copy[i].problems)
            continue;
        char name[ALERT_PHONE_NAME_LEN];
        get_name(i, &copy[i], name, sizeof(name));
        for (char *c = name; *c; c++)
        {
            if (*c == ',' || *c == '\n')
                *c = ' ';
        }
        char codes[40];
        problem_codes(copy[i].problems, codes, sizeof(codes));
        uint32_t age = oldest_age_s(&copy[i], now);
        int w = snprintf(out + n, len - n, "%d,%s,%d,%s,%d,%u,%d\n", i, name, state,
                         codes, copy[i].acked ? 1 : 0, (unsigned)age, copy[i].disc_alert ? 1 : 0);
        if (w < 0 || (size_t)w >= len - n)
        {
            break;
        }
        n += w;
    }
    return n;
}

// ---- vibration ----

static void motor(bool on)
{
    if (BOARD_GPIO_VIBRATION >= 0)
    {
        gpio_set_level(BOARD_GPIO_VIBRATION, on ? 1 : 0);
    }
}

static void buzz(const uint16_t *pattern)
{
    for (int i = 0; pattern[i]; i++)
    {
        motor(i % 2 == 0);
        vTaskDelay(pdMS_TO_TICKS(pattern[i]));
    }
    motor(false);
}

void alerts_buzz_demo()
{
    static const struct
    {
        const char *name;
        const uint16_t *pattern;
    } demo[] = {
        {"Pokemon storage full", BUZZ_BOX_FULL},
        {"out of balls", BUZZ_NO_BALLS},
        {"item bag full", BUZZ_BAG_FULL},
        {"catch", BUZZ_CATCH},
        {"disconnected", BUZZ_DISCONNECT},
    };
    for (int i = 0; i < sizeof(demo) / sizeof(demo[0]); i++)
    {
        ESP_LOGI(ALERTS_TAG, "buzz demo: %s", demo[i].name);
        buzz(demo[i].pattern);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

// ---- screen ----

static void fit(char *dst, const char *src, int width)
{
    int i = 0;
    for (; src[i] && i < width; i++)
        dst[i] = src[i];
    for (; i < width; i++)
        dst[i] = ' ';
    dst[width] = 0;
}

static void format_age(char *out, size_t len, uint32_t seconds)
{
    if (seconds < 60)
        snprintf(out, len, "%us", (unsigned)seconds);
    else if (seconds < 3600)
        snprintf(out, len, "%um", (unsigned)(seconds / 60));
    else
        snprintf(out, len, "%uh", (unsigned)(seconds / 3600));
}

// one problem: "PKMN FULL"; two: short names, "PKMN+ITEM"; three: "3 PROBLEMS"
static void problem_screen_label(uint8_t problems, char *out, size_t len)
{
    // Pokemon storage, item bag, balls: same order as the settings page
    static const alert_problem_t ORDER[] = {ALERT_BOX_FULL, ALERT_BAG_FULL, ALERT_NO_BALLS};
    static const char *const SHORT[] = {"PKMN", "ITEM", "BALLS"};
    int count = 0;
    alert_problem_t only = ALERT_NONE;
    for (int k = 0; k < 3; k++)
    {
        if (problems & PROBLEM_BIT(ORDER[k]))
        {
            count++;
            only = ORDER[k];
        }
    }
    if (count == 1)
    {
        snprintf(out, len, "%s", problem_label(only));
        return;
    }
    if (count >= 3)
    {
        snprintf(out, len, "3 PROBLEMS");
        return;
    }
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < 3 && n < len; k++)
    {
        if (problems & PROBLEM_BIT(ORDER[k]))
            n += snprintf(out + n, len - n, "%s%s", n ? "+" : "", SHORT[k]);
    }
}

static void draw_screen(const account_t *acc, TickType_t now)
{
    int order[ALERT_ACCOUNT_COUNT];
    int states[ALERT_ACCOUNT_COUNT];
    int count = 0, problems = 0, unacked = 0, ok = 0;
    for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
        states[i] = account_state(&acc[i], i, now);

    // unacknowledged alerts first, then acknowledged ones, then the rest.
    // A disconnected account shows that instead of its old problems.
    for (int pass = 0; pass < 3; pass++)
    {
        for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
        {
            bool dropped = ST_DROPPED(states[i]);
            bool has = acc[i].problems && !dropped;
            bool alert = (has && !acc[i].acked) || acc[i].disc_alert;
            bool attention = has || dropped;
            if (states[i] == ST_HIDDEN && !has)
                continue;
            if ((pass == 0 && alert) || (pass == 1 && attention && !alert) || (pass == 2 && !attention))
            {
                order[count++] = i;
                problems += attention;
                unacked += alert;
                ok += !attention && states[i] == ST_OK;
            }
        }
    }

    // 128x32: summary + 3 accounts; 128x64: summary + 6 accounts + footer.
    // With more accounts than fit, page through them every 3 s.
    const int rows = oled_rows();
    const int per_page = rows >= 8 ? 6 : rows - 1;
    const int pages = count > per_page ? (count + per_page - 1) / per_page : 1;
    const int page = pages > 1 ? (int)((now / pdMS_TO_TICKS(3000)) % pages) : 0;

    char line[48];
    char page_info[24] = "";
    if (pages > 1)
        snprintf(page_info, sizeof(page_info), " %d/%d", page + 1, pages);

    oled_clear();
    if (problems)
        snprintf(line, sizeof(line), "%d PROBLEM%s ok:%d%s", problems, problems > 1 ? "S" : "", ok, page_info);
    else if (count)
        snprintf(line, sizeof(line), "ALL OK  ok:%d%s", ok, page_info);
    else
        snprintf(line, sizeof(line), "GO+ HUB  waiting");
    oled_text(0, line, unacked > 0);

    for (int r = 0; r < per_page && page * per_page + r < count; r++)
    {
        int i = order[page * per_page + r];
        const account_t *a = &acc[i];
        char name[ALERT_PHONE_NAME_LEN], status[32];
        get_name(i, a, name, sizeof(name));
        int state = states[i];
        bool dropped = ST_DROPPED(state);
        if (dropped)
        {
            snprintf(status, sizeof(status), "%s", state == ST_NO_SIGNAL ? "NO SIGNAL" : "DISCONNECTED");
        }
        else if (a->problems)
        {
            char age[8], label[24];
            format_age(age, sizeof(age), oldest_age_s(a, now));
            problem_screen_label(a->problems, label, sizeof(label));
            snprintf(status, sizeof(status), "%s %s", label, age);
            if (strlen(status) > 12)
                snprintf(status, sizeof(status), "%s", label); // no room for the age

        }
        else
        {
            snprintf(status, sizeof(status), "%s", state == ST_OK ? "ok" : state == ST_NO_GAME ? "no game" : "waiting");
        }
        // 21 columns: name 8, space, status 12 ("PKMN FULL 3m", "DISCONNECTED")
        char left[10], right[13];
        fit(left, name, 8);
        fit(right, status, 12);
        snprintf(line, sizeof(line), "%s %s", left, right);
        oled_text(1 + r, line, (a->problems && !dropped && !a->acked) || a->disc_alert);
    }

    if (unacked && rows >= 8)
        oled_text(7, "BOOT button = OK", false);
    oled_flush();
}

// ---- task ----

static void alerts_task(void *arg)
{
    TickType_t last_screen = 0;
    ESP_LOGI(ALERTS_TAG, "task start");

    while (true)
    {
        TickType_t now = xTaskGetTickCount();
        account_t copy[ALERT_ACCOUNT_COUNT];

        bool vibrate = get_setting(&settings.alert_vibrate);
        bool catch_buzz = get_setting(&settings.alert_catch_buzz);
        bool nonstop = get_setting(&settings.alert_nonstop);
        bool disc_buzz = get_setting(&settings.alert_disconnect_buzz);
        uint32_t screen_ticks = pdMS_TO_TICKS((uint32_t)get_setting_uint8(&settings.alert_screen_timeout) * 10000);
        uint32_t repeat_ticks = pdMS_TO_TICKS((uint32_t)get_setting_uint8(&settings.alert_repeat_min) * 60000);

        // states first (outside the lock: phone_slots() takes the settings mutex)
        xSemaphoreTake(lock, portMAX_DELAY);
        memcpy(copy, accounts, sizeof(copy));
        xSemaphoreGive(lock);
        int states[ALERT_ACCOUNT_COUNT];
        for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
            states[i] = account_state(&copy[i], i, now);

        xSemaphoreTake(lock, portMAX_DELAY);
        // an account that was in game and dropped out: one disconnect buzz
        bool disconnected = false;
        bool alert_open = false; // something unacknowledged: keeps the screen on
        uint8_t urgent = 0; // unacknowledged storage full / out of balls of accounts still in game
        for (int i = 0; i < ALERT_ACCOUNT_COUNT; i++)
        {
            if (prev_state[i] == ST_OK && ST_DROPPED(states[i]))
            {
                accounts[i].disc_alert = true;
                disconnected = true;
                ESP_LOGW(ALERTS_TAG, "account %d: %s", i, states[i] == ST_NO_SIGNAL ? "no signal" : "disconnected");
            }
            else if (states[i] == ST_OK)
            {
                accounts[i].disc_alert = false;
            }
            prev_state[i] = states[i];
            for (int k = 0; k < sizeof(ALL_PROBLEMS) / sizeof(ALL_PROBLEMS[0]); k++)
            {
                alert_problem_t p = ALL_PROBLEMS[k];
                if ((accounts[i].problems & URGENT_PROBLEMS & PROBLEM_BIT(p)) &&
                    now - accounts[i].last_seen[p] >= URGENT_EXPIRY)
                {
                    ESP_LOGI(ALERTS_TAG, "account %d: %s not shown again for 5 min", i, alerts_problem_code(p));
                    clear_problems(i, PROBLEM_BIT(p));
                }
            }
            if (!accounts[i].acked && !ST_DROPPED(states[i]))
                urgent |= accounts[i].problems & URGENT_PROBLEMS;
            alert_open = alert_open || accounts[i].disc_alert ||
                         (accounts[i].problems && !accounts[i].acked && !ST_DROPPED(states[i]));
        }
        memcpy(copy, accounts, sizeof(copy));
        bool woke = wake_request || pending_problem || disconnected;
        wake_request = false;
        uint8_t fresh = pending_problem;
        bool caught = pending_catch;
        pending_problem = 0;
        pending_catch = false;

        // Disconnect: its own pattern, once. Storage full (strongest) or out of
        // balls: buzz when it appears, then in 15 s bursts every minute ("nonstop")
        // until fixed or acknowledged, or once every "remind" minutes. Item bag full: two short taps, once.
        const uint16_t *pattern = NULL;
        bool pattern_on = vibrate;
        if (disconnected && disc_buzz)
        {
            pattern = BUZZ_DISCONNECT;
            pattern_on = true;
            pending_problem |= fresh; // a new problem buzzes next time round
            fresh = 0;
        }
        else if (urgent)
        {
            bool box = urgent & PROBLEM_BIT(ALERT_BOX_FULL);
            TickType_t period = box ? BOX_FULL_PERIOD : NO_BALLS_PERIOD;
            if (fresh & URGENT_PROBLEMS)
            {
                burst_start = now;
            }
            bool in_burst = (now - burst_start) % BURST_CYCLE < BURST_ON;
            bool due = nonstop ? in_burst && now - last_buzz >= period
                               : repeat_ticks > 0 && now - last_buzz >= repeat_ticks;
            if ((fresh & URGENT_PROBLEMS) || due)
            {
                pattern = box ? BUZZ_BOX_FULL : BUZZ_NO_BALLS;
                last_buzz = now;
            }
        }
        if (!pattern && (fresh & PROBLEM_BIT(ALERT_BAG_FULL)))
        {
            pattern = BUZZ_BAG_FULL;
        }
        xSemaphoreGive(lock);

        // Screen sleep: on after a new alert, a disconnect, BOOT, a Plus+ that
        // moved (alerts_wake) or at boot; stays on while anything is
        // unacknowledged; off after the timeout (0 = never off).
        if (woke || alert_open)
            last_activity = now;
        bool want_on = screen_ticks == 0 || now - last_activity < screen_ticks;
        bool turned_on = false;
        if (want_on != screen_on)
        {
            oled_power(want_on);
            screen_on = want_on;
            turned_on = want_on;
            ESP_LOGI(ALERTS_TAG, "screen %s", want_on ? "on" : "off");
        }
        if (screen_on && (now - last_screen >= SCREEN_PERIOD || pattern || turned_on))
        {
            draw_screen(copy, now);
            last_screen = now;
        }
        if (pattern && pattern_on)
        {
            buzz(pattern);
        }
        else if (caught && catch_buzz)
        {
            buzz(BUZZ_CATCH);
        }
        daily_stats_tick();
        vTaskDelay(TASK_PERIOD);
    }
}

void alerts_init()
{
    if (lock)
        return;
    lock = xSemaphoreCreateMutex();
    memset(accounts, 0, sizeof(accounts));
    daily_stats_init();

    if (BOARD_GPIO_VIBRATION >= 0)
    {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << BOARD_GPIO_VIBRATION,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = 0,
            .pull_down_en = 0,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        motor(false);
    }

    oled_init(BOARD_GPIO_OLED_SDA, BOARD_GPIO_OLED_SCL);
    alert_link_init(BOARD_GPIO_ALERT_RX1, BOARD_GPIO_ALERT_RX2);

    xTaskCreate(alerts_task, "alerts", 4096, NULL, 6, NULL);
}
