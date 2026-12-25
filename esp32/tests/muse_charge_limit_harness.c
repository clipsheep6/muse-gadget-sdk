/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* The charge-limit state machine (muse_charge_limit.c) against a fake
 * charger enable, for test_muse_charge_limit.py: one case per run, by its
 * number. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "muse_charge_limit.c"

static int s_calls;
static bool s_last_on;
static int s_fail_mask;   /* bit0: fail on=true, bit1: fail on=false */
static void *s_user = (void *)0x1234;

static int fake_enable(bool on, void *user)
{
    assert(user == s_user);
    s_calls++;
    s_last_on = on;
    return s_fail_mask & (on ? 1 : 2) ? -1 : 0;
}

static muse_charge_limit_settings_t settings(bool protect, uint8_t limit)
{
    return (muse_charge_limit_settings_t){ .protect = protect, .limit = limit };
}

static unsigned note(muse_charge_limit_t *st, muse_charge_limit_settings_t s, bool usb, int pct, bool done,
                     int64_t now_ms)
{
    muse_charge_limit_reading_t r = { .usb = usb, .battery_pct = pct, .charge_done = done };
    return muse_charge_limit_note(st, &s, &r, now_ms, fake_enable, s_user);
}

static unsigned unknown(muse_charge_limit_t *st, int64_t now_ms)
{
    return muse_charge_limit_unknown(st, now_ms, fake_enable, s_user);
}

/* Stop at the limit on 3 in a row (a dip resets the run); resume only at
 * limit-5, 3 in a row and past the dwell. */
static void hysteresis_and_confirm(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    assert(note(&st, s, true, 88, false, 0) & MUSE_CL_RESUMED);   /* boot: charging */
    note(&st, s, true, 90, false, 2000);
    note(&st, s, true, 90, false, 4000);
    assert(st.enabled && !st.holding);                 /* 2 of 3 */
    note(&st, s, true, 89, false, 6000);               /* the dip resets the run */
    note(&st, s, true, 90, false, 8000);
    note(&st, s, true, 90, false, 10000);
    assert(st.enabled);
    assert(note(&st, s, true, 90, false, 12000) & MUSE_CL_STOPPED);
    assert(!st.enabled && st.holding && !s_last_on);
    /* 86 is above 90-5: no resume run at all. */
    for (int i = 0; i < 5; i++) {
        note(&st, s, true, 86, false, 14000 + 2000 * i);
    }
    assert(!st.enabled && st.resume_run == 0);
    /* 85 three times, but inside the 120 s dwell: still holding. */
    note(&st, s, true, 85, false, 24000);
    note(&st, s, true, 85, false, 26000);
    note(&st, s, true, 85, false, 28000);
    assert(!st.enabled && st.resume_run >= MUSE_CHARGE_LIMIT_CONFIRM);
    assert(note(&st, s, true, 85, false, 132000) & MUSE_CL_RESUMED);
    assert(st.enabled && !st.holding);
}

/* The dwell holds both directions between autonomous switches. */
static void dwell_both_directions(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    assert(note(&st, s, true, 95, false, 0) & MUSE_CL_STOPPED);   /* boot re-apply: at once */
    note(&st, s, true, 85, false, 2000);
    note(&st, s, true, 85, false, 4000);
    assert(note(&st, s, true, 85, false, 6000) & MUSE_CL_RESUMED);   /* no switch yet: no dwell */
    note(&st, s, true, 90, false, 8000);
    note(&st, s, true, 90, false, 10000);
    note(&st, s, true, 90, false, 12000);
    assert(st.enabled && st.stop_run >= MUSE_CHARGE_LIMIT_CONFIRM);   /* dwell keeps charging */
    assert(note(&st, s, true, 90, false, 126000) & MUSE_CL_STOPPED);
    assert(!st.enabled);
}

/* Unknown readings keep the commanded state; the 5th re-enables (fail-safe)
 * and a good reading re-evaluates from there. */
static void unknown_fail_safe(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    note(&st, s, true, 95, false, 0);
    assert(!st.enabled);
    int calls = s_calls;
    for (int i = 1; i <= 4; i++) {
        assert(unknown(&st, i * 2000) == 0);
    }
    assert(s_calls == calls && !st.enabled);
    assert(unknown(&st, 10000) & MUSE_CL_FAILSAFE);
    assert(st.enabled && !st.holding && s_last_on);
    calls = s_calls;
    assert(unknown(&st, 12000) == 0 && s_calls == calls);   /* already safe: no repeat */
    /* A percentage-less good read counts as unknown too. */
    muse_charge_limit_t st2 = MUSE_CHARGE_LIMIT_INIT;
    note(&st2, s, true, 95, false, 0);
    calls = s_calls;
    for (int i = 1; i <= 4; i++) {
        note(&st2, s, true, -1, false, i * 2000);
    }
    assert(s_calls == calls && !st2.enabled);
    assert(note(&st2, s, true, -1, false, 10000) & MUSE_CL_FAILSAFE);
    assert(st2.enabled);
    /* Good readings back: the limit applies again on 3 in a row, past the
     * dwell from the fail-safe switch. */
    note(&st2, s, true, 95, false, 12000);
    note(&st2, s, true, 95, false, 14000);
    assert(st2.enabled);
    assert(note(&st2, s, true, 95, false, 130000) & MUSE_CL_STOPPED);
}

/* Mid-charge setting changes apply at once; lowering never discharges. */
static void mid_adjust(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    assert(note(&st, settings(true, 80), true, 80, false, 0) & MUSE_CL_STOPPED);
    /* Raise 80->90 with pct under the new limit: resume at once. */
    assert(note(&st, settings(true, 90), true, 80, false, 2000) & MUSE_CL_RESUMED);
    note(&st, settings(true, 90), true, 88, false, 4000);
    assert(st.enabled);
    /* Lower to 80 at pct 88: stop and hold at once, no forced discharge. */
    assert(note(&st, settings(true, 80), true, 88, false, 6000) & MUSE_CL_STOPPED);
    assert(!st.enabled && st.holding);
    for (int i = 0; i < 10; i++) {
        note(&st, settings(true, 80), true, 88, false, 8000 + 2000 * i);
    }
    assert(!st.enabled && s_last_on == false);   /* holds, never commands a discharge */
    /* A raise that is still under the current pct: stays held. */
    assert(note(&st, settings(true, 85), true, 88, false, 30000) == 0);
    assert(!st.enabled && st.holding);
    /* Protection off: full charge at once. */
    assert(note(&st, settings(false, 85), true, 88, false, 32000) & MUSE_CL_RESUMED);
    /* Limit 100 is protection off too. */
    note(&st, settings(true, 100), true, 95, false, 34000);
    assert(st.enabled && !st.holding);
    /* Back on at a pct over the limit: stop and hold at once. */
    assert(note(&st, settings(true, 90), true, 95, false, 36000) & MUSE_CL_STOPPED);
    assert(!st.enabled);
}

/* Boot: nothing written while the % is unknown (until the fail-safe), then
 * the setting applies on the first good reading, without a confirm run. */
static void boot_reapply(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    for (int i = 1; i <= 4; i++) {
        unknown(&st, i * 2000);
    }
    assert(s_calls == 0);                       /* never blind-write on unknown */
    assert(unknown(&st, 10000) & MUSE_CL_FAILSAFE);
    assert(s_calls == 1 && s_last_on);          /* the fail-safe direction only */

    muse_charge_limit_t st2 = MUSE_CHARGE_LIMIT_INIT;
    assert(note(&st2, s, true, 92, false, 0) & MUSE_CL_STOPPED);
    assert(s_calls == 2 && !s_last_on && st2.holding);   /* one reading, no 3-confirm */

    muse_charge_limit_t st3 = MUSE_CHARGE_LIMIT_INIT;
    assert(note(&st3, s, true, 50, false, 0) & MUSE_CL_RESUMED);
    assert(s_last_on);
    muse_charge_limit_t st4 = MUSE_CHARGE_LIMIT_INIT;
    note(&st4, s, false, 50, false, 0);         /* no USB: idle, charging enabled */
    assert(s_last_on && !st4.holding);
}

/* The charger's own done under a limit stops at once (the gauge can
 * under-read), at boot and mid-charge. */
static void done_backstop(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    note(&st, s, true, 50, false, 0);
    assert(st.enabled);
    assert(note(&st, s, true, 88, true, 2000) & MUSE_CL_STOPPED);   /* under the limit, but done */
    assert(!st.enabled && st.holding);
    /* Done drops while held (the charger idles): still held at 88. */
    note(&st, s, true, 88, false, 4000);
    assert(!st.enabled);
    muse_charge_limit_t st2 = MUSE_CHARGE_LIMIT_INIT;
    assert(note(&st2, s, true, 95, true, 0) & MUSE_CL_STOPPED);
    /* At limit 100 done is the chip's own business: charging stays enabled. */
    muse_charge_limit_t st3 = MUSE_CHARGE_LIMIT_INIT;
    note(&st3, settings(true, 100), true, 95, true, 0);
    assert(st3.enabled && !st3.holding);
}

/* Unplug clears the hold and the dwell; a replug over the limit re-stops on
 * the confirm run alone (S6: seconds, not the dwell). */
static void unplug_replug(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    note(&st, s, true, 92, false, 0);
    assert(!st.enabled);
    assert(note(&st, s, false, 92, false, 2000) & MUSE_CL_RESUMED);
    assert(st.enabled && !st.holding);
    note(&st, s, true, 92, false, 4000);
    note(&st, s, true, 92, false, 6000);
    assert(st.enabled);
    assert(note(&st, s, true, 92, false, 8000) & MUSE_CL_STOPPED);
    assert(!st.enabled);
}

/* A stop write that keeps failing goes fail-safe back to full charge; a
 * failing resume write just retries (already the safe direction). */
static void write_failures(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    note(&st, s, true, 50, false, 0);
    s_fail_mask = 2;   /* the chip won't take a stop */
    unsigned ev = 0;
    int i;
    for (i = 0; i < 10; i++) {
        ev = note(&st, s, true, 90, false, 2000 + 2000 * i);
        if (ev & MUSE_CL_FAILSAFE) {
            break;
        }
        assert(ev == 0 || (ev & MUSE_CL_WRITE_FAILED));
        assert(st.enabled);   /* a failed stop never reads as stopped */
    }
    assert(ev & MUSE_CL_FAILSAFE);
    assert(i + 1 == MUSE_CHARGE_LIMIT_CONFIRM + MUSE_CHARGE_LIMIT_UNKNOWN_MAX - 1);   /* 3rd reading decides, 5th failed write flips */
    assert(st.enabled && !st.holding && s_last_on);
    /* The chip takes writes again: the limit applies on a fresh run. */
    s_fail_mask = 0;
    note(&st, s, true, 90, false, 40000);
    note(&st, s, true, 90, false, 42000);
    assert(note(&st, s, true, 90, false, 44000) & MUSE_CL_STOPPED);
    /* A resume write that fails keeps the hold and retries; no flip. */
    s_fail_mask = 1;
    for (int j = 0; j < 8; j++) {
        ev = note(&st, s, true, 85, false, 200000 + 2000 * j);
        assert(!(ev & MUSE_CL_FAILSAFE));
    }
    assert(!st.enabled);
    s_fail_mask = 0;
    assert(note(&st, s, true, 85, false, 216000) & MUSE_CL_RESUMED);
}

/* Every good reading re-asserts the commanded enable (a bit the hardware
 * put back is corrected within one reading). */
static void reasserts_while_holding(void)
{
    muse_charge_limit_t st = MUSE_CHARGE_LIMIT_INIT;
    muse_charge_limit_settings_t s = settings(true, 90);
    note(&st, s, true, 95, false, 0);
    int calls = s_calls;
    for (int i = 0; i < 5; i++) {
        note(&st, s, true, 95, false, 2000 + 2000 * i);
    }
    assert(s_calls == calls + 5 && !s_last_on);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: hysteresis_and_confirm(); break;
    case 1: dwell_both_directions(); break;
    case 2: unknown_fail_safe(); break;
    case 3: mid_adjust(); break;
    case 4: boot_reapply(); break;
    case 5: done_backstop(); break;
    case 6: unplug_replug(); break;
    case 7: write_failures(); break;
    case 8: reasserts_while_holding(); break;
    default: return 2;
    }
    return 0;
}