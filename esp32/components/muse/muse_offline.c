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
 * Offline voice-note queue with flash persistence (P1-T12). See
 * muse_offline.h. The descriptor index is the queue's truth: a note sends
 * only while its descriptor is PENDING and the sender holds the claim.
 * File I/O runs outside the index lock (a flash write must not hold up a
 * revoke); a write whose descriptor was revoked meanwhile is unlinked.
 */

#include "muse_offline.h"

#if CONFIG_MUSE_OFFLINE_QUEUE

#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "muse_feedback.h"
#include "muse_resend.h"
#include "muse_settings_product.h"
#include "muse_state.h"

#if CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR
#include "muse_avatar.h"   /* the shared "files" mount owner */
#else
#include "esp_littlefs.h"
#include "esp_partition.h"
#endif

static const char *TAG = "muse_offline";

#define OFF_DIR "/files/offline"
#define NOTE_MAGIC 0x4D554F46u   /* "MUOF" */
#define NOTE_VERSION 1u
/* Live notes (s_held) plus restored ones, each bounded by the quota. */
#define DESC_MAX (2 * CONFIG_MUSE_RESEND_NOTES_MAX)
#define QUOTA_BYTES ((size_t)CONFIG_MUSE_OFFLINE_QUOTA_BYTES)
/* Free space a write leaves beyond its own bytes (FS metadata, the other
 * shares' headroom). SPEC §8.5 safety share is 174.75 KiB; 提议, 待实测. */
#define FS_MARGIN_BYTES (16u * 1024u)
/* A wall clock before this (2026-01-01 UTC) is not valid: no expiry on it. */
#define CLOCK_VALID_MIN 1767225600LL
/* The baseline kept-note Wi-Fi window (muse_voice.c HELD_KEEP_US). */
#define RESTORED_KEEP_US (30LL * 60 * 1000000)
#define EXPIRE_PERIOD_US (3600LL * 1000000)
#define NAME_CAP 48

/* On-flash header, little-endian host order (the only writer is this chip). */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t frames;
    uint32_t crc;        /* CRC32-LE of the PCM bytes */
    int64_t epoch_s;     /* 0: the clock was not valid at enqueue */
    int32_t tries;
    uint32_t reserved;
} note_head_t;
_Static_assert(sizeof(note_head_t) == 32, "note header is 32 bytes");

typedef struct {
    uint32_t id;         /* 0: empty slot */
    size_t frames;
    int64_t epoch_s;
    int64_t at_us;       /* monotonic: enqueue, or the restore for a restored note */
    int tries;
    bool sending;
    bool ram_only;
    bool restored;
} desc_t;

static desc_t s_desc[DESC_MAX];
static uint32_t s_next_id = 1;
static SemaphoreHandle_t s_mux;
static bool s_mounted;
static int64_t s_restored_next_us;
static bool s_restored_was_ready;
static int64_t s_next_expire_us;

static void lock(void) { xSemaphoreTake(s_mux, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mux); }

static desc_t *desc_find(uint32_t id)
{
    if (!id) {
        return NULL;
    }
    for (int i = 0; i < DESC_MAX; i++) {
        if (s_desc[i].id == id) {
            return &s_desc[i];
        }
    }
    return NULL;
}

static void note_path(char *out, size_t cap, uint32_t id, bool tmp)
{
    snprintf(out, cap, OFF_DIR "/n%08" PRIx32 "%s", id, tmp ? ".tmp" : ".note");
}

/* The shared avatar mount owner when it is compiled in; otherwise this
 * module owns the mount, with the same safety rule (avatar_files.c): never
 * format existing data after a failed mount — a blank partition only. */
static bool files_mount(void)
{
#if CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR
    return muse_avatar_files_mount();
#else
    if (esp_littlefs_mounted("files")) {
        return true;
    }
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                   ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, "files");
    if (!p) {
        return false;   /* an old OTA table may have no files partition */
    }
    const esp_vfs_littlefs_conf_t conf = {.base_path = "/files", .partition_label = "files",
                                          .format_if_mount_failed = false};
    if (esp_vfs_littlefs_register(&conf) == ESP_OK) {
        return true;
    }
    static uint32_t block[128];
    bool blank = true;
    for (size_t off = 0; blank && off < p->size; off += sizeof(block)) {
        size_t n = p->size - off;
        if (n > sizeof(block)) {
            n = sizeof(block);
        }
        if (esp_partition_read(p, off, block, n) != ESP_OK) {
            blank = false;
            break;
        }
        for (size_t i = 0; i < n / sizeof(uint32_t); i++) {
            if (block[i] != UINT32_MAX) {
                blank = false;
                break;
            }
        }
        taskYIELD();
    }
    if (blank && esp_littlefs_format("files") == ESP_OK) {
        return esp_vfs_littlefs_register(&conf) == ESP_OK;
    }
    return false;
#endif
}

static int64_t clock_now(void)
{
    time_t t = time(NULL);
    return (int64_t)t >= CLOCK_VALID_MIN ? (int64_t)t : 0;
}

/* Bytes the persisted notes hold against the quota (header included). */
static size_t quota_used(void)
{
    size_t used = 0;
    for (int i = 0; i < DESC_MAX; i++) {
        if (s_desc[i].id && !s_desc[i].ram_only) {
            used += s_desc[i].frames * sizeof(int16_t) + sizeof(note_head_t);
        }
    }
    return used;
}

static bool fs_room(size_t need)
{
    struct statvfs st;
    if (statvfs("/files", &st) != 0) {
        return false;
    }
    size_t free_bytes = (size_t)st.f_bavail * st.f_frsize;
    return free_bytes >= need + FS_MARGIN_BYTES;
}

/* Writes one note atomically: .tmp, fsync, rename. False leaves no final
 * file; a power cut mid-write leaves a .tmp the next boot sweeps. */
static bool write_note(uint32_t id, const int16_t *pcm, size_t frames, int64_t epoch_s, int tries)
{
    char tmp[NAME_CAP], fin[NAME_CAP];
    note_path(tmp, sizeof(tmp), id, true);
    note_path(fin, sizeof(fin), id, false);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return false;
    }
    note_head_t head = {
        .magic = NOTE_MAGIC,
        .version = NOTE_VERSION,
        .frames = (uint32_t)frames,
        .crc = esp_rom_crc32_le(0, (const uint8_t *)pcm, frames * sizeof(int16_t)),
        .epoch_s = epoch_s,
        .tries = tries,
        .reserved = 0,
    };
    bool ok = fwrite(&head, sizeof(head), 1, f) == 1
              && fwrite(pcm, sizeof(int16_t), frames, f) == frames
              && fflush(f) == 0 && fsync(fileno(f)) == 0;
    fclose(f);
    if (ok) {
        ok = rename(tmp, fin) == 0;
    }
    if (!ok) {
        unlink(tmp);
    }
    return ok;
}

static void unlink_note(uint32_t id)
{
    char path[NAME_CAP];
    note_path(path, sizeof(path), id, false);
    unlink(path);
    note_path(path, sizeof(path), id, true);
    unlink(path);
}

/* Updates a committed note's epoch/tries in place. The PCM and its CRC are
 * untouched, and littlefs commits a file update atomically, so no .tmp pass
 * is needed. Outside the index lock, like every file write here. */
static void update_note_head(uint32_t id, int64_t epoch_s, int tries)
{
    char path[NAME_CAP];
    note_path(path, sizeof(path), id, false);
    FILE *f = fopen(path, "r+b");
    if (!f) {
        return;
    }
    note_head_t head;
    bool ok = fread(&head, sizeof(head), 1, f) == 1
              && head.magic == NOTE_MAGIC && head.version == NOTE_VERSION;
    if (ok) {
        head.epoch_s = epoch_s;
        head.tries = tries;
        ok = fseek(f, 0, SEEK_SET) == 0
             && fwrite(&head, sizeof(head), 1, f) == 1
             && fflush(f) == 0 && fsync(fileno(f)) == 0;
    }
    fclose(f);
}

/* Validates one committed note file into d (restored). False: damaged —
 * the caller unlinks it. Streams the CRC: never a whole note in RAM here. */
static bool read_note_head(const char *path, desc_t *d, uint32_t id)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    note_head_t head;
    bool ok = fread(&head, sizeof(head), 1, f) == 1
              && head.magic == NOTE_MAGIC && head.version == NOTE_VERSION
              && head.frames > 0
              && (size_t)head.frames * sizeof(int16_t) + sizeof(head) <= QUOTA_BYTES;
    if (ok) {
        static uint8_t buf[1024];
        uint32_t crc = 0;
        size_t left = (size_t)head.frames * sizeof(int16_t);
        while (ok && left) {
            size_t n = left < sizeof(buf) ? left : sizeof(buf);
            ok = fread(buf, 1, n, f) == n;
            if (ok) {
                crc = esp_rom_crc32_le(crc, buf, n);
                left -= n;
            }
        }
        ok = ok && crc == head.crc;
    }
    fclose(f);
    if (ok) {
        d->id = id;
        d->frames = head.frames;
        d->epoch_s = head.epoch_s >= CLOCK_VALID_MIN ? head.epoch_s : 0;
        d->at_us = esp_timer_get_time();
        d->tries = head.tries > 0 ? (head.tries > 100 ? 100 : head.tries) : 0;
        d->sending = false;
        d->ram_only = false;
        d->restored = true;
    }
    return ok;
}

/* Boot recovery: sweep half-written temp files, validate committed notes,
 * rebuild the index (descriptors only — the PCM stays on flash). */
static void boot_recover(void)
{
    DIR *dir = opendir(OFF_DIR);
    if (!dir) {
        return;
    }
    int lost = 0;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        const char *name = e->d_name;
        size_t len = strlen(name);
        char path[NAME_CAP];
        if (len > 4 && strcmp(name + len - 4, ".tmp") == 0) {
            snprintf(path, sizeof(path), OFF_DIR "/%s", name);
            unlink(path);   /* a power cut mid-write: never a note */
            continue;
        }
        if (len < 6 || strcmp(name + len - 5, ".note") != 0 || name[0] != 'n') {
            continue;
        }
        uint32_t id = (uint32_t)strtoul(name + 1, NULL, 16);
        if (!id || desc_find(id)) {
            continue;
        }
        desc_t *d = NULL;
        for (int i = 0; i < DESC_MAX; i++) {
            if (!s_desc[i].id) {
                d = &s_desc[i];
                break;
            }
        }
        snprintf(path, sizeof(path), OFF_DIR "/%s", name);
        if (d && read_note_head(path, d, id) && quota_used() <= QUOTA_BYTES) {
            if (id >= s_next_id) {
                s_next_id = id + 1;
            }
        } else {
            if (d) {
                memset(d, 0, sizeof(*d));
            }
            unlink(path);
            lost++;
        }
    }
    closedir(dir);
    if (lost) {
        ESP_LOGW(TAG, "boot recovery: %d damaged waiting note(s) cleaned up", lost);
        muse_state_set_caption_owned("%d saved note(s) were damaged and cleaned up", lost);
    }
    /* Oldest first: ids grow with enqueue order, restored ones keep theirs. */
    for (int i = 1; i < DESC_MAX; i++) {
        desc_t key = s_desc[i];
        int j = i - 1;
        while (j >= 0 && s_desc[j].id > key.id) {
            s_desc[j + 1] = s_desc[j];
            j--;
        }
        s_desc[j + 1] = key;
    }
}

void muse_offline_init(void)
{
    s_mux = xSemaphoreCreateMutex();
    s_mounted = files_mount();
    if (s_mounted) {
        mkdir(OFF_DIR, 0777);   /* EEXIST is fine */
        lock();
        boot_recover();
        int restored = 0;
        for (int i = 0; i < DESC_MAX; i++) {
            restored += s_desc[i].id != 0;
        }
        unlock();
        ESP_LOGI(TAG, "offline queue ready (%d note(s) restored)", restored);
    } else {
        ESP_LOGW(TAG, "no usable files partition: waiting notes are RAM-only, a restart loses them");
    }
    s_next_expire_us = esp_timer_get_time() + EXPIRE_PERIOD_US;
}

muse_offline_save_t muse_offline_persist(const int16_t *pcm, size_t frames, uint32_t *id)
{
    *id = 0;
    if (!frames) {
        return MUSE_OFFLINE_SAVE_ERR;
    }
    lock();
    desc_t *d = NULL;
    for (int i = 0; i < DESC_MAX; i++) {
        if (!s_desc[i].id) {
            d = &s_desc[i];
            break;
        }
    }
    if (!d) {
        unlock();
        return MUSE_OFFLINE_SAVE_ERR;
    }
    uint32_t nid = s_next_id++;
    int64_t epoch = clock_now();
    *d = (desc_t){.id = nid, .frames = frames, .epoch_s = epoch,
                  .at_us = esp_timer_get_time(), .tries = 0,
                  .sending = false, .ram_only = true, .restored = false};
    size_t need = frames * sizeof(int16_t) + sizeof(note_head_t);
    bool quota_ok = quota_used() + need <= QUOTA_BYTES;
    unlock();
    *id = nid;
    if (!s_mounted) {
        s_mounted = files_mount();   /* a mount that failed at boot may work now */
        if (s_mounted) {
            mkdir(OFF_DIR, 0777);
        }
    }
    if (!s_mounted) {
        ESP_LOGW(TAG, "note %" PRIu32 " not saved: no usable files partition", nid);
        return MUSE_OFFLINE_SAVE_NOFS;
    }
    if (!quota_ok || !fs_room(need)) {
        ESP_LOGW(TAG, "note %" PRIu32 " not saved: %s", nid,
                 !quota_ok ? "message quota full" : "filesystem full");
        return MUSE_OFFLINE_SAVE_FULL;
    }
    if (!write_note(nid, pcm, frames, epoch, 0)) {
        ESP_LOGW(TAG, "note %" PRIu32 " not saved: write failed", nid);
        return MUSE_OFFLINE_SAVE_ERR;
    }
    lock();
    d = desc_find(nid);
    if (!d) {   /* revoked while the write ran: the copy must not survive */
        unlock();
        unlink_note(nid);
        return MUSE_OFFLINE_SAVE_ERR;
    }
    d->ram_only = false;
    unlock();
    return MUSE_OFFLINE_SAVE_OK;
}

void muse_offline_remove(uint32_t id)
{
    if (!id) {
        return;
    }
    lock();
    desc_t *d = desc_find(id);
    bool had_file = d && !d->ram_only;
    if (d) {
        memset(d, 0, sizeof(*d));
    }
    unlock();
    if (had_file) {
        unlink_note(id);
    }
}

bool muse_offline_claim(uint32_t id)
{
    if (!id) {
        return true;   /* no descriptor (index was full): nothing gates it */
    }
    lock();
    desc_t *d = desc_find(id);
    bool ok = d && !d->sending;
    if (ok) {
        d->sending = true;
    }
    unlock();
    return ok;
}

void muse_offline_unclaim(uint32_t id)
{
    lock();
    desc_t *d = desc_find(id);
    if (d) {
        d->sending = false;
    }
    unlock();
}

bool muse_offline_gone(uint32_t id)
{
    if (!id) {
        return false;
    }
    lock();
    bool gone = !desc_find(id);
    unlock();
    return gone;
}

bool muse_offline_revoke(uint32_t id)
{
    lock();
    desc_t *d = desc_find(id);
    if (!d || d->sending) {   /* in flight: not promised revoked (SPEC §8.5) */
        unlock();
        return false;
    }
    bool had_file = !d->ram_only;
    memset(d, 0, sizeof(*d));
    unlock();
    if (had_file) {
        unlink_note(id);
    }
    ESP_LOGI(TAG, "note %" PRIu32 " revoked: deleted, will not send", id);
    return true;
}

int muse_offline_list(muse_offline_info_t *out, int cap)
{
    lock();
    int n = 0;
    for (int i = 0; i < DESC_MAX && n < cap; i++) {
        desc_t *d = &s_desc[i];
        if (d->id) {
            out[n++] = (muse_offline_info_t){.id = d->id, .frames = d->frames,
                                             .epoch_s = d->epoch_s, .tries = d->tries,
                                             .sending = d->sending, .ram_only = d->ram_only,
                                             .restored = d->restored};
        }
    }
    unlock();
    return n;
}

void muse_offline_clear(void)
{
    uint32_t files[DESC_MAX];
    int n = 0;
    lock();
    for (int i = 0; i < DESC_MAX; i++) {
        if (s_desc[i].id && !s_desc[i].ram_only) {
            files[n++] = s_desc[i].id;
        }
        memset(&s_desc[i], 0, sizeof(s_desc[i]));
    }
    unlock();
    for (int i = 0; i < n; i++) {
        unlink_note(files[i]);
    }
    if (n) {
        ESP_LOGI(TAG, "owner changed: %d waiting note(s) deleted", n);
    }
}

void muse_offline_service(void)
{
    int64_t now = esp_timer_get_time();
    if (now < s_next_expire_us) {
        return;
    }
    s_next_expire_us = now + EXPIRE_PERIOD_US;
    int64_t wall = clock_now();
    if (!wall) {
        return;   /* no valid clock: never expire on it (SPEC §8.5, T-12) */
    }
    /* The user's retention choice (FR-13 privacy group), not the compile-time
     * default: the sweep evicts per retention_days. The getter falls back to
     * the design target (7) when nothing is stored or settings are compiled out. */
    int keep_days = muse_settings_product_retention_days();
    int64_t keep_s = (int64_t)keep_days * 86400;
    uint32_t expired[DESC_MAX];
    struct stamp_t { uint32_t id; int tries; } stamped[DESC_MAX];
    int n = 0, n_stamp = 0;
    lock();
    for (int i = 0; i < DESC_MAX; i++) {
        desc_t *d = &s_desc[i];
        if (!d->id || d->sending) {
            continue;
        }
        if (!d->epoch_s) {
            /* Enqueued before a valid clock: retention runs from the first
             * valid time, and the stamp survives the next boot. */
            d->epoch_s = wall;
            if (!d->ram_only) {
                stamped[n_stamp++] = (struct stamp_t){d->id, d->tries};
            }
        }
        if (wall - d->epoch_s > keep_s) {
            expired[n++] = d->id;
            memset(d, 0, sizeof(*d));
        }
    }
    unlock();
    for (int i = 0; i < n_stamp; i++) {
        update_note_head(stamped[i].id, wall, stamped[i].tries);
    }
    for (int i = 0; i < n; i++) {
        unlink_note(expired[i]);
    }
    if (n) {
        ESP_LOGI(TAG, "expired %d waiting note(s) past %d days", n, keep_days);
        muse_state_set_caption_owned("%d waiting note(s) expired and were removed", n);
    }
}

bool muse_offline_restored_waiting(void)
{
    int64_t now = esp_timer_get_time();
    lock();
    bool waiting = false;
    for (int i = 0; i < DESC_MAX; i++) {
        desc_t *d = &s_desc[i];
        if (d->id && d->restored && !d->sending && now - d->at_us < RESTORED_KEEP_US) {
            waiting = true;
            break;
        }
    }
    unlock();
    return waiting;
}

bool muse_offline_restored_due(void)
{
    bool ready = muse_chat_ready();
    lock();   /* s_restored_next_us is int64: a 32-bit read outside the lock can tear */
    if (ready && !s_restored_was_ready) {
        s_restored_next_us = 0;   /* coming within reach starts the backoff over */
    }
    s_restored_was_ready = ready;
    bool any = false;
    if (ready && esp_timer_get_time() >= s_restored_next_us) {
        for (int i = 0; i < DESC_MAX; i++) {
            if (s_desc[i].id && s_desc[i].restored && !s_desc[i].sending) {
                any = true;
                break;
            }
        }
    }
    unlock();
    return any;
}

uint32_t muse_offline_restored_claim(size_t *frames)
{
    lock();
    desc_t *pick = NULL;
    for (int i = 0; i < DESC_MAX; i++) {
        desc_t *d = &s_desc[i];
        if (d->id && d->restored && !d->sending && (!pick || d->id < pick->id)) {
            pick = d;
        }
    }
    uint32_t id = 0;
    if (pick) {
        pick->sending = true;
        id = pick->id;
        *frames = pick->frames;
    }
    unlock();
    return id;
}

int16_t *muse_offline_load(uint32_t id, size_t *frames)
{
    lock();
    desc_t *d = desc_find(id);
    size_t n = d ? d->frames : 0;
    unlock();
    if (!n) {
        return NULL;
    }
    int16_t *pcm = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        ESP_LOGE(TAG, "no PSRAM for the restored note working buffer");
        return NULL;
    }
    char path[NAME_CAP];
    note_path(path, sizeof(path), id, false);
    FILE *f = fopen(path, "rb");
    note_head_t head;
    bool ok = f && fread(&head, sizeof(head), 1, f) == 1
              && head.magic == NOTE_MAGIC && head.frames == n
              && fread(pcm, sizeof(int16_t), n, f) == n
              && esp_rom_crc32_le(0, (const uint8_t *)pcm, n * sizeof(int16_t)) == head.crc;
    if (f) {
        fclose(f);
    }
    if (!ok) {
        free(pcm);
        return NULL;
    }
    *frames = n;
    return pcm;
}

void muse_offline_restored_result(uint32_t id, muse_chat_fail_t why)
{
    if (why == MUSE_CHAT_FAIL_NONE) {
        muse_offline_remove(id);   /* delivered: the flash copy goes */
        return;
    }
    if (why == MUSE_CHAT_FAIL_RETRY) {
        int tries = 0;
        int64_t epoch = 0;
        bool persist = false;
        lock();
        desc_t *d = desc_find(id);
        if (d) {
            d->sending = false;
            d->tries++;
            tries = d->tries;
            epoch = d->epoch_s;
            persist = !d->ram_only;
            s_restored_next_us = esp_timer_get_time() + muse_resend_delay_us(d->tries);
        }
        unlock();
        if (persist) {
            update_note_head(id, epoch, tries);   /* the retry count survives a reboot */
        }
        return;
    }
    /* Refused, or went up whole unacknowledged: dropped, never sent blindly
     * again (no cloud idempotency key yet, 云侧待确认). */
    muse_offline_remove(id);
    muse_feedback_emit(MUSE_FB_ERROR);
    muse_state_set_caption_owned("%s", why == MUSE_CHAT_FAIL_REFUSED
                                 ? "MUSE DIDN'T TAKE IT" : "MAY HAVE SENT - SEE MUSE APP");
}

#endif   /* CONFIG_MUSE_OFFLINE_QUEUE */