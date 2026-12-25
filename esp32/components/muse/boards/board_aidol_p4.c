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
/* PDTECH AIDOL badge: single-lane JD9855, independent touch and audio buses. */
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_cst816s.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_lcd_touch_read.h"
#include "muse_mem.h"
#include "muse_settings.h"

static const char *TAG = "board";

#define LCD_W 360
#define LCD_H 360
#define LCD_RST GPIO_NUM_24
#define LCD_BL_PWM GPIO_NUM_26
#define LCD_BL_CHANNEL LEDC_CHANNEL_1
#define LCD_BL_TIMER LEDC_TIMER_1
#define LCD_BL_MAX ((1 << 10) - 1)

/* The DSI PHY's 2.5 V comes from the P4's LDO VO3. */
#define DPHY_LDO_CHAN 3
#define DPHY_LDO_MV 2500
#define DSI_LANES 1
#define DSI_LANE_MBPS 300
#define DPI_CLOCK_MHZ 15

#define I2C_SDA GPIO_NUM_7
#define I2C_SCL GPIO_NUM_8
#define I2C_HZ 400000

#include "aidol_audio.h"
#include "aidol_power.h"
#if CONFIG_MUSE_216_AEC_FRONTEND
#include "s3_216_afe.h"
#endif

#define TALK_GPIO GPIO_NUM_47      /* BOOT */
/* Coin vibration motor on the MOTOR net (badge schematic): GPIO46 drives an
 * SS8050 low-side switch (R57 0R base, R58 1k pull-down, D3 flyback), active
 * high. The pull-down keeps it off through reset/boot. On/off only, as the
 * donor wires it; no strength control. */
#define MOTOR_GPIO GPIO_NUM_46

/* BOE 1.8-inch panel register sequence from PDTECH Adio1-Doubao. */
typedef struct {
    uint8_t cmd;
    uint8_t data[32];
    uint8_t data_len;
    uint16_t delay_ms;
} jd9855_lcd_init_cmd_t;

static const jd9855_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xDE, {0x00}, 1, 0},
    {0xDF, {0x98, 0x55}, 2, 0},
    {0xCE, {0x0D, 0x00}, 2, 0},
    {0xB2, {0x1F}, 1, 0},
    {0xB7, {0x01, 0x2D, 0x01, 0x55}, 4, 0},
    {0xBB, {0x1B, 0x64, 0xC4, 0x0E, 0x3E, 0xF5}, 6, 0},
    {0xBC, {0x03, 0x22, 0xF3, 0xC0}, 4, 0},
    {0xC0, {0x22, 0xA4}, 2, 0},
    {0xC3, {0x00, 0x02, 0x2A, 0x0B, 0x08, 0x48, 0x08, 0x04, 0x62, 0x30, 0x30}, 11, 0},
    {0xC4, {0x40, 0x00, 0xAD, 0x68, 0x43, 0x07, 0x04, 0x16, 0x43, 0x07, 0x04}, 11, 0},
    {0xC8, {0x3F, 0x31, 0x28, 0x25, 0x25, 0x27, 0x22, 0x22, 0x20, 0x1F, 0x1C, 0x12, 0x0F, 0x0B, 0x02, 0x02, 0x3F, 0x31, 0x28, 0x25, 0x25, 0x27, 0x22, 0x22, 0x20, 0x1F, 0x1C, 0x12, 0x0F, 0x0B, 0x02, 0x02}, 32, 0},
    {0xD3, {0x28, 0x13}, 2, 0},
    {0xD7, {0x18, 0x30}, 2, 0},
    {0xD9, {0x00, 0x00, 0xFF, 0x00, 0xF0, 0x00}, 6, 0},
    {0xDE, {0x01}, 1, 0},
    {0xB7, {0x13, 0xE7, 0x64, 0x39, 0x06, 0x36, 0x19, 0x1C}, 8, 0},
    {0xBE, {0x00}, 1, 0},
    {0xC1, {0x05, 0x4A, 0x80}, 3, 0},
    {0xC2, {0x00, 0x16, 0xDA, 0xE7}, 4, 0},
    {0xC7, {0x00, 0x00, 0x00, 0x38, 0x08, 0x08, 0x00, 0x01}, 8, 0},
    {0xC8, {0x00, 0x00, 0x00, 0x00, 0x15, 0x3B}, 6, 0},
    {0xC9, {0x06, 0x04, 0x0A, 0x08, 0x1E}, 5, 0},
    {0xCA, {0x00, 0x35, 0x15, 0x1F, 0x1F}, 5, 0},
    {0xCB, {0x07, 0x05, 0x0B, 0x09, 0x1E}, 5, 0},
    {0xCC, {0x01, 0x35, 0x15, 0x1F, 0x1F}, 5, 0},
    {0xCD, {0x09, 0x0B, 0x05, 0x07, 0x1E}, 5, 0},
    {0xCE, {0x01, 0x35, 0x1F, 0x15, 0x1F}, 5, 0},
    {0xCF, {0x08, 0x0A, 0x04, 0x06, 0x1E}, 5, 0},
    {0xD0, {0x00, 0x35, 0x1F, 0x15, 0x1F}, 5, 0},
    {0xD1, {0x02, 0x30}, 2, 0},
    {0xD2, {0x02, 0x03, 0x52, 0xDF, 0xDD}, 5, 0},
    {0xD3, {0x3B, 0x04, 0x48}, 3, 0},
    {0xD5, {0x10, 0x10, 0x07, 0x07, 0x0F, 0x94, 0x26}, 7, 0},
    {0xD6, {0x00, 0x00, 0x40}, 3, 0},
    {0xD7, {0x00, 0x00, 0x20}, 3, 0},
    {0xDE, {0x02}, 1, 0},
    {0xB6, {0x1C}, 1, 0},
    {0xDE, {0x00}, 1, 0},
    {0x4D, {0x00}, 1, 0},
    {0x4E, {0x00}, 1, 0},
    {0x4F, {0x00}, 1, 0},
    {0x4C, {0x01}, 1, 0},
    {0x4C, {0x00}, 1, 10},
    {0x36, {0x00}, 1, 0},
    {0x3A, {0x66}, 1, 0},
    {0x35, {0}, 0, 0},
    {0x2A, {0x00, 0x00, 0x01, 0x68}, 4, 0},
    {0x2B, {0x00, 0x00, 0x01, 0x68}, 4, 0},
    {0x3A, {0x55}, 1, 0},
    {0x11, {0}, 0, 120},
    {0x29, {0}, 0, 50},
};

static i2c_master_bus_handle_t s_touch_bus;
static i2c_master_bus_handle_t s_i2c;
static muse_gpio_button_t s_talk;
static bool s_bl_ready;

static esp_err_t init(void)
{
    /* This LCD's backlight is harsher than the 216 AMOLED at the same percent
     * (display-color report): a unit that never chose a brightness starts at
     * 50, not the shared 70. The display FSM presets 70 before board init;
     * this overrides it through the same seam, before muse_settings_init reads
     * it. NVS "bright" still wins once the person adjusts; the slider keeps
     * the full 0-100 range. The 216 keeps its own 70 default. */
    muse_settings_set_brightness_default(50);
    aidol_power_preflight();
    i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "BOOT");
    const gpio_config_t motor = { .pin_bit_mask = 1ULL << MOTOR_GPIO, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&motor), TAG, "motor");
    gpio_set_level(MOTOR_GPIO, 0);

    i2c_cfg.i2c_port = I2C_NUM_0;
    i2c_cfg.sda_io_num = GPIO_NUM_29;
    i2c_cfg.scl_io_num = GPIO_NUM_30;
    return i2c_new_master_bus(&i2c_cfg, &s_touch_bus);
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}


static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL_PWM, 0);
}

static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LCD_BL_TIMER,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    const ledc_channel_config_t ch = {
        .gpio_num = LCD_BL_PWM,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LCD_BL_CHANNEL,
        .timer_sel = LCD_BL_TIMER,
        .duty = 0,
        .flags.output_invert = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch), TAG, "backlight channel");
    s_bl_ready = true;
    return ESP_OK;
}

static void set_brightness(int pct)
{
    if (!s_bl_ready) {
        return;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LCD_BL_CHANNEL, pct * LCD_BL_MAX / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LCD_BL_CHANNEL);
}

static esp_err_t lcd_new(esp_lcd_panel_handle_t *ret_panel, uint8_t num_fbs)
{
    static esp_ldo_channel_handle_t s_ldo;
    const esp_ldo_channel_config_t ldo_cfg = { .chan_id = DPHY_LDO_CHAN, .voltage_mv = DPHY_LDO_MV };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_ldo), TAG, "DSI PHY LDO");

    /* phy_clk_src 0: ESP-IDF picks the PHY's PLL reference for the silicon
     * (XTAL on v3.x, PLL_F20M before). MIPI_DSI_PHY_CLK_SRC_DEFAULT always
     * names PLL_F20M, which can abort the display's start on v3.x. */
    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = DSI_LANES,
        .phy_clk_src = 0,
        .lane_bit_rate_mbps = DSI_LANE_MBPS,
    };
    esp_lcd_dsi_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &bus), TAG, "DSI bus");
    const esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(bus, &dbi_cfg, &io), TAG, "DSI command IO");

    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = DPI_CLOCK_MHZ,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = num_fbs,
        .video_timing = {
            .h_size = LCD_W,
            .v_size = LCD_H,
            .hsync_back_porch = 30,
            .hsync_pulse_width = 10,
            .hsync_front_porch = 30,
            .vsync_back_porch = 20,
            .vsync_pulse_width = 10,
            .vsync_front_porch = 20,
        },
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_dpi(bus, &dpi_cfg, ret_panel), TAG, "DPI panel");
    const gpio_config_t rst = { .pin_bit_mask = 1ULL << LCD_RST, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&rst), TAG, "JD9855 reset");
    gpio_set_level(LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
    for (size_t i = 0; i < sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]); ++i) {
        const jd9855_lcd_init_cmd_t *cmd = &lcd_init_cmds[i];
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, cmd->cmd, cmd->data_len ? cmd->data : NULL,
                                                    cmd->data_len), TAG, "JD9855 init");
        if (cmd->delay_ms) vTaskDelay(pdMS_TO_TICKS(cmd->delay_ms));
    }
    return esp_lcd_panel_init(*ret_panel);
}

static lv_indev_t *touch_start(lv_display_t *disp)
{
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
    io_cfg.scl_speed_hz = I2C_HZ;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_touch_handle_t tp;
    const esp_lcd_touch_config_t tc = {
        .x_max = LCD_W,
        .y_max = LCD_H,
        .rst_gpio_num = GPIO_NUM_27,
        .int_gpio_num = GPIO_NUM_NC,
    };
    if (esp_lcd_new_panel_io_i2c(s_touch_bus, &io_cfg, &io) != ESP_OK
        || esp_lcd_touch_new_i2c_cst816s(io, &tc, &tp) != ESP_OK) {
        ESP_LOGE(TAG, "CST816S driver");
        if (io) esp_lcd_panel_io_del(io);
        return NULL;
    }
    esp_lv_adapter_touch_config_t ic = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    ic.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    return esp_lv_adapter_register_touch(&ic);
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    cfg.task_core_id = MUSE_UI_CORE;
    cfg.task_priority = MUSE_UI_PRIORITY;
    cfg.task_stack_size = 32 * 1024;
    /* LVGL draws straight into the panel's two frame buffers (in PSRAM) and
     * the DPI scans whichever isn't being drawn: no copies, no tearing. */
    const esp_lv_adapter_tear_avoid_mode_t mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT;
    const uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(mode, ESP_LV_ADAPTER_ROTATE_0);
    esp_lcd_panel_handle_t panel;
    if (esp_lv_adapter_init(&cfg) != ESP_OK || backlight_init() != ESP_OK || lcd_new(&panel, num_fbs) != ESP_OK) {
        return NULL;
    }
    esp_lv_adapter_display_config_t dc = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
        panel, NULL, LCD_W, LCD_H, ESP_LV_ADAPTER_ROTATE_0);
    dc.tear_avoid_mode = mode;
    lv_display_t *disp = esp_lv_adapter_register_display(&dc);
    if (!disp) {
        return NULL;
    }
    *touch = touch_start(disp);
    return esp_lv_adapter_start() == ESP_OK ? disp : NULL;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

i2c_master_bus_handle_t aidol_codec_bus(void)
{
    return s_i2c;
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
#if CONFIG_MUSE_216_AEC_FRONTEND
    if (s3_216_afe_init(spk) == ESP_OK) {
        *mic = NULL;
        return ESP_OK;
    }
    ESP_LOGW(TAG, "MIC3 AEC unavailable, falling back to half duplex");
#endif
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_DIN,
        },
    };
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_ctrl_if_t *dac_ctrl = NULL, *adc_ctrl = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_if_t *dac = NULL, *adc = NULL;
    bool tx_on = false, rx_on = false;
    *spk = NULL;
    *mic = NULL;
    esp_err_t ret = ESP_OK;   /* the ESP_GOTO_ON_* macros set it */
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), fail, TAG, "i2s tx");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), fail, TAG, "i2s rx");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(tx), fail, TAG, "i2s tx on");
    tx_on = true;
    ESP_GOTO_ON_ERROR(i2s_channel_enable(rx), fail, TAG, "i2s rx on");
    rx_on = true;

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = I2C_NUM_1, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    audio_codec_i2c_cfg_t adc_i2c = { .port = I2C_NUM_1, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    gpio_if = audio_codec_new_gpio();
    /* ESP_FAIL, not ESP_ERR_NO_MEM: muse_audio takes that as DMA buffers to
     * retry later, which it can't without the codecs. */
    ESP_GOTO_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_FAIL, fail, TAG, "codec interfaces");

    es8311_codec_cfg_t dac_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_EN,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    dac = es8311_codec_new(&dac_cfg);
    ESP_GOTO_ON_FALSE(dac, ESP_FAIL, fail, TAG, "ES8311 not responding");
    es7210_codec_cfg_t adc_cfg = {
        .ctrl_if = adc_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    adc = es7210_codec_new(&adc_cfg);
    ESP_GOTO_ON_FALSE(adc, ESP_FAIL, fail, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    ESP_GOTO_ON_FALSE(*spk && *mic, ESP_FAIL, fail, TAG, "codec devices");
    return ESP_OK;

fail:
    /* Everything above, in reverse: no handles and no I2S channels left. */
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
    i2s_del_channel(rx);
    i2s_del_channel(tx);
    return ret;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_talk);
}

static TimerHandle_t s_buzz_timer;

/* On the timer task: the motor off, no blocking. */
static void buzz_off(TimerHandle_t t)
{
    (void)t;
    gpio_set_level(MOTOR_GPIO, 0);
}

static void buzz(int ms, int pct)
{
    (void)pct;   /* the transistor switch is on/off; strength isn't wired */
    if (ms <= 0) {
        /* Off at once (the haptics core's off steps; muse_board.h). */
        if (s_buzz_timer) {
            xTimerStop(s_buzz_timer, 0);
        }
        gpio_set_level(MOTOR_GPIO, 0);
        return;
    }
    if (!s_buzz_timer) {
        s_buzz_timer = xTimerCreate("motor", 1, pdFALSE, NULL, buzz_off);
        if (!s_buzz_timer) {
            return;
        }
    }
    if (ms > 500) {
        ms = 500;   /* a buzz, never a stuck motor */
    }
    gpio_set_level(MOTOR_GPIO, 1);
    if (xTimerChangePeriod(s_buzz_timer, pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1, 0) != pdPASS) {
        gpio_set_level(MOTOR_GPIO, 0);   /* no timer to turn it off: off now */
    }
}

static esp_err_t sleep_board(void)
{
    set_brightness(0);
    gpio_set_level(PA_EN, 0);
    gpio_set_level(MOTOR_GPIO, 0);
    return aidol_power_off();
}

static const muse_board_t s_board = {
    .name = "AIDOL ESP32-P4",
    .width = LCD_W,
    .height = LCD_H,
    .round = true,
    .touch = true,
    .touch_talk = true,         /* the screen's microphone, beside BOOT */
    .diagonal_in = 1.8f,
    .talk_button = "BOOT",
    .talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -16, -8 },
    .frame_ms = 40,
    .init = init,
    .safe_key = safe_key,
    .safe_display_off = safe_display_off,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .audio_init = audio_init,
#if CONFIG_MUSE_216_AEC_FRONTEND
    .mic_read = s3_216_afe_mic_read,
    .echo_cancelled = s3_216_afe_echo_cancelled,
    .i2s_dma_desc = S3_216_AFE_DMA_DESC,
    .i2s_dma_frames = S3_216_AFE_DMA_FRAMES,
#endif
    .mic_slot = 0,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .buzz = buzz,
    .read_power = aidol_power_read,
    .power_off = sleep_board,
    .battery_shutdown_mv = AIDOL_POWER_LOW_MV,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
