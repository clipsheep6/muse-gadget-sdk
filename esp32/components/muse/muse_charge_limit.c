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

/* The battery charge limit (muse_charge_limit.h). */

#include "muse_charge_limit.h"

static bool dwell_done(const muse_charge_limit_t *st, int64_t now_ms)
{
    return !st->switched || now_ms - st->last_switch_ms >= MUSE_CHARGE_LIMIT_DWELL_MS;
}

static uint8_t run(uint8_t n, bool meets)
{
    return meets ? (n < UINT8_MAX ? n + 1 : UINT8_MAX) : 0;
}

/* A successful command; a real switch (not the boot's first apply) starts
 * the dwell window. */
static unsigned applied(muse_charge_limit_t *st, bool on, bool was, bool was_applied, int64_t now_ms)
{
    st->enabled = on;
    st->applied = true;
    st->write_fail_run = 0;
    if (!was_applied || was != on) {
        if (was_applied) {
            st->switched = true;
            st->last_switch_ms = now_ms;
        }
        return on ? MUSE_CL_RESUMED : MUSE_CL_STOPPED;
    }
    return 0;
}

unsigned muse_charge_limit_unknown(muse_charge_limit_t *st, int64_t now_ms,
                                   muse_charge_limit_enable_fn fn, void *user)
{
    st->stop_run = st->resume_run = 0;   /* a failed reading breaks a confirm run */
    if (st->unknown_run < UINT8_MAX) {
        st->unknown_run++;
    }
    if (st->unknown_run >= MUSE_CHARGE_LIMIT_UNKNOWN_MAX && (!st->applied || !st->enabled)) {
        /* Fail-safe: charging back on, whatever the gauge would have said. */
        if (fn(true, user) == 0) {
            unsigned ev = applied(st, true, st->enabled, st->applied, now_ms);
            st->holding = false;
            return ev | MUSE_CL_FAILSAFE;
        }
        return MUSE_CL_WRITE_FAILED;
    }
    return 0;
}

unsigned muse_charge_limit_note(muse_charge_limit_t *st, const muse_charge_limit_settings_t *s,
                                const muse_charge_limit_reading_t *r, int64_t now_ms,
                                muse_charge_limit_enable_fn fn, void *user)
{
    bool changed = !st->have_settings || st->settings.protect != s->protect || st->settings.limit != s->limit;
    st->settings = *s;
    st->have_settings = true;
    if (changed) {
        st->reeval = true;   /* applies on the first good reading, at once */
        st->stop_run = st->resume_run = 0;
    }
    if (r->battery_pct < 0 || r->battery_pct > 100) {
        return muse_charge_limit_unknown(st, now_ms, fn, user);   /* no %: a failed reading */
    }
    st->unknown_run = 0;
    bool immediate = !st->applied || st->reeval;   /* boot re-apply, or a setting change */
    st->reeval = false;

    if (!r->usb || !s->protect || s->limit >= 100) {
        /* Idle: the chip's own full charge (an unplug clears the hold; the
         * next plug-in re-evaluates). */
        st->holding = false;
        st->stop_run = st->resume_run = 0;
    } else if (immediate) {
        st->stop_run = st->resume_run = 0;
        /* At or over the limit (or the charger already done): stop and hold,
         * no forced discharge. Under it: charge, a raise included. */
        st->holding = r->charge_done || r->battery_pct >= s->limit;
    } else if (st->holding) {
        st->resume_run = run(st->resume_run, r->battery_pct <= s->limit - MUSE_CHARGE_LIMIT_HYST_PCT);
        if (st->resume_run >= MUSE_CHARGE_LIMIT_CONFIRM && dwell_done(st, now_ms)) {
            st->holding = false;
            st->stop_run = 0;
        }
    } else {
        if (r->charge_done) {
            /* Done backstop: the gauge under-reads, or the limit just came
             * down; never let the chip's top-ups hold the cell at full. */
            st->holding = true;
            st->stop_run = 0;
        } else {
            st->stop_run = run(st->stop_run, r->battery_pct >= s->limit);
            if (st->stop_run >= MUSE_CHARGE_LIMIT_CONFIRM && dwell_done(st, now_ms)) {
                st->holding = true;
                st->resume_run = 0;
            }
        }
    }

    /* Re-asserted every good reading: a bit the hardware put back is
     * corrected within one reading. */
    bool desire = !st->holding;
    bool was = st->enabled, was_applied = st->applied;
    if (fn(desire, user) == 0) {
        unsigned ev = applied(st, desire, was, was_applied, now_ms);
        if (!r->usb) {
            st->switched = false;   /* an unplug is a reset, not a switch: a replug re-stops on the confirm run */
        }
        return ev;
    }
    unsigned ev = MUSE_CL_WRITE_FAILED;
    if (st->write_fail_run < UINT8_MAX) {
        st->write_fail_run++;
    }
    if (st->write_fail_run >= MUSE_CHARGE_LIMIT_UNKNOWN_MAX && !desire) {
        /* A stop that won't take: fail-safe back to full charge. */
        if (fn(true, user) == 0) {
            ev |= applied(st, true, was, was_applied, now_ms) | MUSE_CL_FAILSAFE;
            st->holding = false;
            st->stop_run = st->resume_run = 0;
        }
    }
    return ev;
}