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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_codec_dev.h"
#include "esp_err.h"

/* The front-end's I2S DMA geometry: 6 x 128 frames = 48 ms at 16 kHz, ~10 KiB
 * internal (RX TDM 4-slot + TX stereo). The board declares these as
 * muse_board_t.i2s_dma_desc / i2s_dma_frames so muse_audio's DMA budget
 * matches the channels s3_216_afe_init makes (muse_audio_dma.h). */
#define S3_216_AFE_DMA_DESC   6
#define S3_216_AFE_DMA_FRAMES 128

/*
 * 216 board-side L1 AEC front-end (P1-T15, SPEC §3.2/§4.3/§4.4).
 *
 * ES7210 TDM four slots (order MIC1, MIC3, MIC2, MIC4 — 待标定, bench-confirm):
 * slot 0 = MIC1 main mic, slot 1 = MIC3 playback echo reference (the ES8311
 * amp's pre-PA output through the attenuator network). A lean esp-sr FD AFE
 * (1 mic + 1 ref, "MR", AFE_MODE_LOW_COST, PSRAM buffers) cancels the echo;
 * its mono output is what muse_board_t.mic_read returns. echo_cancelled
 * reports true once the AFE is up, so the shared voice loop opens full duplex.
 *
 * audio_init returns the speaker codec only (mic codec NULL); the ES7210 and
 * the AFE live here. mic_init/mic_power stay NULL (muse_board.h:219-231).
 *
 * Gains and slot order are calibration placeholders (待标定, §11.3): the
 * AIDOL vendor record (echo-ref 27 dB, main mic idle 30 dB / conversing 9 dB,
 * re-set after every open) is a starting reference, not a 216 measurement.
 */

/* Sets up I2S (TX std stereo to the ES8311, RX TDM four slots from the
 * ES7210), the speaker codec (*spk, returned to muse_audio), the ES7210 mic
 * codec (owned here) and the FD AFE. ESP_FAIL leaves the caller on the
 * half-duplex fallback. */
esp_err_t s3_216_afe_init(esp_codec_dev_handle_t *spk);

/* muse_board_t.mic_read: echo-cancelled mono at MUSE_AUDIO_RATE. */
esp_err_t s3_216_afe_mic_read(int16_t *mono, size_t frames);

/* muse_board_t.echo_cancelled: true once the AFE is running. */
bool s3_216_afe_echo_cancelled(void);

/* True once s3_216_afe_init succeeded (the front-end owns the mic path). */
bool s3_216_afe_active(void);

/* Calibration (待标定): main-mic PGA gain and MIC3 echo-ref gain, dB. The
 * ES7210 driver resets all channels to 0 dB on every open, so re-apply after
 * each open. ref_db uses the physical MIC numbering (MIC3 = bit 2), main_db
 * the TDM slot (slot 0). */
void s3_216_afe_set_gain(int main_db, int ref_db);

/* Bench (aec_cal): read the raw main-mic (slot 0) and echo-ref (slot 1)
 * channels, frames each, without the AFE. ESP_FAIL if the front-end is down. */
esp_err_t s3_216_afe_read_raw(int16_t *mic, int16_t *ref, size_t frames);