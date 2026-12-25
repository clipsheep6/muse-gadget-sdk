#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Degraded-mode LVGL hardening (d92 item 1, the cross-task lock audit's P1/P2/P3).

When muse_lvgl_hold gives up pausing, LVGL keeps running while muse_video_drawing()
still reports paused. The input task's two video touch pollers must then take a
bounded display lock around the controller read (and, for the call, the press
handling that reads an LVGL object flag) and skip the round when the lock is busy.

- A behavioral harness compiles the real muse_touch_poll plus its static helpers
  and proves: lock granted -> the board read happens and the lock is released;
  lock busy -> no read, no sample, no unlock (the round is skipped).
- Source checks guard the call poller's bounded lock and the drawing() comment,
  and that the audit's safe paths (volume HUD) were NOT given locks.
"""

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"


def body(text: str, head: str) -> str:
    i = text.index(head)
    return text[i:text.index("\n}\n", i) + len("\n}\n")]


HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define CONFIG_MUSE_VIDEO 1
#define LVGL_QUIET_US 100000

typedef struct lv_indev { int id; } lv_indev_t;
typedef struct { int x, y; } lv_point_t;
typedef enum { LV_INDEV_STATE_RELEASED = 0, LV_INDEV_STATE_PRESSED = 1 } lv_indev_state_t;
typedef struct { lv_indev_state_t state; lv_point_t point; } lv_indev_data_t;
typedef void (*lv_indev_read_cb_t)(lv_indev_t *, lv_indev_data_t *);
typedef struct { bool (*wanted)(void); void (*sample)(bool, uint16_t, uint16_t); } muse_touch_sink_t;
typedef struct { int dummy; } muse_touch_ring_t;

/* The board's display lock, faked: lock_ok drives grant/busy, counters record use. */
typedef struct { bool (*display_lock)(int); void (*display_unlock)(void); } fake_board_t;
static bool lock_ok;
static int lock_calls, lock_timeout, unlock_calls;
static bool fake_display_lock(int ms) { lock_calls++; lock_timeout = ms; return lock_ok; }
static void fake_display_unlock(void) { unlock_calls++; }
static fake_board_t fake_board = { fake_display_lock, fake_display_unlock };
static fake_board_t *muse_board = &fake_board;

/* Static state the extracted helpers share (declared here, not extracted). */
static const muse_touch_sink_t *volatile s_sink;
static lv_indev_t *s_indev;
static lv_indev_read_cb_t s_board_read;
static volatile int64_t s_lvgl_read_t;
static volatile bool s_injecting;
static bool s_user_down;
static bool s_sink_down;
static bool s_held;
static muse_touch_ring_t s_downs;
static bool (*volatile s_shareable)(void);

/* External dependencies, faked. */
static int64_t now_us = 1000000;
static int64_t esp_timer_get_time(void) { return now_us; }
static bool video_open = true;
static bool muse_video_is_open(void) { return video_open; }
static bool muse_video_ui_active(void) { return false; }
static uint32_t muse_link_prompt_seq(void) { return 7; }
static int input_samples, user_touches, board_reads, sink_samples;
static void muse_input_touch_sample(bool pressed, uint32_t seq) { (void)pressed; (void)seq; input_samples++; }
static void muse_input_user_touch(void) { user_touches++; }
static void muse_touch_ring_add(muse_touch_ring_t *r, int64_t t) { (void)r; (void)t; }
static bool locked, covering;
static bool muse_passcode_locked(void) { return locked; }
static bool muse_passcode_ui_covering(void) { return covering; }

static void fake_read(lv_indev_t *i, lv_indev_data_t *d) {
    (void)i; board_reads++; d->state = LV_INDEV_STATE_PRESSED; d->point.x = 10; d->point.y = 20;
}
static bool sink_wanted(void) { return true; }
static void sink_sample(bool pressed, uint16_t x, uint16_t y) { (void)pressed; (void)x; (void)y; sink_samples++; }
static const muse_touch_sink_t sink = { sink_wanted, sink_sample };

@PARTS@

static void reset_counters(void) {
    lock_calls = lock_timeout = unlock_calls = 0;
    input_samples = user_touches = board_reads = sink_samples = 0;
}

int main(void) {
    lv_indev_t indev = { 1 };
    s_indev = &indev;
    s_board_read = fake_read;
    s_sink = &sink;
    s_lvgl_read_t = now_us - 200000;   /* LVGL quiet past LVGL_QUIET_US: the poll may read */

    /* Lock granted: the board read happens once, the lock is released, the sink is fed. */
    lock_ok = true;
    reset_counters();
    muse_touch_poll();
    assert(lock_calls == 1 && lock_timeout == 100);
    assert(board_reads == 1);
    assert(unlock_calls == 1);
    assert(input_samples == 1 && sink_samples == 1);

    /* Lock busy (degraded mode, LVGL worker holds it): the round is skipped —
     * no controller read, no input sample, no sink sample, and no unlock. */
    lock_ok = false;
    reset_counters();
    muse_touch_poll();
    assert(lock_calls == 1 && lock_timeout == 100);
    assert(board_reads == 0);
    assert(unlock_calls == 0);
    assert(input_samples == 0 && sink_samples == 0);

    printf("PASS degraded-lock-skip\n");
    return 0;
}
"""


class LockSkipBehavior(unittest.TestCase):
    def test_muse_touch_poll_skips_when_lock_busy(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        touch = (MUSE / "muse_touch.c").read_text(encoding="utf-8")
        parts = [
            body(touch, "static bool ui_stream(void)\n{"),
            body(touch, "static bool passcode_owns(void)\n{"),
            body(touch, "static void user_touch(bool down)\n{"),
            body(touch, "static void hold_back(void)\n{"),
            body(touch, "static void feed(const lv_indev_data_t *d)\n{"),
            body(touch, "void muse_touch_poll(void)\n{"),
        ]
        with tempfile.TemporaryDirectory(prefix="degraded-lock-") as d:
            src = Path(d) / "h.c"
            src.write_text(HARNESS.replace("@PARTS@", "\n".join(parts)), encoding="utf-8")
            exe = Path(d) / "h"
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                "-Wno-unused-function", str(src), "-o", str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("PASS degraded-lock-skip", r.stdout)


class LockStructure(unittest.TestCase):
    def test_call_poller_bounded_lock(self) -> None:
        call = (MUSE / "muse_call.c").read_text(encoding="utf-8")
        poll = body(call, "static void poll_video_touch(void)\n{")
        # The bounded lock is taken before the controller read, skipped on timeout,
        # and released after the press handling.
        self.assertIn("if (!muse_board->display_lock(100)) {", poll)
        self.assertLess(poll.index("muse_board->display_lock(100)"), poll.index("read(s_touch, &d);"))
        self.assertLess(poll.index("read(s_touch, &d);"), poll.index("muse_board->display_unlock();"))
        self.assertIn("return;", poll[poll.index("display_lock(100)"):poll.index("read(s_touch, &d);")])

    def test_touch_poller_bounded_lock(self) -> None:
        touch = (MUSE / "muse_touch.c").read_text(encoding="utf-8")
        poll = body(touch, "void muse_touch_poll(void)\n{")
        self.assertIn("if (!muse_board->display_lock(100)) {", poll)
        self.assertLess(poll.index("muse_board->display_lock(100)"), poll.index("s_board_read(s_indev, &d);"))
        self.assertLess(poll.index("s_board_read(s_indev, &d);"), poll.index("muse_board->display_unlock();"))

    def test_drawing_comment_warns_degraded_mode(self) -> None:
        video = (MUSE / "muse_video.c").read_text(encoding="utf-8")
        draw = body(video, "bool muse_video_drawing(void)\n{")
        self.assertIn("return s_paused;", draw)
        self.assertIn("given up", draw)   # the comment notes a given-up pause leaves s_paused true

    def test_safe_volume_path_not_locked(self) -> None:
        # The audit: the volume HUD is atomic + frame-tick, never LVGL; adding a
        # display lock there would be needless blocking. Guard against that.
        ui = (MUSE / "muse_ui.c").read_text(encoding="utf-8")
        hint = body(ui, "void muse_ui_show_volume_hint(")
        self.assertNotIn("display_lock", hint)


if __name__ == "__main__":
    unittest.main()