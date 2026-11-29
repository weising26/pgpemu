# Alert hub: 2 × Plus+ (XIAO nRF52840) + 1 × GO Plus (XIAO ESP32-S3)

The XIAO ESP32-S3 running pgpemu is the hub. It collects problems from every
account, buzzes a vibration motor, and lists the accounts on an SSD1306 OLED (0.91" 128×32
by default, or 0.96" 128×64):

- the two Plus+ emulators (nRF52 firmware), each over one wire
- up to 6 phones connected to the ESP32-S3 itself (4 before 2026-11-30)

A problem is something that stops auto-catch or auto-spin:

| Problem | Screen | Cleared by |
|---|---|---|
| Pokémon storage full (can't catch) | `PKMN FULL` | a catch or flee on that account |
| Out of Poké Balls | `NO BALLS` | a catch, flee or spin |
| Item bag full (can't spin) | `ITEM FULL` | a spin |

| Buzz | Pattern | Repeats ("15 s, every minute") |
|---|---|---|
| Pokémon storage full | 2.5 s, the strongest | every 3.5 s for 15 s, then 1 min quiet, until fixed or acknowledged |
| Out of Poké Balls | 1.5 s | every 5 s for 15 s, then 1 min quiet, until fixed or acknowledged |
| Item bag full | two short taps (0.12 s) | never |
| Caught Pokémon | one short buzz (0.3 s) | – |
| Account dropped out of the game | short-long-short-long, short-short-long-long (0.15 s / 0.5 s) | never |

An account can have several problems at once (screen: `PKMN+ITEM`; all
three: `3 PROBLEMS`). Serial `v` plays each buzz once.

A disconnected account shows `DISCONNECTED` (or `NO SIGNAL`) instead of its
problems, and its problems stop buzzing until it is back in game.

In code and on the wire, `BOX_FULL` is Pokémon storage and `BAG_FULL` is the
item bag.

## Wiring

All three boards need a **common ground**. Logic is 3.3 V everywhere.

| From | To | Notes |
|---|---|---|
| ESP32-S3 D4 (GPIO5) | OLED SDA | I2C, address 0x3C or 0x3D. 4-pin module: GND, VCC, SCL, SDA |
| ESP32-S3 D5 (GPIO6) | OLED SCL | |
| ESP32-S3 3V3 / GND | OLED VCC / GND | |
| ESP32-S3 D3 (GPIO4) | Vibration module IN | high = buzz. Use a module with its own transistor and diode, not a bare motor |
| ESP32-S3 3V3 / GND | Vibration module VCC / GND | |
| Plus+ #1 **D6** (TX) | ESP32-S3 D1 (GPIO2) | UART1 RX, 115200 |
| Plus+ #2 **D6** (TX) | ESP32-S3 D2 (GPIO3) | UART2 RX, 115200 |
| Plus+ #1 GND, Plus+ #2 GND | ESP32-S3 GND | **required** unless all run off one supply |

Do **not** use the Plus+ D0 pin for the alert wire. D0 is the Plus+ pairing
reset button: holding it low for 5 s wipes the pairing.

Pins already used on the ESP32-S3: BOOT button GPIO0, orange LED GPIO21, RGB LED
D8/D9/D10 (GPIO7/8/9). Pins are set in `pgpemu-esp32/main/board_pins.h`.

## How problems are detected

Pokémon GO does not send "out of balls" as a message. It sends the GO Plus a
light pattern to flash: steps of colour and duration on the LED characteristic.
Both firmwares classify those patterns with the same rules pgpemu uses
(`pgp_led_handler.c`):

| Pattern | Meaning | Alert |
|---|---|---|
| only white | item bag full, can't spin | BAG_FULL |
| blinking red (red + off) | out of Poké Balls, **or** PokéStop out of range | NO_BALLS |
| solid red (no off steps) | Pokémon storage full, can't catch | BOX_FULL |
| white shakes, then green + blue | caught | clears BOX_FULL, NO_BALLS; catch buzz |
| white shakes, then red | fled (a ball was thrown) | clears BOX_FULL, NO_BALLS |
| red + green + blue, no off | items from a PokéStop | clears BAG_FULL, NO_BALLS |

Limits:

- The game only shows these when it tries to catch or spin, so the alert comes
  with the first attempt that fails.
- "Out of balls" and "PokéStop out of range" use the same pattern, so a
  `NO_BALLS` can be a false alarm. It clears on the next successful catch or spin.
- A success clears only the problems it proves fixed: a spin does not clear
  Pokémon storage full, and a catch does not clear item bag full.
- The Plus+ classification is not confirmed against a real game yet. The Plus+
  LED writes have the same layout as the GO Plus ones, but the error patterns
  themselves have not been observed. Every pattern is logged on the Plus+ USB
  serial as `LED pattern: ... -> <label> | <bytes>`, so the codes can be
  checked (see "Checking the Plus+ codes" below).

## Plus+ → hub wire protocol

Plus+ Serial1 TX on D6 (P1.11), 115200 8N1, one ASCII line per message:

```
A1 HB 1          heartbeat every 5 s and on change: 1 = in game (connected + authenticated), 0 = not
A1 EV BOX_FULL   problem: BAG_FULL, BOX_FULL, NO_BALLS
A1 EV CAUGHT     success: CAUGHT, FLED, ITEMS (clears the problems it proves fixed)
A1 EV MOVE       the Plus+ moved (Sense motion sensor), at most every 2 s, in or
                 out of game: wakes the hub's screen, not a heartbeat
A1 NAME Main     the board's name from the Plus+ settings page (may be empty), at
                 start, on change and every 30 s: shown on its row instead of
                 "Plus+ 1" (empty: back to the usual name)
A1 OFF 1         the Plus+ turned its alert link off: its row is hidden, no
                 "no signal" or disconnect alert, until it sends again
```

**Catch new / catch registered (settings v7, v8):** two switches on the page.
New = yellow light (not in the Pokédex), registered = green light. Both off =
no catching (before v7 the hub still caught new ones with auto-catch off).
Stored as auto-catch (byte 1 bit 0) plus "only new" (byte 1 bit 7, v7, NVS
`catchnew`) or "skip new" (byte 7 bit 0, v8, NVS `catchskipnew`). The log
says `new Pokemon, catch new is off` / `registered Pokemon, catch registered is
off` when it leaves one alone.

Firmware side: `code/nrf_emulator/pgpemu_nrf52_plusplus_exp/pp_alert_link.*`
in the nRF52 project. Hub side: `pgpemu-esp32/main/alert_link.c`.

## Hub behaviour

- **Accounts:** 8 rows: Plus+ 1, Plus+ 2 (by input pin), and Phone 1–6 (this
  device's connection slots). `CONFIG_BT_ACL_CONNECTIONS=6` and
  `CONFIG_BT_CTRL_BLE_MAX_ACT=8` (6 links + advertising). With 6 phones
  connected the settings page can't connect: lower "Phones at once" by one, or
  press BOOT, to leave it a link. Names and daily stats saved by the 4-phone
  firmware are kept (stats move from NVS `dstats/v1` to `dstats/v2`). Names can be set on the settings page.
  - A Plus+ row appears once its first line arrives. It shows `no game` until
    that Plus+ joins Pokémon GO, `DISCONNECTED` once it leaves the game, and
    `NO SIGNAL` after 15 s without a heartbeat (board off or wire loose).
  - Phone rows: one per phone slot, as many as "Phones at once" on the
    settings page (up to 6). They show `waiting` until a phone connects, then `ok`,
    and `DISCONNECTED` after it leaves. Slots follow the order phones connect;
    a disconnect clears that slot's problems.
  - **Phone names:** once a phone finishes the GO Plus handshake, the hub reads
    the phone's own Bluetooth name (GAP Device Name, e.g. `Pixel 8`) with a
    GATT client on the same link (`phone_names.c`, `CONFIG_BT_GATTC_ENABLE`)
    and shows it on that phone's row instead of `Phone 1`.. (screen: first 8
    characters; page: up to 16). It stays on the row after a disconnect, until
    another phone takes the slot. A name set on the page is used only while
    the phone's name isn't known. Log: `phone_names: conn_id=0 (phone 1): "Pixel 8"`.
    To change it, rename the phone in its own Bluetooth settings.
- **Disconnect alert:** when an account that was in game drops out (Plus+
  leaves the game or stops sending heartbeats, or a phone disconnects), the
  hub buzzes the disconnect pattern once and the row is drawn inverted until
  acknowledged or back in game. Accounts that were never in game since boot
  don't alert.
- **Vibration:**
  - **Problems:** each buzzes when it appears, with its own pattern (table at
    the top).
    - **15 s, every minute** (default, "nonstop" in the settings bytes):
      storage full and out of balls buzz for 15 s, stay quiet for 1 min, and
      start again, until fixed or acknowledged. A new problem starts a new
      15 s burst. When both are open, the storage-full buzz is used.
    - **Clears itself:** the game shows storage full / out of balls again at
      every encounter or spin while it lasts. One not shown again for 5 min
      clears itself (log: `not shown again for 5 min`), so emptying storage
      stops the buzzing without waiting for the next catch.
    - The hub logs the raw bytes of every problem pattern from a phone
      (`pgp_led:` warning lines), to check a wrong detection.
    - Otherwise they repeat every N minutes (1–60), or never.
    - Item bag full only taps once, when it appears.
    - The same problem reported again does not start a new alert.
  - **Catch:** one short buzz (0.3 s) for every caught Pokémon, on any
    account. A problem buzz takes priority; a catch during it gets no buzz.
  - **Disconnect:** its own pattern, once (see the table at the top). It plays
    before a problem buzz due at the same moment.
  - Each can be turned off on the settings page.
- **Acknowledge:** press the BOOT button, tap **Stop buzzing** on the settings
  page, or send `k` on the serial monitor. This marks every current problem as
  seen and stops the buzzing until a new problem appears.
  - While there is an open alert, BOOT acknowledges it instead of starting or
    stopping advertising.
- **Advertising:** the hub keeps advertising while fewer phones than the
  connection target have finished the GO Plus handshake and a Bluetooth link is
  free (4 links). A link that never finishes the handshake (the settings page,
  or Android connecting by itself to a hub paired in Bluetooth settings) no
  longer hides the hub from other phones. With no open alert, BOOT switches
  advertising off when it is on and on when it is off.
  - Don't pair the hub in Android's Bluetooth settings: pair it from Pokémon
    GO. A system pairing makes Android reconnect by itself and use a link.
  - A problem clears when that account succeeds at what it blocked (see the
    table at the top).
- **Screen:** 0.91" 128×32 (4 lines of 21 characters) by default; send `o`
  on the serial monitor to switch to a 0.96" 128×64 (8 lines) and back. The
  choice is saved.
  - **Sleep:** the panel turns off after "Screen stays on" (settings page:
    Always on, 10 s, 30 s default, 1, 2 or 5 min). It turns on for a new
    problem or disconnect, a BOOT press (the first press only wakes it), a
    Plus+ that moved (`A1 EV MOVE`), a settings change, and `d` / `o` on the
    serial monitor. It stays on while anything is unacknowledged. Catches don't
    wake it. The log shows `screen on` / `screen off`.
  - Line 1 is a summary, e.g. `2 PROBLEMS ok:3` or `ALL OK  ok:4`.
  - Then one line per account, `name(8) status(12)`, for example
    `Main PKMN FULL 3m`, or `Main PKMN+ITEM 3m` for two problems (the
    age is the oldest one's; it is left out when it doesn't fit). 128×32 fits 3 accounts, 128×64 fits 6.
  - With more accounts than fit, it pages through them every 3 s and the
    summary ends with the page, e.g. `ALL OK  ok:4 1/2`.
  - Unacknowledged problems come first and are drawn inverted, and so is the
    summary while any is unacknowledged.
  - 128×64 only: the last line reads `BOOT button = OK` while something is
    unacknowledged.
  - At boot every pixel lights for 2 s (self-test; `d` repeats it).
  - Without a display the hub logs `no SSD1306 found` and runs without it.

Code: `alerts.c` (accounts, vibration, screen, task), `alert_link.c` (UART
inputs), `oled.c` + `font5x7.h` (display), `daily_stats.c` (daily counts),
hooks in `pgp_led_handler.c`, `pgp_handshake_multi.c` and `button_input.c`.

## Daily stats

The hub counts, per account and per day: caught, ran away (fled), spun, and
how many times each problem happened (Pokémon storage full, item bag full,
out of balls).
It counts the same events the alerts use, from the Plus+ wires and its own
phones.

- **Days:** the hub has no clock. The settings page sends the phone's time and
  time zone every time it connects, and days roll over at that local midnight.
  - A software restart (settings page, `R`) keeps the clock in RTC memory.
  - After a power cut the date is unknown until the page connects again.
    Counts made in the meantime are held and added to that day.
- **Kept:** today and the 6 days before, saved in NVS at most every 5 minutes
  and on every restart. A power cut can lose the last few minutes.
- **Phones:** phone rows follow connection slots, so their counts follow the
  slot, not the person. The Plus+ rows are tied to their wires.
- Serial `y` prints today's counts.

## Settings page

https://weising26.github.io/plus-settings/pgp.html (Chrome on Android) adds:

- **Accounts card** (first card after connecting): a summary line, then every
  account with its problems, e.g. "Pokémon storage full + Item bag full ·
  2 min". Updates
  every 2 s. **Stop buzzing** acknowledges; **Test alerts** simulates problems
  on both Plus+ rows (press again to clear).
- **Settings → Alerts:** Buzz on problems, Buzz again (15 s, every minute / Never /
  1 min – 1 hour), Buzz on catch. Nonstop and Buzz on catch need hub firmware
  v4 and are hidden on older firmware.
- **Account names:** eight names (six on the 4-phone firmware), up to 12 plain ASCII characters, no commas. The
  screen shows the first 8.
- **Daily stats:** caught, ran away and spun per account, with the problems
  under each name, a total row, a day picker for the last 7 days, and
  **Clear all stats**. Hidden on firmware without stats.

Bluetooth additions to the settings service (`pgp_settings_service.h`):

- Settings format 2 adds byte 4 (alert flags) and byte 5 (repeat minutes).
  Byte 4: bit0 buzz on problems, bit1 buzz on catch, bit2 nonstop (bits 1
  and 2 from firmware v4), bit3 buzz on disconnect (v5). Format 1 writes from
  older pages still work and leave the alert settings alone.
  Byte 6 (v6): screen stays on, ×10 s; 255 = always on. On write, 0 leaves it
  unchanged (pages before v6 send 0).
  - An older cached page saves byte 4 as bit0 only, which turns catch buzz and
    nonstop off. Reload the page after updating the hub.
- `5c3a0006` names (read/write), `5c3a0007` alert list (read): one line per
  account, `index,name,state,problems,acked,age_s,disc`. `state`: 1 in game,
  2 Plus+ not in game since boot, 3 no signal, 4 disconnected, 5 phone slot
  waiting. `problems` is `NONE` or codes joined with `+`, e.g.
  `BAG_FULL+BOX_FULL`. `disc` (v5) is 1 while a disconnect is not acknowledged.
- Commands `0x03` acknowledge, `0x04` test, `0x05` clear daily stats.
- `5c3a0008` daily stats (read/write): write `[0x01, days_ago]` to pick the
  day, `[0x02, Unix time u32 LE, minutes east of UTC i16 LE]` to set the
  clock. A read returns `day,<day number>,<clock known>,<today>` and one line
  per account: `index,caught,fled,spun,box_full,no_balls,bag_full`.
  The info string reports `fw=pgpemu settings v8` (v7: no "skip new", byte 7;
  v6: no "only new Pokémon",
  byte 1 bit 7; v5: no screen timeout; v4: no disconnect buzz; v3: no catch
  buzz or nonstop).

## Serial monitor (USB-C)

- `z`: simulate problems on both Plus+ rows: Plus+ 1 Pokémon storage and item
  bag full,
  Plus+ 2 out of balls (again to clear)
- `k`: acknowledge alerts
- `v`: play each buzz once (storage full, out of balls, item bag full, catch,
  disconnected)
- `j`: make Plus+ 1 drop out of the game once (disconnect test; its next real
  heartbeat restores it if it is in game)
- `d`: screen self-test (all pixels on for 2 s)
- `o`: switch screen size 128×32 / 128×64 (saved)
- `y`: show today's daily stats
- `h`: help

## Testing

1. Flash the hub and wire the OLED and the motor. The boot log shows
   `SSD1306 128x32 found at 0x3c`, every pixel lights for 2 s, `Plus+ 1 input on GPIO2 (UART1)` and
   `Plus+ 2 input on GPIO3 (UART2)`.
2. Send `z`. The screen shows both Plus+ rows inverted with `PKMN+ITEM` and
   `NO BALLS`, and the motor gives the storage-full buzz every 3.5 s. Press BOOT: the
   rows stop being inverted and the buzzing stops. Send `z` again to clear.
3. Flash each Plus+ with the alert-link firmware (each with its own
   `pp_device_material.h`), wire D6 and GND. Its row appears on the hub as
   `ok` within 5 s once it is in game.
4. Checking the Plus+ codes: with the Plus+ on USB, make each problem happen
   once in the game (full storage, empty balls, full bag). Then check that the
   USB log shows `-> storage full`, `-> out of balls ...` or `-> bag full`, and
   that the hub row changes.

## Verified so far (2026-11-24)

- Hub firmware builds and runs on the XIAO ESP32-S3:
  - Alert manager tested with `z` / `k` on the board.
  - Over real Bluetooth from a PC: settings format 2, names (save, read,
    reject bad), alert list, acknowledge and test commands all pass.
- Settings page tested against a simulated device, including firmware without
  the hub (the alert parts hide).
- 0.91" 128×32 SSD1306 screen: shows `GO+ HUB waiting` and the simulated
  alert rows (`z`).
- Vibration module on D3: buzzes on a simulated alert, and the screen keeps
  working while it runs.
- Both Plus+ boards flashed with the alert link and wired: the hub sees
  their heartbeats (`no game`, then `ok` once Plus+ 2 joined the game).
- Daily stats: real spins from Plus+ 2 counted under today. Over real Bluetooth: time sync, day number matches the phone's
  local day, day picking, bad values rejected, clear, and the clock kept
  across a software restart.
- Daily stats card tested against a simulated hub: counts, problems, totals,
  day picker, clear, and hidden on firmware without stats.
- Firmware v4 (2026-11-27): builds, flashed, and `z` raises bag + storage
  full on Plus+ 1 and out of balls on Plus+ 2; `k` acknowledges; `z` clears
  each problem. Daily stats kept across the flash.
- Buzz patterns played on the motor with `v` and `z`, confirmed by the user:
  the four buzzes feel different, and the storage-full buzz repeats until
  acknowledged.
- v4 over real Bluetooth from a PC: info reports v4, default flags 0x07,
  catch buzz and nonstop switch off and back, alert list shows
  `BAG_FULL+BOX_FULL` on one account, acknowledge and clear. The user
  confirmed the page on the phone.
- Settings page v4 against a simulated hub: Accounts card first, several
  problems per account, summary line, Nonstop / minutes / Never, Buzz on
  catch, saving the flags, and v3 firmware hiding the new settings.
- Firmware v6 (2026-11-27): screen off 30 s after boot, on for a test alert,
  kept on until acknowledged, off 30 s later; settings byte 6 reads 3 over
  real Bluetooth. Both Plus+ boards (Sense) find the LSM6DS3 (WHO_AM_I 0x6A)
  and report movement; wired to the hub, moving them woke the screen 3 times
  with no other wake source.
- Firmware v5 on the hub: `j` makes Plus+ 1 show `disconnected` and plays the
  disconnect buzz; `v` plays all five buzzes. Over real Bluetooth: info v5,
  flags 0x0f, account list with Plus+ 1 disconnected (alert), Plus+ 2 not in
  game, Phone 1–4 waiting. Page v5 against a simulated hub: Disconnected /
  Waiting rows, a disconnected account's problem hidden, Buzz on disconnect
  saved, hidden on v4 firmware.
- **Not tested yet:**
  - a real disconnect (a Plus+ or phone leaving the game) and how the
    disconnect buzz feels
  - the 128×64 layout (no 0.96" screen at hand)
  - counts from real catches (real spins from Plus+ 2 are counted)
  - the Plus+ error pattern codes in a real game
