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

/* The product status bar (muse_status_bar.c): battery icon + NN%, the wall
 * clock, and the Wi-Fi state -> glyph/color/slash mapping, on the face's
 * status row at 480 square and 360 round. Drives the power states (normal,
 * low, charging, full, unknown, USB-only), asserts the drawn text/color and
 * that the row fits the panel (the circle on a round one).
 * argv: w h round [shot_dir] — shot_dir writes one PPM per state. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep the private tick/batt_symbol visible without adding firmware test APIs. */
#include "../../components/muse/muse_status_bar.c"
#include "../../components/muse/muse_wifi_icon.h"

/* The clock: unsynced until the test says otherwise, then 10:09, 24-hour. */
static bool s_clock_valid;
void muse_clock_poll(void) {}
bool muse_clock_local(struct tm *out)
{
    memset(out, 0, sizeof(*out));
    out->tm_hour = 10;
    out->tm_min = 9;
    return s_clock_valid;
}
bool muse_clock_24h(void) { return true; }

static muse_power_t s_power;
muse_power_t muse_state_power(void) { return s_power; }
bool muse_state_asleep(void) { return false; }
bool muse_ui_dark(void) { return false; }

void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}
size_t muse_sim_strlcpy(char *dst, const char *src, size_t cap)
{
    size_t len = strlen(src);
    if (cap) {
        size_t n = len < cap ? len : cap - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}

static int s_w, s_h;
static bool s_round;

/* The panel's pixels (RGB565), for the screenshot. */
static uint16_t *s_frame;
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    int w = area->x2 - area->x1 + 1;
    for (int y = area->y1; y <= area->y2; y++) {
        memcpy(s_frame + (size_t)y * s_w + area->x1,
               pixels + (size_t)(y - area->y1) * w * 2, (size_t)w * 2);
    }
    lv_display_flush_ready(display);
}
static void screenshot(const char *path)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    fprintf(f, "P6\n%d %d\n255\n", s_w, s_h);
    for (size_t i = 0; i < (size_t)s_w * s_h; i++) {
        uint16_t p = s_frame[i];
        uint8_t rgb[3] = { (uint8_t)((p >> 11) * 255 / 31), (uint8_t)(((p >> 5) & 63) * 255 / 63),
                           (uint8_t)((p & 31) * 255 / 31) };
        fwrite(rgb, 1, sizeof(rgb), f);
    }
    assert(fclose(f) == 0);
}

/* Every corner of the box inside the panel's circle. */
static bool in_circle(lv_area_t b)
{
    const int r = s_w / 2;
    const int xs[] = { b.x1, b.x2 + 1 }, ys[] = { b.y1, b.y2 + 1 };
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            int dx = xs[i] - r, dy = ys[j] - r;
            if (dx * dx + dy * dy > r * r) {
                return false;
            }
        }
    }
    return true;
}

/* The Wi-Fi box as muse_ui.c builds it under CONFIG_MUSE_STATUS_BAR: the
 * glyph label plus the corner-to-corner slash, shown only when offline. */
static lv_obj_t *s_wifi_lbl, *s_wifi_slash;
static void wifi_build(lv_obj_t *row)
{
    lv_obj_t *box = lv_obj_create(row);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_point_t sz;
    lv_text_get_size(&sz, LV_SYMBOL_WIFI, MUSE_UI_FONT_AUX, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_size(box, sz.x, sz.y);
    s_wifi_lbl = lv_label_create(box);
    lv_obj_set_style_text_font(s_wifi_lbl, MUSE_UI_FONT_AUX, 0);
    lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI);
    lv_obj_center(s_wifi_lbl);
    static lv_point_precise_t pts[2];
    pts[0] = (lv_point_precise_t){ 0, sz.y - 1 };
    pts[1] = (lv_point_precise_t){ sz.x - 1, 0 };
    s_wifi_slash = lv_line_create(box);
    lv_line_set_points(s_wifi_slash, pts, 2);
    lv_obj_set_style_line_width(s_wifi_slash, 2, 0);
    lv_obj_set_style_line_rounded(s_wifi_slash, true, 0);
    lv_obj_set_pos(s_wifi_slash, 0, 0);
    lv_obj_add_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN);
}
static void wifi_apply(muse_wifi_state_t state)
{
    muse_wifi_icon_t wi = muse_wifi_icon_style(state);
    lv_label_set_text(s_wifi_lbl, wi.glyph);
    lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(wi.color), 0);
    lv_obj_set_style_line_color(s_wifi_slash, lv_color_hex(wi.color), 0);
    lv_obj_set_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN, !wi.slash);
}

/* The pure mapping: connected accent, joining/failed amber, offline dim+slash. */
static void wifi_map_ok(void)
{
    muse_wifi_icon_t c = muse_wifi_icon_style(MUSE_WIFI_CONNECTED);
    assert(!strcmp(c.glyph, LV_SYMBOL_WIFI) && c.color == MUSE_UI_COL_ACCENT && !c.slash);
    const muse_wifi_state_t amber[] = { MUSE_WIFI_CONNECTING, MUSE_WIFI_FAILED };
    for (size_t i = 0; i < sizeof(amber) / sizeof(amber[0]); i++) {
        muse_wifi_icon_t a = muse_wifi_icon_style(amber[i]);
        assert(!strcmp(a.glyph, LV_SYMBOL_WIFI) && a.color == 0xFFCC72 && !a.slash);
    }
    const muse_wifi_state_t off[] = { MUSE_WIFI_OFF, MUSE_WIFI_NO_NETWORK, MUSE_WIFI_NOT_NEARBY };
    for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
        muse_wifi_icon_t o = muse_wifi_icon_style(off[i]);
        assert(!strcmp(o.glyph, LV_SYMBOL_WIFI) && o.color == MUSE_UI_COL_DISABLED && o.slash);
    }
}

int main(int argc, char **argv)
{
    assert(argc >= 4 && argc <= 5);
    s_w = atoi(argv[1]);
    s_h = atoi(argv[2]);
    s_round = atoi(argv[3]) != 0;
    lv_init();
    lv_display_t *display = lv_display_create(s_w, s_h);
    assert(display);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    size_t bytes = (size_t)s_w * 40 * 2;
    void *buffer = malloc(bytes);
    assert(buffer);
    lv_display_set_buffers(display, buffer, NULL, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    s_frame = calloc((size_t)s_w * s_h, sizeof(*s_frame));
    assert(s_frame);
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_hex(MUSE_UI_COL_BG), 0);

    wifi_map_ok();

    /* The face's status row as muse_ui.c builds it (round: pad_column 4). */
    lv_obj_t *row = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(row);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, s_round ? 4 : 8, 0);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, s_round ? 20 : 12);
    wifi_build(row);
    muse_status_bar_attach(row);
    assert(s_batt && s_time);

    /* Unsynced: "--:--", never a default date. */
    s_power = (muse_power_t){ .battery_pct = 72 };
    tick(NULL);
    assert(!strcmp(lv_label_get_text(s_time), "--:--"));
    s_clock_valid = true;

    const struct {
        const char *name;
        muse_power_t p;
        muse_wifi_state_t wifi;
        const char *batt;
        uint32_t color;
    } scenes[] = {
        { "normal",   { .battery_pct = 72 },                          MUSE_WIFI_CONNECTED,
          LV_SYMBOL_BATTERY_3 " 72%", MUSE_UI_COL_ACCENT },
        { "low",      { .battery_pct = 12 },                          MUSE_WIFI_CONNECTED,
          LV_SYMBOL_BATTERY_EMPTY " 12%", MUSE_UI_COL_DANGER },
        { "charging", { .battery_pct = 40, .charging = true },        MUSE_WIFI_CONNECTED,
          LV_SYMBOL_CHARGE " 40%", MUSE_UI_COL_ACCENT },
        { "full",     { .battery_pct = 100, .charge_done = true },    MUSE_WIFI_CONNECTED,
          LV_SYMBOL_BATTERY_FULL " 100%", MUSE_UI_COL_ACCENT },
        /* A failed gauge read: neutral dim outline, no number, no triangle. */
        { "unknown",  { .battery_pct = -1, .unknown = true },         MUSE_WIFI_CONNECTED,
          LV_SYMBOL_BATTERY_EMPTY, MUSE_UI_COL_DISABLED },
        { "usb",      { .battery_pct = -1, .usb = true },             MUSE_WIFI_OFF,
          LV_SYMBOL_USB, MUSE_UI_COL_ACCENT },
        { "offline",  { .battery_pct = 72 },                          MUSE_WIFI_NO_NETWORK,
          LV_SYMBOL_BATTERY_3 " 72%", MUSE_UI_COL_ACCENT },
    };
    for (size_t i = 0; i < sizeof(scenes) / sizeof(scenes[0]); i++) {
        s_power = scenes[i].p;
        wifi_apply(scenes[i].wifi);
        tick(NULL);
        assert(!strcmp(lv_label_get_text(s_batt), scenes[i].batt));
        assert(lv_color_eq(lv_obj_get_style_text_color(s_batt, 0), lv_color_hex(scenes[i].color)));
        assert(!strcmp(lv_label_get_text(s_time), "10:09"));
        /* A number only with a real reading; the warning triangle is gone. */
        const char *txt = lv_label_get_text(s_batt);
        assert((strchr(txt, '%') != NULL) == (!scenes[i].p.unknown && scenes[i].p.battery_pct >= 0));
        assert(!strstr(txt, LV_SYMBOL_WARNING));
        assert(lv_obj_has_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN) ==
               !muse_wifi_icon_style(scenes[i].wifi).slash);

        lv_obj_update_layout(row);
        lv_area_t b;
        lv_obj_get_coords(row, &b);
        assert(b.x1 >= 0 && b.x2 < s_w);
        assert(abs(b.x1 + b.x2 + 1 - s_w) <= 1);   /* centered */
        for (uint32_t j = 0; j < lv_obj_get_child_count(row); j++) {
            lv_obj_t *c = lv_obj_get_child(row, (int32_t)j);
            if (lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
                continue;
            }
            lv_area_t cb;
            lv_obj_get_coords(c, &cb);
            assert(cb.x1 >= b.x1 && cb.x2 <= b.x2);
            if (s_round) {
                assert(in_circle(cb));
            }
        }
        lv_refr_now(display);
        if (argc >= 5 && argv[4][0]) {
            char path[256];
            snprintf(path, sizeof path, "%s/status-%d-%s.ppm", argv[4], s_w, scenes[i].name);
            screenshot(path);
        }
    }

    printf("%dx%d round=%d: status bar ok\n", s_w, s_h, s_round);
    return 0;
}