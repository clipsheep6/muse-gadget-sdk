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

/*
 * Waveshare ESP32-S3-Touch-AMOLED-2.16: 480x480 CO5300 AMOLED with CST9220
 * touch, ES8311 speaker + ES7210 dual mic, AXP2101 PMU, PCF85063 RTC.
 * KEY3 (GPIO18, active low, board pull-up) is talk; BOOT (GPIO0) is aux.
 * PWR reaches only the PMU, so its key edges are latched over I2C and
 * reported as POWER (exit talk, never talk: PRD §5.2). Schematic-checked:
 * the PMU IRQ line is not wired to the ESP32 (I2C polling still works),
 * DCDC1=VCC3V3, ALDO1=A3V3 (codecs).
 */

#include "esp_err.h" /* this BSP's display.h uses esp_err_t without including it */

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "es7210_adc.h"
#include "es8311_codec.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_board.h"
#include "muse_lcd_bands.h"
#include "muse_lcd_touch_read.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_pmu.h"
#include "muse_lvgl_hold.h"
#include "muse_settings.h"
#include "muse_ui.h"
#include "pcf85063.h"
#if CONFIG_MUSE_216_AEC_FRONTEND
#include "s3_216_afe.h"
#endif

static const char *TAG = "board";

#define DRAW_BUF_LINES 118 /* four bands to the screen (muse_lcd_bands.h) */
/* Two internal DMA band buffers (muse_lcd_bands.c), 8 rows each (7.5 KiB,
 * 15 KiB total). Restored from the temporary 4-row workaround once
 * CONFIG_MUSE_STACKS_IN_PSRAM moved ~34 KiB of app task stacks to PSRAM
 * (216 overlay, 2026-12-21), leaving internal DMA for the bands plus the
 * audio path; the audio_init dma_fits guards refuse gracefully if it ever
 * runs short again. */
#define LCD_CHUNK_BYTES (BSP_LCD_H_RES * 8 * 2)

#define KEY_GPIO GPIO_NUM_18 /* KEY3, active low with the board's pull-up */
#define PMU_KEY_EVERY 2      /* poll the PMU over I2C every 20 ms */

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static muse_gpio_button_t s_key, s_boot;

/* The AXP2101 records USB vs PWR wake. Reuse the BSP bus during normal init. */
static esp_err_t early_power(muse_cd_reading_t *out)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
    return muse_pmu_early(bsp_i2c_get_handle(), out);
}

/* deep_sleep() held these pads and routed the wake keys to RTC; a wake boots
 * here (init, or SAFE's safe_init) and takes them back. On a plain power-on
 * nothing is held and every call is a no-op. */
static void sleep_hold_release(void)
{
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(BSP_POWER_AMP_IO);
    gpio_hold_dis(BSP_LCD_RST);
    gpio_hold_dis(BSP_LCD_TOUCH_RST);
    rtc_gpio_deinit(KEY_GPIO);
    rtc_gpio_deinit(GPIO_NUM_0);
}

static esp_err_t init(void)
{
    sleep_hold_release();
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
    /* Speaker PA enable, off until muse_audio's anti-pop sequence raises it
     * (audio_power). Both audio paths create the ES8311 with pa_pin =
     * GPIO_NUM_NC, so the driver never drives it; this holds it low through
     * the codec supply ramp and open transient. */
    const gpio_config_t pa = { .pin_bit_mask = 1ULL << BSP_POWER_AMP_IO, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&pa), TAG, "PA");
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    /* RTC on the shared bus (SPEC §7.2): a failure leaves the software clock;
     * tried before the PMU, whose own failure returns early below. */
    if (pcf85063_init(bsp_i2c_get_handle()) != ESP_OK) {
        ESP_LOGW(TAG, "RTC unavailable: time kept in software only");
    }
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_key, KEY_GPIO), TAG, "key button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "boot button");

    /* PWR reaches only the PMU: latch its key IRQs and poll them over I2C.
     * Drain the latch; the press that turned the board on may still be held. */
    esp_err_t err = muse_pmu_init(bsp_i2c_get_handle(), true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU unavailable (%s): battery status disabled", esp_err_to_name(err));
        return ESP_OK;
    }
    (void)muse_pmu_poll_key();
    /* Key shutdown back on, whatever a reset in a held PWR press left (a 16 s
     * shutdown cleared then stays off, the datasheet default). */
    (void)muse_pmu_set_key_shutdown(true);   /* logs if it can't */

    /* Only DCDC1 (VCC3V3) and ALDO1 (A3V3, for the codecs) feed anything; the
     * schematic leaves the rest unconnected. Waveshare's AXP2101 example and
     * xiaozhi's board turn them off too. */
    err = muse_pmu_keep_rails(BIT(0), BIT(0));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "unused rails left on (%s)", esp_err_to_name(err));
    }
    return ESP_OK;
}

/* The CO5300 needs even-aligned update windows. */
static void round_area(lv_event_t *e)
{
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

/* The BSP's CO5300 init list (BSP 2.0.1 lcd_init_cmds), held dark: brightness
 * 0x51=0 instead of 0xFF, and no display-on (0x29) at the end. The BSP's own
 * list lights the panel at full brightness inside esp_lcd_panel_init() and
 * then waits 600 ms before returning, so random power-on GRAM shows until
 * LVGL's first frame (the boot flash). Here the panel stays off and dark
 * until the first frame is in GRAM (display_start). */
static const co5300_lcd_init_cmd_t lcd_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 600},   /* sleep out, the BSP's settle */
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0x00}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x36, (uint8_t[]){0xA0}, 1, 0},
};

/* bsp_display_new() less its light-up: the same QSPI bus, IO and CO5300, but
 * the init list above keeps the panel dark (display off, brightness 0). */
static esp_err_t panel_new(esp_lcd_panel_handle_t *ret_panel)
{
    const spi_bus_config_t bus =
        CO5300_PANEL_BUS_QSPI_CONFIG(BSP_LCD_PCLK, BSP_LCD_DATA0, BSP_LCD_DATA1, BSP_LCD_DATA2, BSP_LCD_DATA3,
                                     LCD_CHUNK_BYTES);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_SPI_NUM, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");
    esp_err_t ret = ESP_OK;
    esp_lcd_panel_io_spi_config_t io_cfg = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_cfg.trans_queue_depth = 3;   /* as the BSP sets it */
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_cfg, &s_io),
                      fail_bus, TAG, "panel io");
    co5300_vendor_config_t vendor_cfg = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags.use_qspi_interface = 1,
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_cfg,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_co5300(s_io, &panel_cfg, ret_panel), fail_io, TAG, "co5300");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(*ret_panel), fail_panel, TAG, "panel reset");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(*ret_panel), fail_panel, TAG, "panel init");
    return ESP_OK;

    /* A late failure must not leak the bus and its DMA on the retry path. */
fail_panel:
    esp_lcd_panel_del(*ret_panel);
    *ret_panel = NULL;
fail_io:
    esp_lcd_panel_io_del(s_io);
    s_io = NULL;
fail_bus:
    spi_bus_free(BSP_LCD_SPI_NUM);
    return ret;
}

/* Display-on (0x29), sent between bands once the first frame is in GRAM.
 * Checked and retried: a lost write here leaves the panel permanently dark
 * (the wake path re-asserts it too). */
static void send_display_on(void *arg)
{
    (void)arg;
    for (int i = 0; i < 3; i++) {
        if (esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x29 << 8), NULL, 0) == ESP_OK) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGE(TAG, "display-on (0x29) failed: panel stays dark");
}

static void set_brightness(int pct);   /* below, beside the other panel hooks */
static bool display_lock(int timeout_ms);

/*
 * bsp_display_start(), less its draw buffers and its light-up: the BSP's are
 * PSRAM, and every flush from them needs a fresh 46 KB internal DMA bounce
 * buffer, which can't be had once Wi-Fi and BLE are up. The bands go out
 * through two fixed 7 KB internal buffers instead; 9 KB ones left 1 KB free
 * while Wi-Fi joined. The panel lights only after the first frame is flushed.
 */
static lv_display_t *display_start(lv_indev_t **touch)
{
    const int64_t t0 = esp_timer_get_time();
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }

    esp_lcd_panel_handle_t panel;
    if (panel_new(&panel) != ESP_OK) {
        return NULL;
    }

    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }
    lv_display_add_event_cb(disp, round_area, LV_EVENT_INVALIDATE_AREA, NULL);

    /* As the BSP's own bsp_display_start() maps touch at ROTATE_0. */
    const bsp_display_cfg_t touch_cfg = {
        .touch_flags = { .swap_xy = 1, .mirror_y = 1 },
    };
    if (bsp_touch_new(&touch_cfg, &s_tp) != ESP_OK) {
        return NULL;
    }

    esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_cfg.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    *touch = esp_lv_adapter_register_touch(&tp_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }

    /* First frame into GRAM before the panel lights: a black screen (the UI
     * screens build after this), so boot shows black -> UI, never random
     * GRAM. lv_refr_now flushes synchronously under the LVGL lock; its last
     * piece may still be on the bus, so the light-up goes through
     * muse_lcd_bands_run, which runs only after every queued band has gone. */
    if (display_lock(-1)) {
        lv_obj_t *scr = lv_screen_active();
        lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
        lv_refr_now(disp);
        esp_lv_adapter_unlock();
        /* The person's setting (FSM default 70 until one is chosen), the same
         * value the UI's frame tick applies next: no second brightness step. */
        const int pct = muse_settings_brightness();
        set_brightness(pct);
        muse_lcd_bands_run(send_display_on, NULL);
        ESP_LOGI(TAG, "first frame flushed, panel on (%d%%, %d ms)", pct,
                 (int)((esp_timer_get_time() - t0) / 1000));
    } else {
        /* No black frame in GRAM: lighting now would show random power-on
         * GRAM (the boot flash this path removes). Stay dark. */
        ESP_LOGE(TAG, "first-frame lock failed: panel left dark");
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void send_brightness(void *level)
{
    /* CO5300 "write display brightness" (0x51), as the BSP sends it. */
    if (esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), level, 1) != ESP_OK) {
        ESP_LOGW(TAG, "brightness write failed");
    }
}

static void set_brightness(int pct)
{
    uint8_t level = (uint8_t)(pct * 255 / 100);
    muse_lcd_bands_run(send_brightness, &level);
}

static void send_sleep(void *sleep)
{
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | ((*(bool *)sleep ? 0x10 : 0x11) << 8), NULL, 0);
}

/* Plain SLPIN/SLPOUT over the QSPI command path. The driver's own sleep also
 * enters deep standby, whose wake pulses the reset line; panel (GPIO39) and
 * touch (GPIO40) resets are separate lines here. */
static void panel_sleep(bool sleep)
{
    muse_lcd_bands_run(send_sleep, &sleep);
    vTaskDelay(pdMS_TO_TICKS(120)); /* settle before the next command */
    if (!sleep) {
        /* Wake re-asserts display-on: SLPOUT alone leaves a display-off panel
         * dark, so a boot light-up lost to a skipped bands job recovers here. */
        muse_lcd_bands_run(send_display_on, NULL);
    }
}

/*
 * Screen off: LVGL stops, and the touch controller is put to sleep with the
 * CST9217's deep-sleep command (0xD1 0x05, as on the 1.75C), where it only
 * answers its reset line (GPIO40).
 */
static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
        esp_lcd_panel_io_tx_param(s_tp->io, 0xD1, (uint8_t[]){ 0x05 }, 1);
    } else {
        gpio_set_level(BSP_LCD_TOUCH_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(BSP_LCD_TOUCH_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(50)); /* as the driver waits after its reset */
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

/* The BSP audio path's DMA budget (muse_audio_dma.h). bsp_audio_init() aborts
 * on a failed I2S allocation (CONFIG_BSP_ERROR_CHECK: ESP_ERROR_CHECK) and its
 * err: unwind leaves the channel handles dangling, so the next call asserts on
 * a NULL data interface — guard before calling it. Its channels init mono
 * (2 B/frame) at ESP-IDF's default 6x240, then muse_audio opens them stereo
 * (4 B/frame): both allocations must fit, summed (the old buffers aren't
 * counted as freed, muse_audio_dma.h). */
static bool bsp_dma_fits(void)
{
    const muse_audio_dma_t init = muse_audio_dma_budget(0, 0, 2, 2);
    const muse_audio_dma_t open = muse_audio_dma_budget(0, 0, 4, 2);
    const size_t free = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    return muse_audio_dma_fits(&open, free, largest) && free >= init.need + open.need;
}

/* Board-local stand-in for bsp_audio_codec_speaker_init() +
 * bsp_audio_codec_microphone_init(). The BSP hardcodes pa_pin =
 * BSP_POWER_AMP_IO, so the ES8311 driver enables the PA inside
 * esp_codec_dev_open — before muse_audio can mute — and the DAC's post-open DC
 * transient reaches the speaker (the power-on pop). This mirrors the BSP's I2S
 * and codec setup but leaves the PA to the audio_power hook (pa_pin =
 * GPIO_NUM_NC). The BSP keeps its I2S handles private (no getter), so the
 * channels are owned here; I2C stays on the BSP bus (bsp_i2c_get_handle). */
static esp_err_t bsp_fallback_codecs(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    *spk = NULL;
    *mic = NULL;
    i2s_chan_handle_t tx = NULL, rx = NULL;
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_ctrl_if_t *dac_ctrl = NULL, *adc_ctrl = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_if_t *dac = NULL, *adc = NULL;
    bool tx_on = false, rx_on = false;
    esp_err_t ret = ESP_OK;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_GOTO_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), fail, TAG, "i2s channel");
    /* Mono duplex at ESP-IDF's default 6x240, as the BSP inits it; muse_audio
     * reopens stereo at 16 kHz (bsp_dma_fits budgets both). */
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(22050),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
        },
    };
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), fail, TAG, "i2s tx");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), fail, TAG, "i2s rx");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(tx), fail, TAG, "i2s tx on");
    tx_on = true;
    ESP_GOTO_ON_ERROR(i2s_channel_enable(rx), fail, TAG, "i2s rx on");
    rx_on = true;

    data_if = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = CONFIG_BSP_I2S_NUM, .rx_handle = rx, .tx_handle = tx });
    dac_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = BSP_I2C_NUM, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bsp_i2c_get_handle() });
    adc_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = BSP_I2C_NUM, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = bsp_i2c_get_handle() });
    gpio_if = audio_codec_new_gpio();
    ESP_GOTO_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_ERR_NO_MEM, fail, TAG, "codec interfaces");

    dac = es8311_codec_new(&(es8311_codec_cfg_t){
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_NC,   /* audio_power owns the PA (anti-pop), not the driver */
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    });
    ESP_GOTO_ON_FALSE(dac, ESP_FAIL, fail, TAG, "ES8311 not responding");
    /* mic_selected 0: the driver defaults to MIC1 | MIC2, as the BSP leaves it. */
    adc = es7210_codec_new(&(es7210_codec_cfg_t){ .ctrl_if = adc_ctrl });
    ESP_GOTO_ON_FALSE(adc, ESP_FAIL, fail, TAG, "ES7210 not responding");

    *spk = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if });
    *mic = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if });
    ESP_GOTO_ON_FALSE(*spk && *mic, ESP_FAIL, fail, TAG, "codec devices");
    return ESP_OK;

fail:
    /* Reverse order: devices, codec interfaces, gpio/ctrl/data, then channels. */
    if (*spk) esp_codec_dev_delete(*spk);
    if (*mic) esp_codec_dev_delete(*mic);
    *spk = NULL;
    *mic = NULL;
    if (adc) audio_codec_delete_codec_if(adc);
    if (dac) audio_codec_delete_codec_if(dac);
    if (gpio_if) audio_codec_delete_gpio_if(gpio_if);
    if (adc_ctrl) audio_codec_delete_ctrl_if(adc_ctrl);
    if (dac_ctrl) audio_codec_delete_ctrl_if(dac_ctrl);
    if (data_if) audio_codec_delete_data_if(data_if);
    if (rx_on) i2s_channel_disable(rx);
    if (tx_on) i2s_channel_disable(tx);
    if (rx) i2s_del_channel(rx);
    if (tx) i2s_del_channel(tx);
    return ret;
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
#if !CONFIG_MUSE_LOCAL_TEST
    /* Provisioning needs no voice, and the I2S + AEC path holds ~28 KiB of
     * internal DMA the avatar decoder needs (MOTION_SRAM_MIN). Refuse with
     * NO_MEM: muse_audio_init carries on with voice off, and ensure_open
     * retries this init on the first voice read or write after pairing.
     * The bench build keeps boot audio for its self-test and calibration. */
    if (muse_link_state() <= MUSE_LINK_CONFIRM) {
        static bool logged;
        if (!logged) {
            logged = true;
            ESP_LOGI(TAG, "audio deferred: provisioning keeps internal DMA for the avatar");
        }
        return ESP_ERR_NO_MEM;
    }
#endif
    muse_audio_dma_probe("audio init");
#if CONFIG_MUSE_216_AEC_FRONTEND
    /* L1 front-end (P1-T15): the board owns the ES7210 TDM mic path + FD AFE
     * and returns echo-cancelled mono through mic_read. audio_init returns
     * the speaker only (mic codec NULL); mic_init/mic_power stay NULL
     * (muse_board.h:219-231). A failed init falls back to the BSP path. */
    if (s3_216_afe_init(spk) == ESP_OK) {
        *mic = NULL;
        muse_audio_dma_probe("audio up (L1 AFE)");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "L1 AEC front-end unavailable; BSP dual-mic path (half duplex)");
#endif
    /* Neither path's DMA fits: return ESP_FAIL so muse_voice_start sets
     * MUSE_MODE_ERROR ("Audio didn't start") instead of the BSP aborting. */
    if (!bsp_dma_fits()) {
        ESP_LOGE(TAG, "audio unavailable: BSP DMA budget doesn't fit; voice stays off");
        return ESP_FAIL;
    }
    esp_err_t err = bsp_fallback_codecs(spk, mic);
    if (err == ESP_OK) {
        muse_audio_dma_probe("audio up (BSP fallback)");
    }
    return err;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* Speaker PA (BSP_POWER_AMP_IO, GPIO46, active high). muse_audio's anti-pop
 * sequence calls this on after the DAC settles and off before the codecs
 * close; init() holds it low until then. */
static void audio_power(bool on)
{
    gpio_set_level(BSP_POWER_AMP_IO, on ? 1 : 0);
}

/* KEY3 and PWR: KEY3 alone talks. PWR is the power key only (PRD §5.2): its
 * latched edges go to the product key roles as POWER (exit talk), never into
 * talk. The PMU latch is polled so a long PWR hold powers off through the PMU
 * (shutdown stays enabled — PWR is power here, not a talk key).
 * A click (both edges in one read, or a press and release between polls) is
 * reported as POWER press + release in one poll. */
static unsigned poll_buttons(void)
{
    static unsigned tick;
    unsigned edges = 0;
    /* PWR only reaches the PMU, as on the 1.75. */
    if (muse_pmu_key_due(&tick, PMU_KEY_EVERY)) {
        unsigned pmu = muse_pmu_poll_key();
        if ((pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) == (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) {
            /* Both edges in one read: a whole press since the last (a click
             * between PMU reads, or while wait_buttons slept on KEY3/BOOT). */
            edges |= MUSE_BTN_POWER_PRESS | MUSE_BTN_POWER_RELEASE;
        } else if (pmu & MUSE_PMU_KEY_PRESS) {
            edges |= MUSE_BTN_POWER_PRESS;
        } else if (pmu & MUSE_PMU_KEY_RELEASE) {
            edges |= MUSE_BTN_POWER_RELEASE;
        }
        /* PWR is the power key here (KEY3 talks, PRD §5.2): a long hold SHOULD
         * power off through the PMU. The talk-interlock other boards apply (PWR
         * is their talk key) would defeat hardware off, so keep shutdown enabled
         * (UX review D2). */
        if (pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE))
            (void)muse_pmu_set_key_shutdown(true);   /* logs if it can't */
    }
    edges |= muse_input_press_seen_for(muse_gpio_button_poll(&s_key));   /* KEY3 is talk */
    edges |= muse_input_press_seen_for(muse_gpio_button_poll(&s_boot) << 2); /* BOOT is aux */
    return edges;
}

static void wait_buttons(int timeout_ms)
{
    /* The PMU's IRQ line isn't wired to the ESP32, so PWR can't wake the chip
     * from light sleep; the PMU handles power on/off itself. */
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_key, &s_boot }, 2, timeout_ms);
}

/* SAFE mode (muse_board_t.safe_display_off): the AMOLED held in reset (it drops its frame and stays dark; no backlight). */
static void safe_display_off(void)
{
    muse_board_pin_hold(BSP_LCD_RST, 0);   /* GPIO39 (its BSP 2.0.1) */
}

/* The SAFE key (muse_board_t.safe_key: the way into and out of SAFE): KEY3 (GPIO18, the talk key), read raw. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(KEY_GPIO, true);
}

/* SAFE skips init(); a boot into SAFE after a deep sleep still needs the
 * held pads and the RTC-routed wake keys back (the SAFE key reads KEY3 raw). */
static esp_err_t safe_init(void)
{
    sleep_hold_release();
    return ESP_OK;
}

/*
 * The long-idle tier (muse_board_t.deep_sleep, muse_deepsleep.h): the input
 * task calls this after a long continuous rest on battery — display paused
 * (the AMOLED already in SLPIN, the touch in its deep sleep), voice resting
 * (codecs closed, PA off), Wi-Fi napping. The chip deep sleeps; KEY3 or BOOT
 * (both RTC pads) wakes it into a fresh boot, and PWR still reaches the PMU
 * for a hardware off/on. The AXP2101 and the PCF85063 stay powered. Nothing
 * in PSRAM needs to survive: framebuffers redraw, avatars reload from flash,
 * pairing and settings live in NVS.
 */
static esp_err_t deep_sleep(void)
{
    /* A key still held would wake it at once, or read as a press at boot. */
    while (gpio_get_level(KEY_GPIO) == 0 || gpio_get_level(GPIO_NUM_0) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    /* The PA off and the panel/touch resets inactive, held through the sleep
     * so the floating pads can't glitch them (the codecs' A3V3 rail stays:
     * the PMU keeps its registers across a deep sleep, and init()'s
     * keep_rails turns nothing back on). */
    muse_board_pin_hold(BSP_POWER_AMP_IO, 0);
    muse_board_pin_hold(BSP_LCD_RST, 1);
    muse_board_pin_hold(BSP_LCD_TOUCH_RST, 1);
    gpio_hold_en(BSP_POWER_AMP_IO);
    gpio_hold_en(BSP_LCD_RST);
    gpio_hold_en(BSP_LCD_TOUCH_RST);
    gpio_deep_sleep_hold_en();
    /* The wake keys as RTC inputs, their pull-ups kept through the sleep. */
    const gpio_num_t wake[2] = { KEY_GPIO, GPIO_NUM_0 };
    for (int i = 0; i < 2; i++) {
        rtc_gpio_init(wake[i]);
        rtc_gpio_set_direction(wake[i], RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pullup_en(wake[i]);
        rtc_gpio_pulldown_dis(wake[i]);
    }
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext1_wakeup_io(BIT64(KEY_GPIO) | BIT64(GPIO_NUM_0),
                                                        ESP_EXT1_WAKEUP_ANY_LOW), TAG, "wake keys");
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);   /* the RTC IO pull-ups */
    /* The flash and PSRAM share VDD_SDIO: off through the sleep; the ROM boot
     * on wake powers it back. RTC memory stays (the boot guard's record). */
    esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_OFF);
    ESP_LOGI(TAG, "deep sleep: KEY3 or BOOT wakes");
    vTaskDelay(pdMS_TO_TICKS(50));   /* the log line out before the console goes */
    esp_deep_sleep_start();
    return ESP_FAIL;   /* still running: deep sleep didn't start */
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-Touch-AMOLED-2.16",
    .oled = true,   /* self-lit panel: Appearance defaults to Dark */
    .width = BSP_LCD_H_RES, .height = BSP_LCD_V_RES, .round = false, .touch = true, .diagonal_in = 2.16f,
    /* Rounded-square glass; the BSP documents no corner radius, so a
     * conservative 40 px keeps UI text clear of the corners (待标定). */
    .corner_px = 40,
    .talk_button = "key", .aux_button = "boot",
    /* The face draws a mic icon at talk_hint; make it a real hold-to-talk target
     * beside KEY3 instead of a dead affordance (UX review N1, as on AIDOL). */
    .touch_talk = true,
    .talk_wake_only = true,   /* waking KEY3 only lights the screen: no vibration/listening from the wake press */
    /* The buttons are on the top edge: BOOT, PWR, KEY3 from the left, seen from
     * the front. Icons sit between the edge and the ring, under KEY3 and BOOT. */
    .talk_hint = { LV_ALIGN_TOP_MID, 113, 6 },
    .aux_hint = { LV_ALIGN_TOP_MID, -113, 6 },
    .frame_ms = 40,
    .init = init,
    .safe_init = safe_init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .audio_power = audio_power,
#if CONFIG_MUSE_216_AEC_FRONTEND
    /* The front-end owns the mic path: echo-cancelled mono via mic_read, and
     * echo_cancelled lets the shared voice loop open full duplex / barge-in.
     * mic_init/mic_power stay NULL (a board with a speaker, muse_board.h). */
    .mic_read = s3_216_afe_mic_read,
    .echo_cancelled = s3_216_afe_echo_cancelled,
    .i2s_dma_desc = S3_216_AFE_DMA_DESC,   /* the TX channel as s3_216_afe_init makes it */
    .i2s_dma_frames = S3_216_AFE_DMA_FRAMES,
    .i2s_ready_at_init = true,
#endif
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = muse_pmu_read_power,
    .rtc_read = pcf85063_read_time,
    .rtc_write = pcf85063_write_time,
    .charged = MUSE_CHARGED_DONE,   /* the AXP2101's charge-done state */
    .power_off = muse_pmu_power_off,
    .deep_sleep = deep_sleep,
    .charge_enable = muse_pmu_charge_enable,   /* the AXP2101's REG18[1], verified by readback */
    .battery_shutdown_mv = 3300,   /* USB cold start resumes at 3600 mV. */
    .early_power = early_power,
    .early_power_off = muse_pmu_power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
