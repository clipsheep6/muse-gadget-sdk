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
#pragma once

/*
 * The battery charge limit (Settings > Battery, muse_board_t.charge_enable):
 * on USB with protection on and a limit under 100, charging stops once the
 * gauge reads at or over the limit (3 readings in a row) and resumes at
 * limit - 5 (3 in a row, and at least 120 s since the last switch, so the
 * charger never ping-pongs around the limit). The charger's own charge-done
 * is a backstop: done under a limit stops at once (the gauge can under-read).
 * A setting change applies at once: a raise resumes to the new limit, a
 * limit at or under the current % stops and holds (no forced discharge:
 * USB powers the system, the battery just sits), off or 100 hands back to
 * the chip's own full charge. A failed or percentage-less reading keeps the
 * last commanded state; 5 in a row re-enable charging (the fail-safe
 * direction is always normal full charge, never overcharge). Boot re-applies
 * the setting on the first good reading, never blind while the % is unknown.
 * Every good reading re-asserts the commanded enable, so a bit the hardware
 * put back (a PMU reset, adapter insert) is corrected within one reading.
 *
 * Not muse_charged.h (that one is the screen timeout's "charged", with a
 * plug-in latch); this one commands the charger and re-evaluates every
 * reading. Pure C, so the host tests run it.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_CHARGE_LIMIT_HYST_PCT 5        /* resume at limit - this */
#define MUSE_CHARGE_LIMIT_CONFIRM 3         /* readings in a row to stop or resume */
#define MUSE_CHARGE_LIMIT_DWELL_MS 120000   /* least time between two switches */
#define MUSE_CHARGE_LIMIT_UNKNOWN_MAX 5    /* failed readings in a row: fail-safe re-enable */

typedef struct {
    bool protect;      /* the protection switch (chg_prot) */
    uint8_t limit;     /* 80 / 85 / 90 / 100 (chg_limit); 100 = full charge */
} muse_charge_limit_settings_t;

typedef struct {
    bool usb;
    int battery_pct;    /* -1: unknown (counts as a failed reading) */
    bool charge_done;   /* the charger's own done status (muse_power_t) */
} muse_charge_limit_reading_t;

/* The board's charger enable (muse_board_t.charge_enable wrapped): 0 on
 * success, an error otherwise. */
typedef int (*muse_charge_limit_enable_fn)(bool on, void *user);

typedef struct {
    bool enabled;        /* the last commanded enable */
    bool applied;        /* a command has been taken by the hardware */
    bool holding;        /* stopped at the limit */
    bool reeval;         /* a setting change not yet evaluated on a good reading */
    bool have_settings;
    muse_charge_limit_settings_t settings;
    uint8_t stop_run, resume_run;    /* consecutive readings past a threshold */
    uint8_t unknown_run;             /* consecutive failed readings */
    uint8_t write_fail_run;          /* consecutive failed enable writes */
    bool switched;
    int64_t last_switch_ms;
} muse_charge_limit_t;

/* The fail-safe starting state: charging enabled, nothing applied yet. */
#define MUSE_CHARGE_LIMIT_INIT { .enabled = true }

/* What a call did, for the caller's log. */
#define MUSE_CL_STOPPED      (1u << 0)   /* charging paused (limit, done backstop, boot) */
#define MUSE_CL_RESUMED      (1u << 1)   /* charging (re)enabled */
#define MUSE_CL_FAILSAFE     (1u << 2)   /* unknown readings or failed writes: full charge back */
#define MUSE_CL_WRITE_FAILED (1u << 3)   /* the enable write didn't take */

/* One good power reading with the current settings; commands the enable
 * through fn when needed (and re-asserts it while holding). */
unsigned muse_charge_limit_note(muse_charge_limit_t *st, const muse_charge_limit_settings_t *s,
                                const muse_charge_limit_reading_t *r, int64_t now_ms,
                                muse_charge_limit_enable_fn fn, void *user);

/* A failed power reading: the commanded state holds; the 5th in a row
 * re-enables charging. */
unsigned muse_charge_limit_unknown(muse_charge_limit_t *st, int64_t now_ms,
                                   muse_charge_limit_enable_fn fn, void *user);

#ifdef __cplusplus
}
#endif