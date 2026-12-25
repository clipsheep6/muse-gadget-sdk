/* Copyright (c) Meta Platforms, Inc. and affiliates.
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

/* Host stand-in for esp_log.h: logs go to stderr, tags stay used. */
#pragma once

#include <stdarg.h>
#include <stdio.h>

static inline void muse_test_log(const char *tag, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s: ", tag);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

#define ESP_LOGI(tag, ...) muse_test_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) muse_test_log(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) muse_test_log(tag, __VA_ARGS__)