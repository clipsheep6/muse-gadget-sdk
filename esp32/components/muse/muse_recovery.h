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

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Error recovery prompts (P1-T12, PRD FR-09/10/11, SPEC §8.8/§9.3):
 * an error gets an understandable prompt and a recovery path, not one
 * line plus a silent auto-retry.
 *
 *  - FR-09: the feedback engine's panel fault (a needed flash-frame the
 *    panel can't show) is prompted here, with a rate-limited retry and a
 *    restart/service path when it persists.
 *  - FR-10: update failures prompt with a retry entry (the Muse app);
 *    a low battery defers the update with a prompt; a boot that finds the
 *    last update rolled back says so. The rollback itself is the
 *    bootloader's (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE, app.c's health
 *    check); this module only tells the user.
 *  - FR-11: provisioning failures are classified (password / timeout /
 *    not found / security type / pairing / storage) with distinct prompts
 *    and the retry path. A network that joined but can't reach Muse gets
 *    an internet probe (generate_204, 提议待标定): a captive portal is
 *    named as such, the device MAC is shown for whitelisting, and a
 *    joined Wi-Fi is never reported as success on its own.
 *
 * Seams: muse_recovery_service() runs on the voice task's idle pass (the
 * probe needs a task that may block on HTTP); provision_fail() is called
 * by setup's failure funnel (main/app.c); ota_result()/update_allowed()
 * by main/ota.c; update_boot_check() by muse_glue.c with ota.h's record
 * check. Prompts go through muse_feedback (T5) and the state caption.
 * Every entry point is safe with the feature compiled out
 * (CONFIG_MUSE_RECOVERY=n): the inline stubs do nothing.
 */

#if CONFIG_MUSE_RECOVERY

/* Once at startup (muse_glue.c, after muse_feedback_init). */
void muse_recovery_init(void);

/* Voice task idle pass: the panel-fault prompt/retry and a pending
 * internet probe. Cheap when nothing is pending. */
void muse_recovery_service(void);

/* Setup's failure funnel (main/app.c setup_fail_for_session): stage is
 * "wifi"/"pairing"/"vm"/"storage", reason the phone-facing word
 * (wifi_mgr_last_join_failure()'s, or "muse_unreachable"). Classifies and
 * prompts; a portal-suspect reason queues the probe for service(). */
void muse_recovery_provision_fail(const char *stage, const char *status, const char *reason);

/* An OTA outcome (main/ota.c emit()). result mirrors ota_result_t:
 * 0 applied, 1 skipped, 2 failed, 3 unsupported, 4 refused, 5 restarting.
 * FAILED prompts with the retry entry; APPLIED says the restart verifies. */
void muse_recovery_ota_result(int result, const char *detail);

/* The low-battery update gate (FR-10, main/ota.c entry): false defers the
 * update with a prompt. Threshold is the battery policy's 15 % warning
 * level (提议, 待标定). */
bool muse_recovery_update_allowed(void);

/* Startup (muse_glue.c): rolled_back = the last update's record names a
 * different image than the running one (ota_verify_recorded_elsewhere())
 * — the new firmware never ran, the old one is back. Prompts once. */
void muse_recovery_update_boot_check(bool rolled_back);

#else   /* !CONFIG_MUSE_RECOVERY */

static inline void muse_recovery_init(void) {}
static inline void muse_recovery_service(void) {}
static inline void muse_recovery_provision_fail(const char *stage, const char *status, const char *reason)
{
    (void)stage; (void)status; (void)reason;
}
static inline void muse_recovery_ota_result(int result, const char *detail) { (void)result; (void)detail; }
static inline bool muse_recovery_update_allowed(void) { return true; }
static inline void muse_recovery_update_boot_check(bool rolled_back) { (void)rolled_back; }

#endif

#ifdef __cplusplus
}
#endif