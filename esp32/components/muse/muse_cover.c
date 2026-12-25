/*
 * Copyright (c) 2026 butter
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

#include "muse_cover.h"

/* Thresholds (calibration placeholders, 待标定). The palm spread is tuned for the
 * 216's 480 px panel; the drift budgets keep a resting hand/finger qualifying while
 * a swipe (which moves the centroid far in a frame or two) resets the streak. */
#define PALM_HOLD_MS 400
#define PALM_MIN_SPREAD_PX 120
#define PALM_DRIFT_PX 24
#define STATIC_HOLD_MS 1000
#define STATIC_DRIFT_PX 8

void muse_cover_init(muse_cover_t *c, muse_cover_mode_t mode)
{
    muse_cover_reset(c);
    c->mode = (uint8_t)mode;
    if (mode == MUSE_COVER_PALM) {
        c->min_points = 3;
        c->max_points = MUSE_COVER_MAX_POINTS;
        c->hold_ms = PALM_HOLD_MS;
        c->min_spread_px = PALM_MIN_SPREAD_PX;
        c->drift_px = PALM_DRIFT_PX;
    } else {
        c->min_points = 1;
        c->max_points = 1;
        c->hold_ms = STATIC_HOLD_MS;
        c->min_spread_px = 0;
        c->drift_px = STATIC_DRIFT_PX;
    }
}

void muse_cover_reset(muse_cover_t *c)
{
    c->armed = false;
    c->fired = false;
    c->start_ms = 0;
    c->ax = c->ay = 0;
}

/* The widest separation among the points (squared): a palm spans the glass, a
 * pinch/close cluster does not. n <= 5, so the pairwise scan is trivial. */
static int32_t spread2(const muse_cover_point_t *pts, uint8_t n)
{
    int32_t best = 0;
    for (uint8_t i = 0; i < n; i++) {
        for (uint8_t j = (uint8_t)(i + 1); j < n; j++) {
            int32_t dx = (int32_t)pts[i].x - pts[j].x;
            int32_t dy = (int32_t)pts[i].y - pts[j].y;
            int32_t d2 = dx * dx + dy * dy;
            if (d2 > best) {
                best = d2;
            }
        }
    }
    return best;
}

bool muse_cover_feed(muse_cover_t *c, const muse_cover_point_t *pts, uint8_t n, int64_t now_ms, bool busy)
{
    if (n == 0) {
        muse_cover_reset(c);   /* a full release re-arms */
        return false;
    }
    if (c->fired) {
        return false;   /* one fire per cover; wait for the lift */
    }
    if (busy || n < c->min_points || n > c->max_points) {
        c->armed = false;
        return false;
    }
    int32_t cx = 0, cy = 0;
    for (uint8_t i = 0; i < n; i++) {
        cx += pts[i].x;
        cy += pts[i].y;
    }
    cx /= n;
    cy /= n;
    if (c->min_spread_px && spread2(pts, n) < (int32_t)c->min_spread_px * c->min_spread_px) {
        c->armed = false;   /* a pinch / close cluster, not a cover */
        return false;
    }
    if (!c->armed) {
        c->armed = true;
        c->start_ms = now_ms;
        c->ax = cx;
        c->ay = cy;
        return false;
    }
    int32_t dx = cx - c->ax, dy = cy - c->ay;
    if (dx * dx + dy * dy > (int32_t)c->drift_px * c->drift_px) {
        c->armed = false;   /* the hand moved: a swipe, not a resting cover */
        return false;
    }
    if (now_ms - c->start_ms >= c->hold_ms) {
        c->fired = true;
        c->armed = false;
        return true;
    }
    return false;
}