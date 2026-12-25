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

#include "muse_lang.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "muse_text.h"
#include "sdkconfig.h"
#if !CONFIG_MUSE_UI_FREEINK
#include "lvgl.h"
#endif

/*
 * A translation is looked up by its English text, so a caption the code
 * changes falls back to English rather than to the wrong words.
 * test_muse_lang.py checks that each English text is still in the code, that
 * a translation keeps its format conversions, and that every character is
 * one the UI fonts have. The only screen languages are English and Chinese
 * (CONFIG_MUSE_UI_LANG_ZH builds the zh tables and their subset fonts); the
 * Language row in System settings switches at runtime.
 */
typedef struct {
    const char *en, *text;
} muse_lang_entry_t;

#if CONFIG_MUSE_UI_LANG_ZH
/* Short names, in sentence case like the English: they head the screen.
 * READY: muse_ui.c sizes the state row with it. */
static const muse_lang_entry_t ZH_STATUS[] = {
    { "Waking up", "正在醒来" },
    { "READY", "一切就绪" },
    { "Ready", "一切就绪" },
    { "Error", "错误" },
    { "Goodbye", "下次见" },
    { "Wi-Fi off", "Wi-Fi 已关闭" },
    { "Set up Wi-Fi", "请设置 Wi-Fi" },
    { "No Wi-Fi", "无 Wi-Fi" },
    { "Reconnecting", "正在重连" },
    { "Connecting", "正在连接" },
    { "Can't reach Muse", "无法连接 Muse" },
    { "USB power", "USB 供电" },
    { "Charging %d%%", "充电中 %d%%" },
    { "Battery %d%%", "电量 %d%%" },
};

/* The firmware's own captions (muse_voice.c, muse_app.c, muse_chat*.c). */
static const muse_lang_entry_t ZH_MESSAGES[] = {
    /* The voice path */
    { "Waking up...", "正在醒来…" },
    { "LISTENING...", "正在听…" },
    { "Recording...", "正在录音…" },
    { "Recording %.1fs", "正在录音 %.1f 秒" },
    { "Sending voice note", "正在发送语音消息" },
    { "Note sent, waiting for Muse", "已送出，等 Muse 回复" },
    { "Hold to talk", "按住说话" },
    { "Record a longer note", "请说长一点" },
    { "Microphone error, try again", "麦克风出错，请再试一次" },
    { "Set up Muse first", "请先设置 Muse" },
    { "Not now", "暂不" },
    { "No Wi-Fi", "无 Wi-Fi" },
    { "Can't reach Muse", "无法连接 Muse" },
    { "Didn't catch that", "没听清，请再说一遍" },
    { "Missed that. Say it again.", "没听清，请再说一遍。" },
    { "Audio didn't start", "声音没启动，请重试" },
    { "Muse has an answer", "Muse 有回复了" },
    { "No reply yet", "还没有回复" },
    { "One moment...", "请稍候…" },
    /* Notes saved to send later */
    { "Couldn't save the note", "消息保存失败" },
    { "Saved, will try again", "已保存，稍后重试" },
    { "Saved, sends when online", "已保存，联网后自动发送" },
    { "Sending saved note", "正在发送已保存的消息" },
    { "Saved note sent", "已保存的消息已发送" },
    { "COULDN'T SEND A SAVED NOTE", "已保存的消息发送失败" },
    { "Saved note: will try again", "已保存的消息：稍后重试" },
    { "Notes still waiting to send", "还有消息等待发送" },
    { "MAY HAVE SENT - SEE MUSE APP", "可能已发送：请在 Muse 应用中查看" },
    /* A turn that failed */
    { "CAN'T REACH MUSE", "无法连接 Muse" },
    { "MUSE NOT SET UP", "Muse 未设置" },
    { "LOST CONNECTION TO MUSE", "与 Muse 的连接已断开" },
    { "NO REPLY FROM MUSE", "Muse 没有回复" },
    { "DIDN'T CATCH THAT", "没听清，请再说一遍" },
    { "MUSE STOPPED LISTENING", "Muse 已停止收音" },
    { "MUSE COULDN'T LISTEN", "Muse 无法收音" },
    { "MUSE DIDN'T TAKE IT", "Muse 未收到消息" },
    { "INTERRUPTED", "已中断" },
    { "CANCELLED", "已取消" },
    { "SETTINGS CHANGED", "设置已更改" },
    { "REPLY TOO LONG", "回复过长" },
    { "REPLY TOO LONG: SEE MUSE APP", "回复过长：请在 Muse 应用中查看" },
    { "REPLY BUFFER LIMIT - TRY AGAIN", "回复缓冲已满，请重试" },
    { "MUSE REPLY ACCESS DENIED (403)", "Muse 拒绝访问（403）" },
    { "MUSE REPLY AUTH REQUIRED (401)", "Muse 需要重新登录（401）" },
    { "CAN'T SUBSCRIBE TO MUSE", "无法接收 Muse 的消息" },
    { "CAN'T KEEP UP", "处理不过来" },
    { "OUT OF MEMORY", "内存不足" },
    /* Live calls */
    { "Connecting to Muse...", "正在连接 Muse…" },
    { "Hanging up...", "正在挂断…" },
    /* Buttons and power */
    { "Speaker on", "扬声器已开启" },
    { "Speaker off", "扬声器已关闭" },
    { "Hold to mute", "长按静音" },
    { "Hold to unmute", "长按取消静音" },
    { "Hold to power off", "长按关机" },
    { "Goodbye!", "下次见！" },
    { "Couldn't power off", "暂时无法关机" },
    { "Unplug first", "请先断开 USB" },
    { "Phone setup on", "手机设置已开启" },
    { "Phone setup: %s", "手机设置：%s" },
    { "Phone setup off", "手机设置已关闭" },
    { "Resetting...", "正在重置…" },
    { "RESTARTING...", "正在重启…" },
    /* Link / connection error detail (muse_chat*.c, muse_chat_session.cpp's
     * device_auth_error and connect errors; the settings status row). The
     * code keeps English for the console; only the drawn detail translates.
     * Dynamic details ("Can't reach <host>", "VM connect failed (HTTP N)")
     * have no fixed key and fall back to English. */
    { "Starting...", "正在启动…" },
    { "Pair in the Muse app", "请在 Muse 应用中配对" },
    { "Waiting for Wi-Fi", "等待 Wi-Fi" },
    { "Connects when you talk", "说话时连接" },
    { "Through Home Link, text replies", "通过 Home Link，文字回复" },
    { "Connecting...", "正在连接…" },
    { "Can't reach Muse's server", "无法连接 Muse 服务器" },
    { "Not paired", "未配对" },
    { "Out of memory", "内存不足" },
    { "Token rejected", "Token 被拒绝" },
    { "No Muse server", "无 Muse 服务器" },
    { "VM refused the token", "VM 拒绝了 Token" },
    { "Noise handshake failed", "Noise 握手失败" },
    { "Socket error", "网络错误" },
    { "Subscribe failed", "消息接收失败" },
    { "Device needs pairing again", "设备需要重新配对" },
    { "VM locked: unlock it in the app", "VM 已锁定，请在应用中解锁" },
    { "VM refused this device", "VM 拒绝了此设备" },
    { "VM device auth unavailable", "VM 设备认证不可用" },
    { "VM failed the device-key check", "VM 设备密钥校验失败" },
    { "VM attestation failed", "VM 证明验证失败" },
    { "Waiting for network time", "正在等待网络时间" },
    { "Device-side error, retrying", "设备端出错，正在重试" },
};

/* The button menu (muse_menu.c), the pairing card (muse_ui.c) and the
 * settings pages (muse_settings_product.c, muse_settings_ui.c). */
static const muse_lang_entry_t ZH_MENU[] = {
    /* Navigation */
    { "Settings", "设置" },
    { "Close", "关闭" },
    { "Back", "返回" },
    /* The settings groups (the IA review: Sound & voice merges Voice + Sound;
     * Time folds into System; Wake is capability-gated). */
    { "Sound & voice", "声音与语音" },
    { "Voice", "语音" },
    { "Sound", "声音" },
    { "Display", "显示" },
    { "Wake", "唤醒" },
    { "Network", "网络" },
    { "System", "系统" },
    { "Privacy", "隐私" },
    { "About", "关于" },
    /* Values */
    { "Auto", "自动" },
    { "Standard voice", "标准语音" },
    { "Realtime call", "实时通话" },
    { "On", "开" },
    { "Off", "关" },
    { "Connected", "已连接" },
    { "Offline", "离线" },
    { "Mic off", "麦克风已关闭" },
    { "Mic on", "麦克风开启" },
    { "Not set", "未设置" },
    { "Custom", "自定义" },
    { "None", "无" },
    /* Sound & voice group */
    { "Voice mode", "语音模式" },
    { "TTS provider", "语音服务商" },
    { "Auto (by account)", "自动（跟随账号）" },
    { "Auto (now %s, %s)", "自动（当前 %s，%s）" },
    { "account enabled", "账号已开通" },
    { "account not enabled", "账号未开通" },
    { "account unchecked", "账号未确认" },
    { "Realtime call - account not enabled", "实时通话 - 账号未开通" },
    { "Realtime call - account unchecked", "实时通话 - 账号未确认" },
    { "Default", "默认" },
    /* Edge voice names (muse_tts_edge.c catalog); the en-US names stay Latin. */
    { "Xiaoxiao", "晓晓" },
    { "Yunxi", "云希" },
    { "Yunjian", "云健" },
    { "Xiaoyi", "晓伊" },
    { "Xiaochen", "晓辰" },
    { "Xiaohan", "晓涵" },
    { "Xiaomo", "晓墨" },
    { "Yunyang", "云扬" },
    { "Yunye", "云野" },
    { "Xiaoshuang", "晓双" },
    { "Third-party TTS", "允许第三方语音合成" },
    { "Auto follows the account: it tries a realtime call once and falls back to Standard voice when the account has no realtime. A manual choice overrides Auto. Standard voice: text to TTS.",
      "自动跟随账号：先尝试一次实时通话，账号不支持时回退到标准语音。手动选择会覆盖自动。标准语音：文字转语音。" },
    { "Switching provider re-asks the first-use notice.", "更换服务商后会重新询问首次使用授权。" },
    { "Backup provider", "备用服务商" },
    { "Auto backup", "自动备用" },
    { "key set", "已设密钥" },
    { "no key", "未设密钥" },
    { "After 3 failed replies in a row, voice switches to the backup provider automatically.",
      "连续 3 次语音合成失败后，自动切换到备用服务商。" },
    { "Switched to the backup provider after repeated voice failures.",
      "多次语音失败后已切换到备用服务商。" },
    { "API keys are set from Phone setup (Bluetooth), not on the device.",
      "API 密钥通过手机设置（蓝牙）写入，不在设备上输入。" },
    { "No API key set for this provider. Send it from Phone setup (Bluetooth).",
      "此服务商尚未设置 API 密钥，请通过手机设置（蓝牙）发送。" },
    { "Voice replies send text to %s (third-party TTS). Allow it to enable voice.",
      "语音回复会把文字发送给第三方服务（%s）合成。允许后开启语音。" },
    { "Third-party TTS: allowed.", "已允许第三方语音合成。" },
    { "Voice replies are not in this build.", "此固件不支持语音回复。" },
    { "Reply volume", "回复音量" },
    { "Earcon volume", "提示音量" },
    { "Silent", "静音模式" },
    { "Do not disturb", "勿扰" },
    { "Earcon volume 0 silences only the short tones; replies stay audible.",
      "提示音量为 0 只关闭短提示音，回复仍可发声。" },
    { "Silent mutes tones and replies (replies become text); Do not disturb silences notifications only.",
      "静音模式关闭提示音和回复（回复转为文字）；勿扰只关提醒，自发的对话仍可发声。" },
    { "This build has no feedback tones.", "此固件没有提示音功能。" },
    /* Display group */
    { "Brightness", "亮度" },
    { "Eye comfort", "护眼色温" },
    { "Timeout", "息屏时间" },
    { "Show avatar", "显示头像" },
    { "Account avatar", "同步账号头像" },
    { "On syncs your account avatar; off keeps the built-in one.",
      "开启后同步账号头像，关闭时使用内置头像。" },
    { "On wake", "唤醒时显示" },
    { "Never", "从不" },
    { "10 seconds", "10 秒" },
    { "30 seconds", "30 秒" },
    { "1 minute", "1 分钟" },
    { "2 minutes", "2 分钟" },
    { "5 minutes", "5 分钟" },
    { "Full", "完整界面" },
    { "Avatar", "静态头像" },
    { "Display off", "熄屏" },
    { "The brightness floor keeps the screen readable. Show avatar off hides the face's avatar.",
      "亮度下限保证屏幕可读。关闭显示头像后，表盘不再显示头像。" },
    /* Wake group */
    { "Wake word", "唤醒词" },
    { "Vibration", "振动反馈" },
    { "Wake word is off by default.", "唤醒词默认关闭。" },
    /* Network group */
    { "Connection", "连接状态" },
    { "Not connected", "未连接" },
    { "None saved", "未保存" },
    { "IP address", "IP 地址" },
    { "Wi-Fi", "Wi-Fi 管理" },
    { "Scan / join", "扫描 / 加入" },
    { "Forget all networks", "忘记所有网络" },
    { "Tap again to forget all networks", "再按一次：忘记所有已保存的网络" },
    { "Pending messages", "待发消息" },
    { "Pending", "待发消息" },
    { "%d waiting", "%d 条待发" },
    { "Note %u (%us)", "消息 %u（%u 秒）" },
    { "sending", "发送中" },
    { "restored", "已恢复" },
    { "RAM only", "仅在内存" },
    { "waiting", "等待中" },
    { "Tap again to revoke", "再按一次撤回" },
    { "In flight - cannot revoke", "发送中，无法撤回" },
    { "No waiting messages.", "没有待发消息。" },
    { "Tap a note twice to revoke it for good. A note already sending cannot be revoked.",
      "连按两次可永久撤回消息。正在发送的消息无法撤回。" },
    { "If the screen stays dark, hold KEY3 right after power-on (10 s) for SAFE recovery, then pair again from the phone or the console.",
      "如果屏幕一直不亮，开机后立即长按 KEY3（10 秒）进入 SAFE 恢复模式，再从手机或控制台重新配对。" },
    /* Time rows (folded into System) */
    { "Timezone", "时区" },
    { "24-hour clock", "24 小时制" },
    { "UTC+8 (Beijing/HK)", "UTC+8（北京/香港）" },
    { "The phone sets the time.", "时间由手机设置。" },
    { "Time not synced. Connect to the network or set it from the phone.",
      "时间未同步。请连接网络或用手机设置时间。" },
    /* System group */
    { "Language", "语言" },
    { "English", "English" },
    { "中文", "中文" },
    { "Model", "型号" },
    { "Firmware", "固件版本" },
    { "ESP-IDF", "ESP-IDF" },
    { "MAC", "MAC 地址" },
    { "Restart", "重启" },
    { "Tap again to restart", "再按一次重启" },
    { "Power off", "关机" },
    { "Tap again to power off", "再按一次关机" },
    { "Factory reset", "恢复出厂设置" },
    { "Tap again: erases account, Wi-Fi, all settings and all local records",
      "再按一次：清除账号、Wi-Fi、所有设置和所有本地记录" },
    { "Updates arrive over the cloud or the web flasher.", "固件更新通过云端或网页刷机工具推送。" },
    { "Power off works on battery; USB power holds the board on.",
      "电池供电时可关机；USB 供电时设备保持开启。" },
    /* Battery & charging (System subpage, boards with a charger enable) */
    { "Battery & charging", "电池与充电" },
    { "Charge protection", "充电保护" },
    { "%u%%", "保护开 %u%%" },
    { "100% (full)", "100%（充满）" },
    { "Charging pauses at the limit and resumes 5% below it. Plugged in above the limit, the battery is not discharged.",
      "充电到上限后暂停，电量回到上限以下 5% 时恢复；通电时电量超过上限不会放电。" },
    { "Charged to limit, paused", "已到上限，暂停充电" },
    /* Privacy group */
    { "Microphone off", "关闭麦克风" },
    { "Keep local records", "本地记录保留" },
    { "Local records", "本地记录保留" },
    { "%d days", "%d 天" },
    { "1 day", "1 天" },
    { "3 days", "3 天" },
    { "7 days", "7 天" },
    { "30 days", "30 天" },
    { "Clear local data", "清除本地数据" },
    { "Tap again: deletes conversations, captions and pending messages (keeps account, Wi-Fi, settings)",
      "再按一次：删除对话、字幕和待发消息（保留账号、Wi-Fi 和设置）" },
    { "Microphone off stops all capture: talk, wake word and calls. Clear local data keeps your account, networks and settings.",
      "关闭麦克风会停止所有拾音：说话、唤醒词和通话。清除本地数据会保留账号、网络和设置。" },
    { "Waiting offline notes expire after this limit.", "超过此时限的待发离线消息会被清除。" },
    /* The button menu's own rows and the pairing card */
    { "Volume", "音量" },
    { "Speaker", "扬声器" },
    { "Mic gain", "麦克风增益" },
    { "Auto-sleep", "自动休眠" },
    { "Text size", "文字大小" },
    { "Phone setup", "手机设置" },
    { "Status", "状态" },
    { "Battery", "电池" },
    { "Reset pairing", "重置配对" },
    { "Screen off", "关闭屏幕" },
    { "Close menu", "关闭菜单" },
    { "MENU", "菜单" },
    { "Change", "更改" },
    { "Toggle", "切换" },
    { "Open", "打开" },
    { "Select", "选择" },
    { "Reset", "重置" },
    { "Cancel", "取消" },
    { "Pairing code", "配对码" },
    { "Enter on phone", "在手机上输入" },
    { "Enter it on your phone", "请在手机上输入此代码" },
    { "Press", "请按" },
    { "Press button", "请按键" },
    { "%s button", "%s 键" },
    { "Press the %s button", "请按 %s 键" },
    { "Muse app", "Muse 应用" },
    { "Pair with Muse", "与 Muse 配对" },
    { "Confirm", "确认" },
    { "Tap Confirm to pair", "点按确认以配对" },
};
#endif /* zh tables */

/* The explicit preference and the locale Auto follows. Atomics: the lookups
 * run on the LVGL task, the setters from the settings page or the protocol. */
static atomic_int s_pref = MUSE_LANG_AUTO;
static atomic_bool s_locale_zh;

void muse_lang_set(muse_lang_t lang)
{
    atomic_store(&s_pref, (int)lang);
}

muse_lang_t muse_lang_pref(void)
{
    return (muse_lang_t)atomic_load(&s_pref);
}

void muse_lang_set_locale(const char *locale)
{
    bool zh = locale && (locale[0] == 'z' || locale[0] == 'Z')
                     && (locale[1] == 'h' || locale[1] == 'H');
    atomic_store(&s_locale_zh, zh);
}

bool muse_lang_is_zh(void)
{
#if CONFIG_MUSE_UI_LANG_ZH
    switch (atomic_load(&s_pref)) {
    case MUSE_LANG_EN: return false;
    case MUSE_LANG_ZH: return true;
    default: return atomic_load(&s_locale_zh);   /* Auto: the locale, else EN */
    }
#else
    return false;
#endif
}

static const char *lookup(const muse_lang_entry_t *t, size_t n, const char *en)
{
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(t[i].en, en)) {
            return t[i].text;
        }
    }
    return en;
}

const char *muse_lang_status(const char *en)
{
#if CONFIG_MUSE_UI_LANG_ZH
    if (muse_lang_is_zh()) {
        return lookup(ZH_STATUS, sizeof(ZH_STATUS) / sizeof(ZH_STATUS[0]), en);
    }
#endif
    return en;
}

const char *muse_lang_message(const char *en)
{
#if CONFIG_MUSE_UI_LANG_ZH
    if (muse_lang_is_zh()) {
        return lookup(ZH_MESSAGES, sizeof(ZH_MESSAGES) / sizeof(ZH_MESSAGES[0]), en);
    }
#endif
    return en;
}

const char *muse_lang_menu(const char *en)
{
#if CONFIG_MUSE_UI_LANG_ZH
    if (muse_lang_is_zh()) {
        return lookup(ZH_MENU, sizeof(ZH_MENU) / sizeof(ZH_MENU[0]), en);
    }
#endif
    return en;
}

bool muse_lang_showable(const char *text)
{
    (void)text;
    return false;   /* the CN/EN UI has no accented letters of its own */
}

#if !CONFIG_MUSE_UI_FREEINK
#if CONFIG_MUSE_UI_LANG_ZH
#if !CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_zh_16)   /* the 16 px CJK font stands in when built */
#endif
LV_FONT_DECLARE(muse_font_zh_20)
LV_FONT_DECLARE(muse_font_zh_28)
#endif
#if CONFIG_MUSE_CJK_FONT_NOTO
LV_FONT_DECLARE(muse_font_cjk_noto_16)
#define CJK_FULL_FONT muse_font_cjk_noto_16
#elif CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_cjk_16)
#define CJK_FULL_FONT muse_font_cjk_16
#endif
#if CONFIG_MUSE_LATIN_FONT
LV_FONT_DECLARE(muse_font_latin_16)
#endif

#if CONFIG_MUSE_UI_LANG_ZH
/* The fixed-UI subset at its own size. A character outside a subset falls
 * back on the next smaller one (all sizes cover fixed UI
 * characters), then on the 16 px CJK font for arbitrary hanzi (characters
 * outside its coverage draw as boxes). LVGL-task only. */
static const lv_font_t *zh_chain(size_t i)
{
    static lv_font_t chain[3];
    if (!chain[i].get_glyph_dsc) {
        switch (i) {
        case 0:   /* 16 px */
#if CONFIG_MUSE_CJK_FONT
            return &CJK_FULL_FONT;
#else
            chain[0] = muse_font_zh_16;
#endif
            break;
        case 1:   /* 20 px */
            chain[1] = muse_font_zh_20;
            break;
        default:  /* 28 px: fixed UI, including settings rows */
            chain[2] = muse_font_zh_28;
            chain[2].fallback = zh_chain(1);
            return &chain[2];
        }
#if CONFIG_MUSE_CJK_FONT
        chain[i].fallback = &CJK_FULL_FONT;
#endif
    }
    return &chain[i];
}
#endif

const lv_font_t *muse_lang_montserrat(const lv_font_t *font)
{
#if CONFIG_MUSE_UI_LANG_ZH
    /* The three UI sizes (muse_ui_scale.h) with the zh letters to fall back
     * on. Attached in English too: the fallback only draws glyphs the base
     * font lacks, so English text is unchanged and a zh label needs no
     * per-language font pick. */
    static const lv_font_t *const BASES[] = {
        &lv_font_montserrat_16, &lv_font_montserrat_20, &lv_font_montserrat_28,
    };
    static lv_font_t copies[3];
    for (size_t i = 0; i < 3; i++) {
        if (font == BASES[i]) {
            if (!copies[i].get_glyph_dsc) {
                copies[i] = *font;
                copies[i].fallback = zh_chain(i);
            }
            return &copies[i];
        }
    }
#endif
    return font;
}

const lv_font_t *muse_lang_label_font(const char *text, const lv_font_t *plain)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        /* The 16 px CJK fonts have no ASCII: a copy that falls back to
         * unscii-16, or with CONFIG_MUSE_LATIN_FONT to the accented font
         * (ASCII included), draws a mixed label's other letters too. The
         * 24 px font has ASCII; the fallback adds accented letters. */
        static lv_font_t cjk_fb;
        if (!cjk_fb.get_glyph_dsc) {
            cjk_fb = CJK_FULL_FONT;
#if CONFIG_MUSE_LATIN_FONT
            cjk_fb.fallback = &muse_font_latin_16;
#else
#if CONFIG_MUSE_SETTINGS_PRODUCT
            cjk_fb.fallback = &lv_font_montserrat_16;
#else
            cjk_fb.fallback = &lv_font_unscii_16;
#endif
#endif
        }
        return &cjk_fb;
    }
#elif CONFIG_MUSE_UI_LANG_ZH
    if (muse_text_has_cjk(text)) {
        /* No CJK font in this build (the local-test image): the
         * fixed-UI subset still draws the firmware's own Chinese. */
        return muse_lang_montserrat(&lv_font_montserrat_16);
    }
#endif
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(text)) {
        return &muse_font_latin_16;
    }
#endif
    (void)text;
    return plain;
}
#endif