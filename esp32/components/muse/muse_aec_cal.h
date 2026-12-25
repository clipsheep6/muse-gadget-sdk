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

#include <stddef.h>
#include <stdint.h>

/*
 * L2 software-AEC reference-delay calibration (P1-T16, SPEC §3.2/§11.3).
 * Pure DSP, host-testable: the harness plays a known signal, records the mic,
 * and these helpers turn the pair into a REF_DELAY_CHUNKS suggestion and an
 * echo-reduction figure. No audio I/O here (the harness drives that).
 */

/* Best non-negative lag (in 16 kHz samples) of the echo in `mic` behind the
 * played `ref`, by normalized cross-correlation over lags 0..max_lag.
 * *peak (may be NULL) receives the normalized correlation at that lag
 * (-1..1); a clear echo peaks near 1. Returns -1 when no lag correlates
 * (silence, or no echo). n is the samples in each of mic/ref. */
int muse_aec_cal_delay(const int16_t *mic, const int16_t *ref, size_t n,
                       int max_lag, float *peak);

/* Suggested CONFIG_MUSE_VOICE_AEC_REF_DELAY_CHUNKS for a measured lag:
 * 20 ms steps (MUSE_AUDIO_CHUNK at 16 kHz), rounded, clamped to 1..10
 * (the Kconfig range). lag_samples < 0 returns the default 2. */
int muse_aec_cal_chunks(int lag_samples);

/* Echo return loss enhancement, dB: 10*log10(power(echo)/power(residual))
 * over n samples. `echo` is the mic before cancellation, `residual` after.
 * Returns 0 when either is silent (no measurement). A positive figure means
 * the canceller removed echo energy. */
float muse_aec_cal_erle(const int16_t *echo, const int16_t *residual, size_t n);