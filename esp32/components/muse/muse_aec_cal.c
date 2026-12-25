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

#include "muse_aec_cal.h"

#include <math.h>

#include "muse_audio.h"

/* Bound the one-shot calibration cost: analyse at most this many samples
 * (0.5 s at 16 kHz) and search lags up to 200 ms. 待标定: widen if the bench
 * shows a longer echo path. */
#define CAL_MAX_SAMPLES 8000
#define CAL_MAX_LAG     3200

_Static_assert(MUSE_AUDIO_RATE == 16000, "calibration assumes 16 kHz");
_Static_assert(MUSE_AUDIO_CHUNK * 1000 == MUSE_AUDIO_RATE * 20,
               "REF_DELAY_CHUNKS is calibrated in 20 ms chunks");

int muse_aec_cal_delay(const int16_t *mic, const int16_t *ref, size_t n,
                       int max_lag, float *peak)
{
    if (peak) {
        *peak = 0.0f;
    }
    if (!mic || !ref || n < 64) {
        return -1;
    }
    if (n > CAL_MAX_SAMPLES) {
        n = CAL_MAX_SAMPLES;
    }
    if (max_lag <= 0 || max_lag > CAL_MAX_LAG) {
        max_lag = CAL_MAX_LAG;
    }
    if ((size_t)max_lag >= n) {
        max_lag = (int)n - 1;
    }

    /* Drop DC so an offset does not dominate the correlation. */
    double sm = 0, sr = 0;
    for (size_t i = 0; i < n; i++) {
        sm += mic[i];
        sr += ref[i];
    }
    const float dm = (float)(sm / (double)n), dr = (float)(sr / (double)n);

    /* Reference energy over the analysis window (lag-independent part). */
    double eref = 0;
    for (size_t i = 0; i < n; i++) {
        double x = (double)ref[i] - dr;
        eref += x * x;
    }
    if (eref < 1.0) {
        return -1;   /* silent reference: nothing to correlate */
    }

    /* Mic energy of the lag-0 window; each next lag drops one leading sample,
     * so emic updates in O(1) instead of a second O(n) pass per lag. */
    double emic = 0;
    for (size_t i = 0; i < n; i++) {
        double x = (double)mic[i] - dm;
        emic += x * x;
    }

    int best_lag = -1;
    float best = 0.0f;
    for (int lag = 0; lag <= max_lag; lag++) {
        const size_t m = n - (size_t)lag;
        /* float cross: the S3 FPU is single-precision, so a double accumulator
         * here is software-emulated and this O(n*lag) loop stalls the voice
         * task for tens of seconds (device-measured 2026-12-21). Normalization
         * below stays double for precision. */
        float cross = 0;
        for (size_t i = 0; i < m; i++) {
            float a = (float)mic[i + lag] - dm;
            float b = (float)ref[i] - dr;
            cross += a * b;
        }
        if (emic >= 1.0) {
            float corr = (float)(cross / sqrt(emic * eref));
            if (corr > best) {
                best = corr;
                best_lag = lag;
            }
        }
        double leave = (double)mic[lag] - dm;
        emic -= leave * leave;
    }
    if (best_lag < 0 || best < 0.2f) {
        return -1;   /* no clear echo peak */
    }
    if (peak) {
        *peak = best;
    }
    return best_lag;
}

int muse_aec_cal_chunks(int lag_samples)
{
    if (lag_samples < 0) {
        return 2;   /* the Kconfig default, until measured */
    }
    /* 20 ms per chunk: lag_ms / 20, rounded to nearest. */
    int chunks = (lag_samples * 1000 / MUSE_AUDIO_RATE + 10) / 20;
    if (chunks < 1) {
        chunks = 1;
    }
    if (chunks > 10) {
        chunks = 10;
    }
    return chunks;
}

float muse_aec_cal_erle(const int16_t *echo, const int16_t *residual, size_t n)
{
    if (!echo || !residual || !n) {
        return 0.0f;
    }
    double pe = 0, pr = 0;
    for (size_t i = 0; i < n; i++) {
        pe += (double)echo[i] * echo[i];
        pr += (double)residual[i] * residual[i];
    }
    if (pe < 1.0 || pr < 1.0) {
        return 0.0f;
    }
    return (float)(10.0 * log10(pe / pr));
}