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

#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Cover-the-screen screen-off: the gesture decision, pure C (no IDF / LVGL), run
 * on the host by tests/test_muse_cover.py. The board's touch read feeds one frame
 * per read (muse_cover_feed); a sustained cover returns true once, and the board
 * asks the input task to sleep (muse_input_cover_off). Two modes:
 *
 *   MUSE_COVER_PALM   (216): >=3 simultaneous points spread apart (not a pinch),
 *                     held still for ~400 ms. A swipe/scroll moves the centroid
 *                     past the drift budget and resets the streak, so a normal
 *                     gesture never fires.
 *   MUSE_COVER_STATIC (AIDOL, experimental): a single point held truly still for
 *                     ~1000 ms. Prone to a resting finger, so the drift budget is
 *                     tiny and the input task only sleeps on the idle face.
 *
 * Small static state only: no task, no heap. The caller supplies the timestamp
 * (ms) and a busy flag (a swipe/scroll/volume gesture owns the touch).
 */

#define MUSE_COVER_MAX_POINTS 5

typedef struct {
    int16_t x, y;
} muse_cover_point_t;

typedef enum {
    MUSE_COVER_PALM = 0,
    MUSE_COVER_STATIC = 1,
} muse_cover_mode_t;

typedef struct {
    /* config (muse_cover_init) */
    uint8_t mode;            /* muse_cover_mode_t */
    uint8_t min_points;      /* palm 3, static 1 */
    uint8_t max_points;      /* palm 5, static 1 */
    uint16_t hold_ms;        /* sustain before firing */
    uint16_t min_spread_px;  /* palm: min max-pairwise distance (0: not checked) */
    uint16_t drift_px;       /* centroid deviation budget from the anchor */
    /* state */
    bool armed;              /* a qualifying streak is accumulating */
    bool fired;              /* latched after a fire until a full release */
    int64_t start_ms;        /* streak start */
    int32_t ax, ay;          /* anchor centroid at arming */
} muse_cover_t;

/* Set the mode's thresholds and clear the state. */
void muse_cover_init(muse_cover_t *c, muse_cover_mode_t mode);
/* Clear the state (a screen-off / wake starts fresh). */
void muse_cover_reset(muse_cover_t *c);
/* Feed one touch frame (n points, timestamp ms). busy: a swipe/scroll/volume
 * gesture owns the touch. Returns true exactly once when the cover completes;
 * after a fire it stays false until every point lifts (n == 0). */
bool muse_cover_feed(muse_cover_t *c, const muse_cover_point_t *pts, uint8_t n, int64_t now_ms, bool busy);