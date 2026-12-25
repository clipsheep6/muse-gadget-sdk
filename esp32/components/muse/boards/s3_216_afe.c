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

/*
 * ES7210 TDM hardware reference and direct full-duplex echo cancellation.
 * Routing and I2S TDM config follow the public 78/xiaozhi-esp32 BoxAudioCodec
 * (MIT; see esp32/devices/licenses/xiaozhi-esp32.txt): one I2S port, TX
 * standard stereo to the ES8311, RX TDM four slots from the ES7210; slot 0 =
 * MIC1 main mic, slot 1 = MIC3 echo reference. Gain values and the slot order
 * are calibration placeholders — bench-confirm on the device.
 */

#include "s3_216_afe.h"

#include <string.h>

#if CONFIG_MUSE_BOARD_AIDOL_P4
#include "aidol_audio.h"
#define BSP_I2S_MCLK I2S_MCLK
#define BSP_I2S_SCLK I2S_BCLK
#define BSP_I2S_LCLK I2S_WS
#define BSP_I2S_DOUT I2S_DOUT
#define BSP_I2S_DSIN I2S_DIN
#define CODEC_PORT I2C_NUM_1
#define CODEC_BUS() aidol_codec_bus()
#else
#include "bsp/esp-bsp.h"
#define CODEC_PORT I2C_NUM_0
#define CODEC_BUS() bsp_i2c_get_handle()
#endif
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_codec_dev_types.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "es7210_adc.h"
#include "es8311_codec.h"
#include "freertos/FreeRTOS.h"

#include "esp_aec.h"

#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_mem.h"

static const char *TAG = "s3_216_afe";

/* TDM slot order MIC1, MIC3, MIC2, MIC4 (待标定: AIDOL same chip, same order,
 * to be confirmed on the 216 bench). Slot 0 main mic, slot 1 echo reference. */
#define AFE_MAIN_SLOT 0
#define AFE_REF_SLOT  1

/* Calibration placeholders (待标定, §11.3). AIDOL vendor start: echo-ref
 * 27 dB (MIC3, physical bit 2), main mic idle 30 dB / conversing 9 dB. The
 * ES7210 driver resets every channel to 0 dB on each open: re-apply after. */
#define AFE_MAIN_GAIN_DB 30   /* 待标定: idle capture gain */
#define AFE_REF_GAIN_DB  27   /* 待标定: MIC3 echo-ref gain (AIDOL start) */
#define AFE_REF_MIC_BIT  2    /* set_in_channel_gain uses physical MIC numbering */

static esp_codec_dev_handle_t s_spk;
static esp_codec_dev_handle_t s_mic;     /* ES7210, owned here (NULL to muse_audio) */
static i2s_chan_handle_t s_tx, s_rx;
static aec_handle_t *s_afe;
static bool s_active;
static int16_t *s_raw, *s_main, *s_ref, *s_out;
static size_t s_chunk, s_pos;

/* Re-apply the capture gains: the ES7210 driver zeroes them on every open.
 * main_db by TDM slot (slot 0), ref_db by physical MIC number (MIC3 = bit 2). */
static void apply_gain(int main_db, int ref_db)
{
    if (!s_mic) {
        return;
    }
    esp_codec_dev_set_in_channel_gain(s_mic, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(AFE_MAIN_SLOT), (float)main_db);
    esp_codec_dev_set_in_channel_gain(s_mic, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(AFE_REF_MIC_BIT), (float)ref_db);
}

void s3_216_afe_set_gain(int main_db, int ref_db)
{
    apply_gain(main_db, ref_db);
}

/* Whether the DMA buffers a step takes fit in internal memory
 * (muse_audio_dma.h, the precheck muse_audio.c's codec open uses). On
 * ESP_ERR_NO_MEM esp_codec_dev_open enables the I2S channel anyway and it
 * faults (the 216 reboot loop, device-measured 2026-12-21), so refuse first. */
static bool dma_fits(const muse_audio_dma_t *b)
{
    const size_t free = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (muse_audio_dma_fits(b, free, largest)) {
        return true;
    }
    ESP_LOGE(TAG, "audio unavailable: %u B DMA needed (%u B buffers), %u B free, largest %u B",
             (unsigned)b->need, (unsigned)b->buf, (unsigned)free, (unsigned)largest);
    return false;
}

static esp_err_t open_mic(void)
{
    /* The open reconfigs the RX TDM slot and, through esp_codec_dev's duplex
     * pairing, the paired TX channel too (wider slots): budget both channels
     * at the TDM frame width, pessimistic (muse_audio_dma.h). */
    const muse_audio_dma_t b = muse_audio_dma_budget(S3_216_AFE_DMA_DESC, S3_216_AFE_DMA_FRAMES, 4 * sizeof(int16_t), 2);
    ESP_RETURN_ON_FALSE(dma_fits(&b), ESP_ERR_NO_MEM, TAG, "mic DMA budget");
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 4,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(AFE_MAIN_SLOT) |
                        ESP_CODEC_DEV_MAKE_CHANNEL_MASK(AFE_REF_SLOT),
        .sample_rate = MUSE_AUDIO_RATE,
        .mclk_multiple = 0,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_mic, &fs) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "open ES7210");
    apply_gain(AFE_MAIN_GAIN_DB, AFE_REF_GAIN_DB);
    return ESP_OK;
}

esp_err_t s3_216_afe_init(esp_codec_dev_handle_t *spk)
{
    *spk = NULL;
    ESP_RETURN_ON_FALSE(s_afe == NULL, ESP_ERR_INVALID_STATE, TAG, "already up");

    ESP_LOGI(TAG, "init: DMA free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));

    /* Interfaces stay in function scope so the fail: unwind can free them;
     * esp_codec_dev_delete frees the device only, not its interfaces. */
    const audio_codec_data_if_t *spk_data = NULL, *mic_data = NULL;
    const audio_codec_ctrl_if_t *spk_ctrl = NULL, *mic_ctrl = NULL;
    const audio_codec_gpio_if_t *spk_gpio = NULL;
    const audio_codec_if_t *spk_codec = NULL, *mic_codec = NULL;
    esp_err_t ret;

    /* The channels' DMA buffers, refused here rather than faulting in the
     * codec open: RX TDM 4-slot frames are twice the TX stereo ones, so
     * budget each direction and sum (muse_audio_dma.h). After the NULL
     * declarations above so the fail: unwind sees them. */
    const muse_audio_dma_t tx = muse_audio_dma_budget(S3_216_AFE_DMA_DESC, S3_216_AFE_DMA_FRAMES, 2 * sizeof(int16_t), 1);
    const muse_audio_dma_t rx = muse_audio_dma_budget(S3_216_AFE_DMA_DESC, S3_216_AFE_DMA_FRAMES, 4 * sizeof(int16_t), 1);
    const muse_audio_dma_t chan = { .buf = rx.buf, .need = tx.need + rx.need };   /* rx.buf > tx.buf */
    ESP_GOTO_ON_FALSE(dma_fits(&chan), ESP_ERR_NO_MEM, fail, TAG, "i2s DMA budget");

    /* One I2S port, full duplex: TX standard stereo (ES8311), RX TDM four
     * slots (ES7210). Pins from the BSP (MCLK 42, BCLK 9, WS 45, DOUT 8,
     * DIN 10). 待标定: the TDM clock divider on the device. */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* 6 x 128 (~10 KiB: RX TDM 4-slot ~6.5 KiB + TX stereo ~3.5 KiB), 48 ms of
     * buffering at 16 kHz — ample for muse_audio's 20 ms reads. Restored from
     * the temporary 4x128 once CONFIG_MUSE_STACKS_IN_PSRAM freed ~34 KiB of
     * internal task stacks (2026-12-21); the dma_fits guard above refuses a
     * short heap instead of faulting. FD AFE buffers stay PSRAM (MORE_PSRAM). */
    chan_cfg.dma_desc_num = S3_216_AFE_DMA_DESC;
    chan_cfg.dma_frame_num = S3_216_AFE_DMA_FRAMES;
    ESP_GOTO_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, &s_rx), fail, TAG, "i2s chan");

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    const i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = MUSE_AUDIO_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3,
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM,
        },
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = I2S_GPIO_UNUSED,
            .din = BSP_I2S_DSIN,
        },
    };
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), fail, TAG, "i2s tx std");
    ESP_GOTO_ON_ERROR(i2s_channel_init_tdm_mode(s_rx, &tdm_cfg), fail, TAG, "i2s rx tdm");
    ESP_LOGI(TAG, "i2s inited: DMA free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    ESP_GOTO_ON_ERROR(i2s_channel_enable(s_tx), fail, TAG, "i2s tx on");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(s_rx), fail, TAG, "i2s rx on");

    /* Speaker: ES8311 DAC, MCLK-fed. pa_pin = GPIO_NUM_NC: the driver must not
     * drive the PA on open/close — its enable would pass the DAC's post-open DC
     * transient straight to the speaker (the power-on pop). The board's
     * audio_power hook owns the amp, timed by muse_audio's anti-pop sequence.
     * Returned to muse_audio, which opens it at 16 kHz stereo. */
    spk_data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = I2S_NUM_0, .rx_handle = NULL, .tx_handle = s_tx });
    ESP_GOTO_ON_FALSE(spk_data, ESP_ERR_NO_MEM, fail, TAG, "spk data if");
    spk_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = CODEC_PORT, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = CODEC_BUS() });
    spk_gpio = audio_codec_new_gpio();
    ESP_GOTO_ON_FALSE(spk_ctrl && spk_gpio, ESP_ERR_NO_MEM, fail, TAG, "spk ctrl");
    spk_codec = es8311_codec_new(&(es8311_codec_cfg_t){
        .ctrl_if = spk_ctrl,
        .gpio_if = spk_gpio,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_NC,
        .use_mclk = true,
    });
    ESP_GOTO_ON_FALSE(spk_codec, ESP_FAIL, fail, TAG, "ES8311 not responding");
    s_spk = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = spk_codec, .data_if = spk_data });
    ESP_GOTO_ON_FALSE(s_spk, ESP_FAIL, fail, TAG, "spk dev");

    /* Mic: ES7210, all four mics selected for TDM; owned here, never returned
     * to muse_audio (mic_read carries the AFE output instead). */
    mic_data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = I2S_NUM_0, .rx_handle = s_rx, .tx_handle = NULL });
    ESP_GOTO_ON_FALSE(mic_data, ESP_ERR_NO_MEM, fail, TAG, "mic data if");
    mic_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = CODEC_PORT, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = CODEC_BUS() });
    ESP_GOTO_ON_FALSE(mic_ctrl, ESP_ERR_NO_MEM, fail, TAG, "mic ctrl");
    mic_codec = es7210_codec_new(&(es7210_codec_cfg_t){
        .ctrl_if = mic_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    });
    ESP_GOTO_ON_FALSE(mic_codec, ESP_FAIL, fail, TAG, "ES7210 not responding");
    s_mic = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = mic_codec, .data_if = mic_data });
    ESP_GOTO_ON_FALSE(s_mic, ESP_FAIL, fail, TAG, "mic dev");
    ESP_GOTO_ON_ERROR(open_mic(), fail, TAG, "open mic");

    /* MIC3 is already synchronous with MIC1. No playback delay queue or model loader. */
    aec_config_t cfg = {
        .mic_num = 1, .ref_num = 1, .out_num = 1, .filter_length = 4,
        .sample_rate = MUSE_AUDIO_RATE, .caps = MUSE_BIG_CAPS,
        .mode = AEC_MODE_FD_LOW_COST, .nlp_level = AEC_NLP_LEVEL_NORMAL,
    };
    s_afe = aec_create_from_config(&cfg);
    ESP_GOTO_ON_FALSE(s_afe, ESP_FAIL, fail, TAG, "aec create");
    s_chunk = aec_get_chunksize(s_afe);
    ESP_GOTO_ON_FALSE(s_chunk && s_chunk <= 1024, ESP_FAIL, fail, TAG, "aec chunk");
    size_t bytes = s_chunk * sizeof(int16_t);
    s_raw = heap_caps_aligned_alloc(16, 2 * bytes, MUSE_BIG_CAPS);
    s_main = heap_caps_aligned_alloc(16, bytes, MUSE_BIG_CAPS);
    s_ref = heap_caps_aligned_alloc(16, bytes, MUSE_BIG_CAPS);
    s_out = heap_caps_aligned_alloc(16, bytes, MUSE_BIG_CAPS);
    ESP_GOTO_ON_FALSE(s_raw && s_main && s_ref && s_out, ESP_ERR_NO_MEM, fail, TAG, "aec buffers");
    s_pos = s_chunk;
    *spk = s_spk;
    s_active = true;
    ESP_LOGI(TAG, "MIC3 AEC ready: MIC1 + MIC3, %u samples", (unsigned)s_chunk);
    return ESP_OK;

fail:
    /* Full unwind: the board falls back to bsp_audio_init on the same I2S0,
     * so a half-claimed channel or leaked TX DMA would abort that path
     * (ESP_ERROR_CHECK on ESP_ERR_NO_MEM -> reboot loop). */
    if (s_mic) {
        esp_codec_dev_delete(s_mic);   /* closes the ES7210 first */
        s_mic = NULL;
    }
    if (s_spk) {
        esp_codec_dev_delete(s_spk);
        s_spk = NULL;
    }
    /* esp_codec_dev_delete frees the device only; the interfaces are ours.
     * Codec first (its close uses ctrl/gpio), then gpio/ctrl/data. */
    audio_codec_delete_codec_if(mic_codec);
    audio_codec_delete_codec_if(spk_codec);
    audio_codec_delete_gpio_if(spk_gpio);
    audio_codec_delete_ctrl_if(mic_ctrl);
    audio_codec_delete_ctrl_if(spk_ctrl);
    audio_codec_delete_data_if(mic_data);
    audio_codec_delete_data_if(spk_data);
    if (s_afe) aec_destroy(s_afe);
    s_afe = NULL;
    free(s_main);
    free(s_ref);
    free(s_raw);
    free(s_out);
    s_main = s_ref = s_raw = s_out = NULL;
    s_active = false;
    if (s_rx) {
        (void)i2s_channel_disable(s_rx);   /* INVALID_STATE if never enabled */
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    if (s_tx) {
        (void)i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    return ret;
}

bool s3_216_afe_active(void)
{
    return s_active;
}

bool s3_216_afe_echo_cancelled(void)
{
    return s_active;
}

/* Fetch one interleaved TDM block, split MIC1/MIC3 and run the canceller.
 * Shared by mic_read and read_raw; leaves s_pos at the block start. */
static esp_err_t cancel_block(void)
{
    if (esp_codec_dev_read(s_mic, s_raw, s_chunk * 2 * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    for (size_t i = 0; i < s_chunk; ++i) {
        s_main[i] = s_raw[2 * i + AFE_MAIN_SLOT];
        s_ref[i] = s_raw[2 * i + AFE_REF_SLOT];
    }
    aec_process(s_afe, s_main, s_ref, s_out);
    s_pos = 0;
    return ESP_OK;
}

/* Retain the tail of each AEC block across Muse's 20 ms reads. */
esp_err_t s3_216_afe_mic_read(int16_t *mono, size_t frames)
{
    ESP_RETURN_ON_FALSE(s_active && mono, ESP_ERR_INVALID_STATE, TAG, "aec down");
    while (frames) {
        if (s_pos == s_chunk) {
            ESP_RETURN_ON_ERROR(cancel_block(), TAG, "aec block");
        }
        size_t n = frames < s_chunk - s_pos ? frames : s_chunk - s_pos;
        memcpy(mono, s_out + s_pos, n * sizeof(*mono));
        s_pos += n;
        mono += n;
        frames -= n;
    }
    return ESP_OK;
}

esp_err_t s3_216_afe_read_raw(int16_t *mic, int16_t *ref, size_t frames)
{
    ESP_RETURN_ON_FALSE(s_active && mic && ref, ESP_ERR_INVALID_STATE, TAG, "afe down");
    s_pos = s_chunk;  /* Discard the partial block: calibration starts fresh. */
    while (frames) {
        ESP_RETURN_ON_ERROR(cancel_block(), TAG, "raw block");
        size_t n = frames < s_chunk ? frames : s_chunk;
        memcpy(mic, s_main, n * sizeof(int16_t));
        memcpy(ref, s_ref, n * sizeof(int16_t));
        mic += n;
        ref += n;
        frames -= n;
        s_pos += n;   /* mic_read resumes inside the last block, not past it */
    }
    return ESP_OK;
}