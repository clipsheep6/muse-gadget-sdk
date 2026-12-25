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

"""The speaker's anti-pop power sequence (muse_audio.c).

A codec's post-open DC settling and its power-down transient, amplified, are
the 1-2 pops after pairing and on a screen wake. The ES8311 is created with
pa_pin = GPIO_NUM_NC so its open/close never drives the PA; the board's
audio_power hook owns the amp. The fix: hold the amp off across the open
transient, open muted at volume 0, flush the TX DMA with silence, wait out the
settling, then amp on, ramp up, unmute; on power-off fade to zero, mute, amp
off, then close. This runs the real open_codecs, open_locked and
muse_audio_power against fakes that record every codec call, delay and board
hook, and checks the exact order — no hardware needed.
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


MUSE = Path(__file__).resolve().parents[1] / "components" / "muse"


def _function(source: str, name: str) -> str:
    match = re.search(r"^[A-Za-z_][^\n;]*\b" + re.escape(name) + r"\([^;{]*\)\s*\{", source, re.M)
    if not match:
        raise AssertionError(f"{name} not found")
    depth = 0
    for i in range(match.end() - 1, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : i + 1]
    raise AssertionError(f"could not find end of {name}")


HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_CODEC_DEV_OK 0
#define ESP_LOG_NONE 0
#define CHANNELS 2
#define MUSE_AUDIO_RATE 16000
#define pdMS_TO_TICKS(x) (x)
#define LOCK() ((void)0)
#define ESP_RETURN_ON_FALSE(x, err, tag, ...) do { (void)(tag); if (!(x)) return (err); } while (0)
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
typedef int esp_err_t;
typedef int esp_log_level_t;
typedef int *esp_codec_dev_handle_t;
typedef struct { int sample_rate, channel, bits_per_sample; } esp_codec_dev_sample_info_t;
typedef struct { size_t buf, need; } muse_audio_dma_t;
static const char *TAG = "muse_audio";

/* Every codec call, delay and board hook, in order. */
static char events[128][32];
static int n_events, delay_total;
static void ev(const char *fmt, ...) {
    assert(n_events < 128);
    va_list ap; va_start(ap, fmt);
    vsnprintf(events[n_events++], sizeof(events[0]), fmt, ap);
    va_end(ap);
}
static void expect(int i, const char *want) {
    if (i >= n_events || strcmp(events[i], want) != 0) {
        fprintf(stderr, "event %d: want '%s', got '%s'\n", i, want, i < n_events ? events[i] : "(none)");
        assert(0);
    }
}

static int spk_obj, mic_obj;
static esp_codec_dev_handle_t s_spk = &spk_obj, s_mic = &mic_obj;
static bool s_open, s_want_open, s_short;
static size_t s_held_buf;
static int s_vol;
static int fail_spk_open, fail_mic_open, dma_refuse;

static int esp_codec_dev_open(esp_codec_dev_handle_t h, const esp_codec_dev_sample_info_t *fs) {
    (void)fs;
    ev("open %s", h == s_spk ? "spk" : "mic");
    return (h == s_spk ? fail_spk_open : fail_mic_open) ? -1 : ESP_CODEC_DEV_OK;
}
static int esp_codec_dev_close(esp_codec_dev_handle_t h) { ev("close %s", h == s_spk ? "spk" : "mic"); return 0; }
static int esp_codec_dev_set_out_mute(esp_codec_dev_handle_t h, bool mute) { (void)h; ev("mute %d", mute); return 0; }
static int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t h, float v) { (void)h; ev("vol %g", (double)v); return 0; }
static int esp_codec_dev_write(esp_codec_dev_handle_t h, const void *b, int n) {
    (void)h;
    const int16_t *s = b;
    bool silent = true;
    for (int i = 0; i < n / (int)sizeof(int16_t); i++) silent = silent && s[i] == 0;
    ev("write %d %s", n, silent ? "silence" : "nonzero");
    return 0;
}
static void vTaskDelay(unsigned t) { delay_total += (int)t; ev("delay %u", t); }
static void unlock(void) {}
static esp_log_level_t esp_log_level_get(const char *tag) { (void)tag; return 0; }
static void esp_log_level_set(const char *tag, esp_log_level_t l) { (void)tag; (void)l; }
static bool dma_fits(void) { return !dma_refuse; }
static muse_audio_dma_t dma_budget(void) { return (muse_audio_dma_t){ .buf = 1024, .need = 2048 }; }
static void apply_mic_gain(int db) { (void)db; ev("mic_gain"); }
static int muse_settings_volume(void) { return 80; }
static int muse_audio_mic_gain(void) { return 30; }
static void board_codec_power(bool on) { ev("codec_power %d", on); }
static void board_amp(bool on) { ev("amp %d", on); }
static struct {
    void (*codec_power)(bool);
    void (*audio_power)(bool);
    esp_err_t (*mic_init)(void);
    esp_err_t (*mic_power)(bool);
} board = { .codec_power = board_codec_power, .audio_power = board_amp }, *muse_board = &board;
'''

MAIN = r'''
int main(void) {
    /* Power-on: open muted at 0, silence, settle, amp, ramp, unmute. */
    muse_audio_power(true);
    assert(s_open && s_want_open && s_vol == 80);
    int i = 0;
    expect(i++, "codec_power 1");
    expect(i++, "amp 0");            /* PA off before the open transient */
    expect(i++, "open spk");
    expect(i++, "mute 1");           /* before the mic open, before any amp */
    expect(i++, "vol 0");
    expect(i++, "open mic");
    for (int k = 0; k < 10; k++) expect(i++, "write 256 silence");   /* 40 ms of zeros */
    expect(i++, "delay 60");         /* DAC DC settling */
    expect(i++, "amp 1");
    expect(i++, "vol 20"); expect(i++, "delay 15");
    expect(i++, "vol 40"); expect(i++, "delay 15");
    expect(i++, "vol 60"); expect(i++, "delay 15");
    expect(i++, "vol 80"); expect(i++, "delay 15");
    expect(i++, "mute 0");           /* unmute last */
    expect(i++, "mic_gain");
    assert(n_events == i);
    assert(delay_total <= 200);      /* bounded lock hold */

    /* Power-off: fade to 0, mute, amp off, a beat, then close. */
    n_events = delay_total = 0;
    muse_audio_power(false);
    assert(!s_open);
    i = 0;
    expect(i++, "vol 60"); expect(i++, "delay 15");
    expect(i++, "vol 40"); expect(i++, "delay 15");
    expect(i++, "vol 20"); expect(i++, "delay 15");
    expect(i++, "vol 0");  expect(i++, "delay 15");
    expect(i++, "mute 1");
    expect(i++, "amp 0");
    expect(i++, "delay 20");
    expect(i++, "close spk");
    expect(i++, "close mic");
    expect(i++, "codec_power 0");
    assert(n_events == i);
    assert(delay_total <= 100);

    /* Speaker won't open: supply down again, amp never on. */
    n_events = delay_total = 0; fail_spk_open = 1;
    muse_audio_power(true);
    assert(!s_open && s_want_open);
    expect(0, "codec_power 1"); expect(1, "amp 0"); expect(2, "open spk"); expect(3, "codec_power 0");
    assert(n_events == 4);
    fail_spk_open = 0;

    /* Mic won't open: speaker closed, amp never on (held off before the open). */
    n_events = delay_total = 0; fail_mic_open = 1;
    muse_audio_power(true);
    assert(!s_open);
    i = 0;
    expect(i++, "codec_power 1"); expect(i++, "amp 0"); expect(i++, "open spk");
    expect(i++, "mute 1"); expect(i++, "vol 0");
    expect(i++, "open mic"); expect(i++, "close spk"); expect(i++, "codec_power 0");
    assert(n_events == i);
    fail_mic_open = 0;

    /* DMA buffers don't fit: refused before any codec action, supply down. */
    n_events = delay_total = 0; dma_refuse = 1;
    muse_audio_power(true);
    assert(!s_open);
    expect(0, "codec_power 1"); expect(1, "amp 0"); expect(2, "codec_power 0");
    assert(n_events == 3);

    puts("ok");
    return 0;
}
'''


class MuseAudioAntiPopTest(unittest.TestCase):
    def test_power_sequence_mutes_settles_ramps(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        source = (MUSE / "muse_audio.c").read_text()
        names = ("codec_power", "amp_power", "codecs_reachable", "apply_volume", "open_codecs",
                 "anti_pop_on_locked", "anti_pop_off_locked", "open_locked", "muse_audio_power")
        code = HARNESS + "\n".join(_function(source, n) for n in names) + MAIN
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "antipop.c"
            path.write_text(code)
            subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", str(path),
                                 "-o", str(path.with_suffix("")), "-lm"], check=True)
            result = subprocess.run([str(path.with_suffix(""))], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("ok", result.stdout)


if __name__ == "__main__":
    unittest.main()