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

/* Host checks for the L2 reference-delay calibration DSP (muse_aec_cal.c):
 * a synthetic delayed echo must be recovered by cross-correlation, mapped to
 * REF_DELAY_CHUNKS, and the ERLE figure must reflect attenuation. */

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "muse_aec_cal.h"

#define N 4000

static uint32_t rng = 12345;
static int16_t noise(void)
{
    rng = rng * 1103515245u + 12345u;
    return (int16_t)((int32_t)(rng >> 16) % 8000 - 4000);
}

int main(void)
{
    static int16_t ref[N], mic[N], residual[N];

    /* A broadband reference and its echo delayed by 160 samples (10 ms). */
    const int lag = 160;
    for (int i = 0; i < N; i++) {
        ref[i] = noise();
    }
    for (int i = 0; i < N; i++) {
        mic[i] = i >= lag ? ref[i - lag] : (int16_t)(noise() / 8);
    }
    float peak = 0;
    int got = muse_aec_cal_delay(mic, ref, N, 1000, &peak);
    assert(got >= lag - 2 && got <= lag + 2);
    assert(peak > 0.8f);

    /* 10 ms -> 1 chunk; 50 ms (800 samples) -> 3 chunks; negative -> default 2. */
    assert(muse_aec_cal_chunks(160) == 1);
    assert(muse_aec_cal_chunks(800) == 3);
    assert(muse_aec_cal_chunks(-1) == 2);
    assert(muse_aec_cal_chunks(100000) == 10);   /* clamped to the Kconfig max */

    /* ERLE: a residual at 1/4 the echo amplitude is ~12 dB of reduction. */
    for (int i = 0; i < N; i++) {
        residual[i] = (int16_t)(mic[i] / 4);
    }
    float erle = muse_aec_cal_erle(mic, residual, N);
    assert(erle > 10.0f && erle < 14.0f);

    /* Silence: no delay, no ERLE. */
    memset(mic, 0, sizeof(mic));
    assert(muse_aec_cal_delay(mic, ref, N, 1000, &peak) == -1);
    assert(muse_aec_cal_erle(mic, residual, N) == 0.0f);

    return 0;
}