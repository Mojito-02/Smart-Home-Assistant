/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * This file contains code derived from MimiClaw (https://github.com/memovai/mimiclaw)
 * Copyright (c) 2026 Ziboyan Wang, licensed under the MIT License.
 * See NOTICE file for the original MIT License terms.
 */

#include <malloc.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sched.h>
#include <nuttx/sched.h>
#include <unistd.h>

#include "cJSON.h"

#include "agent_compat.h"
#include "agent_config.h"

#include "core/agent_loop.h"
#include "core/message_bus.h"
#include "core/message_bus_tap.h"
#include "channels/nsh_commands.h"
#include "infra/config_store.h"
#include "infra/cron_service.h"
#ifdef CONFIG_AI_AGENT_FEISHU
#include "channels/feishu_bot.h"
#endif
#include "channels/ws_server.h"
#include "infra/heartbeat.h"
#include "llm/llm_proxy.h"
#include "llm/llm_router.h"
#include "core/memory_store.h"
#include "core/session_mgr.h"
#ifdef CONFIG_AI_AGENT_MQTT
#include "channels/mqtt_channel.h"
#endif
#include "infra/network_manager.h"
#ifdef CONFIG_AI_AGENT_NODE
#include "node/node_client.h"
#include "node/node_manager.h"
#endif
#include "infra/http_proxy.h"
#include "tools/tool_guard.h"
#include "tools/skill_loader.h"
#include "tools/tool_env_housekeeper.h"
#include "env_housekeeper_core.h"
#include "tools/tool_media.h"
#include "voice/audio_output_service.h"
#include "voice/voice_channel.h"
#include "voice/voice_tts.h"

#define TTS_SEGMENT_MAX_BYTES 120
#define TTS_PREPARED_MAX_BYTES 1024

static const char *s_tts_digits_cn[] = {
    "零", "一", "二", "三", "四", "五", "六", "七", "八", "九"
};


static int tts_write_all(int fd, const unsigned char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EIO;
        }
        off += (size_t)n;
    }

    return 0;
}

static size_t tts_utf8_char_len(unsigned char ch)
{
    if ((ch & 0x80) == 0) {
        return 1;
    }
    if ((ch & 0xe0) == 0xc0) {
        return 2;
    }
    if ((ch & 0xf0) == 0xe0) {
        return 3;
    }
    if ((ch & 0xf8) == 0xf0) {
        return 4;
    }
    return 1;
}

static bool tts_is_numeric_dot(const char *p, const char *start)
{
    return p && p[0] == '.' &&
           p > start &&
           p[-1] >= '0' && p[-1] <= '9' &&
           p[1] >= '0' && p[1] <= '9';
}

static bool tts_is_break_at(const char *p, const char *start, size_t char_len)
{
    unsigned char ch = (unsigned char)*p;

    if (char_len == 1) {
        if (tts_is_numeric_dot(p, start)) {
            return false;
        }
        return ch == ',' || ch == ';' || ch == '.' || ch == '!' ||
               ch == '?' || ch == '\n' || ch == '\r';
    }

    return (char_len == 3 &&
            (!memcmp(p, "\xef\xbc\x8c", 3) || /* ， */
             !memcmp(p, "\xe3\x80\x82", 3) || /* 。 */
             !memcmp(p, "\xef\xbc\x81", 3) || /* ！ */
             !memcmp(p, "\xef\xbc\x9b", 3) || /* ； */
             !memcmp(p, "\xef\xbc\x9f", 3) || /* ？ */
             !memcmp(p, "\xe3\x80\x81", 3))); /* 、 */
}

static const char *tts_next_segment(const char *cursor,
                                    char *segment,
                                    size_t segment_cap)
{
    const char *p = cursor;
    const char *last_break = NULL;
    size_t len = 0;

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }

    cursor = p;
    while (*p && len + 1 < segment_cap && len < TTS_SEGMENT_MAX_BYTES) {
        size_t char_len = tts_utf8_char_len((unsigned char)*p);
        if (len + char_len + 1 > segment_cap ||
            len + char_len > TTS_SEGMENT_MAX_BYTES) {
            break;
        }

        if (tts_is_break_at(p, cursor, char_len)) {
            p += char_len;
            len += char_len;
            last_break = p;
            if (len >= 24) {
                break;
            }
            continue;
        }

        p += char_len;
        len += char_len;
    }

    if (*p && last_break && (size_t)(last_break - cursor) < len) {
        p = last_break;
        len = (size_t)(p - cursor);
    }

    memcpy(segment, cursor, len);
    segment[len] = '\0';
    return p;
}

static void tts_append_text(char *out, size_t cap, size_t *off,
                            const char *text)
{
    size_t n;

    if (!out || !off || !text || *off >= cap) {
        return;
    }

    n = strlen(text);
    if (n > cap - *off - 1) {
        n = cap - *off - 1;
    }

    memcpy(out + *off, text, n);
    *off += n;
    out[*off] = '\0';
}

static void tts_append_char(char *out, size_t cap, size_t *off, char ch)
{
    if (!out || !off || *off + 1 >= cap) {
        return;
    }

    out[(*off)++] = ch;
    out[*off] = '\0';
}

static void tts_append_under_10000_cn(char *out, size_t cap, size_t *off,
                                      int value, bool omit_leading_one)
{
    int units[] = {1000, 100, 10, 1};
    const char *unit_names[] = {"千", "百", "十", ""};
    bool pending_zero = false;
    bool started = false;

    if (value == 0) {
        tts_append_text(out, cap, off, "零");
        return;
    }

    for (int i = 0; i < 4; i++) {
        int unit = units[i];
        int digit = value / unit;

        value %= unit;
        if (digit == 0) {
            if (started && value > 0) {
                pending_zero = true;
            }
            continue;
        }

        if (pending_zero) {
            tts_append_text(out, cap, off, "零");
            pending_zero = false;
        }

        if (!(omit_leading_one && digit == 1 && unit == 10)) {
            tts_append_text(out, cap, off, s_tts_digits_cn[digit]);
        }
        tts_append_text(out, cap, off, unit_names[i]);
        started = true;
    }
}

static void tts_append_int_cn(char *out, size_t cap, size_t *off, int value)
{
    if (value < 0) {
        tts_append_text(out, cap, off, "负");
        value = -value;
    }

    if (value >= 10000) {
        int high = value / 10000;
        int low = value % 10000;

        tts_append_under_10000_cn(out, cap, off, high, false);
        tts_append_text(out, cap, off, "万");
        if (low > 0) {
            if (low < 1000) {
                tts_append_text(out, cap, off, "零");
            }
            tts_append_under_10000_cn(out, cap, off, low, false);
        }
        return;
    }

    tts_append_under_10000_cn(out, cap, off, value, true);
}

static bool tts_mem_contains(const char *start, size_t len,
                             const char *needle)
{
    size_t needle_len = strlen(needle);
    size_t i;

    if (needle_len == 0 || needle_len > len) {
        return false;
    }

    for (i = 0; i + needle_len <= len; i++) {
        if (!memcmp(start + i, needle, needle_len)) {
            return true;
        }
    }

    return false;
}

static bool tts_parenthetical_is_status(const char *start, size_t len)
{
    return tts_mem_contains(start, len, "RGB") ||
           tts_mem_contains(start, len, "rgb") ||
           tts_mem_contains(start, len, "LED") ||
           tts_mem_contains(start, len, "led") ||
           tts_mem_contains(start, len, "灯") ||
           tts_mem_contains(start, len, "off") ||
           tts_mem_contains(start, len, "ON") ||
           tts_mem_contains(start, len, "OFF");
}

static void tts_strip_parenthesized(char *text)
{
    char *r = text;
    char *w = text;

    while (*r) {
        bool cn_open = !memcmp(r, "\xef\xbc\x88", 3); /* （ */
        size_t open_len = cn_open ? 3 : 1;
        size_t close_len = cn_open ? 3 : 1;
        char *body;
        char *end;

        if (cn_open || *r == '(') {
            body = r + open_len;
            end = body;
            while (*end) {
                if (cn_open && !memcmp(end, "\xef\xbc\x89", 3)) { /* ） */
                    break;
                }
                if (!cn_open && *end == ')') {
                    break;
                }
                end += tts_utf8_char_len((unsigned char)*end);
            }

            if (*end &&
                tts_parenthetical_is_status(body, (size_t)(end - body))) {
                r = end + close_len;
                continue;
            }
        }

        *w++ = *r++;
    }

    *w = '\0';
}

static bool tts_parse_int_before_unit(const char *p, const char *unit,
                                      int *value, size_t *consumed)
{
    long v = 0;
    const char *s = p;
    bool have_digit = false;

    while (*s == ' ') {
        s++;
    }

    while (*s >= '0' && *s <= '9') {
        have_digit = true;
        v = v * 10 + (*s - '0');
        if (v > 999999) {
            return false;
        }
        s++;
    }

    if (!have_digit || strncmp(s, unit, strlen(unit)) != 0) {
        return false;
    }

    *value = (int)v;
    *consumed = (size_t)(s + strlen(unit) - p);
    return true;
}

static void tts_expand_air_quality_terms(char *text, size_t cap)
{
    char out[TTS_PREPARED_MAX_BYTES];
    size_t off = 0;
    const char *p = text;

    out[0] = '\0';
    while (*p && off + 1 < sizeof(out)) {
        int value;
        size_t consumed;
        size_t key_len = 0;

        if (!strncmp(p, "CO2", 3)) {
            key_len = 3;
        } else if (!strncmp(p, "CO₂", strlen("CO₂"))) {
            key_len = strlen("CO₂");
        }

        if (key_len > 0 &&
            tts_parse_int_before_unit(p + key_len, "ppm",
                                      &value, &consumed)) {
            tts_append_text(out, sizeof(out), &off, "二氧化碳浓度百万分之");
            tts_append_int_cn(out, sizeof(out), &off, value);
            p += key_len + consumed;
            continue;
        }

        if (!strncmp(p, "TVOC", 4) &&
            tts_parse_int_before_unit(p + 4, "ppb", &value, &consumed)) {
            tts_append_text(out, sizeof(out), &off, "总挥发性有机物浓度为十亿分之");
            tts_append_int_cn(out, sizeof(out), &off, value);
            p += 4 + consumed;
            continue;
        }

        tts_append_char(out, sizeof(out), &off, *p++);
    }

    out[off] = '\0';
    strlcpy(text, out, cap);
}

static char *tts_prepare_text(const char *text)
{
    char *clean;
    size_t len;

    if (!text) {
        return NULL;
    }

    len = strlen(text);
    if (len >= TTS_PREPARED_MAX_BYTES) {
        len = TTS_PREPARED_MAX_BYTES - 1;
    }

    clean = calloc(1, TTS_PREPARED_MAX_BYTES);
    if (!clean) {
        return NULL;
    }

    memcpy(clean, text, len);
    clean[len] = '\0';
    tts_strip_parenthesized(clean);
    tts_expand_air_quality_terms(clean, TTS_PREPARED_MAX_BYTES);
    return clean;
}

/* Speak text via native (Volcengine) TTS -> local PCM -> speaker.
 * China-reachable, no Google dependency. Requires Volcengine TTS
 * credentials configured (set_volc_key / set_volc_speaker).
 */
static void tts_speak(const char *text)
{
    char tmp_path[256];
    char pcm_path[256];
    char *speech = tts_prepare_text(text);
    const char *cursor = speech;
    char segment[TTS_SEGMENT_MAX_BYTES + 8];
    unsigned char *pcm;
    size_t pcm_len;
    size_t total_pcm = 0;
    int fd;
    int ret;
    uint64_t request_id;

    if (!speech) {
        printf("TTS failed: out of memory\n");
        return;
    }

    if (speech[0] == '\0') {
        free(speech);
        return;
    }

    request_id = audio_output_next_request_id();
    ret = audio_output_prepare_paths(request_id, tmp_path, sizeof(tmp_path),
        pcm_path, sizeof(pcm_path));
    if (ret != 0) {
        free(speech);
        printf("TTS playback service unavailable: %d\n", ret);
        return;
    }

    pcm = malloc(AGENT_VOICE_PCM_BUF_SIZE);
    if (!pcm) {
        free(speech);
        syslog(LOG_WARNING, "ai_agent: TTS out of memory\n");
        printf("TTS failed: out of memory\n");
        return;
    }

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ret = -errno;
        free(pcm);
        free(speech);
        syslog(LOG_WARNING, "ai_agent: TTS open %s failed: %d\n",
               tmp_path, ret);
        printf("TTS failed: open %s: %d\n", tmp_path, ret);
        return;
    }

    while (*cursor) {
        cursor = tts_next_segment(cursor, segment, sizeof(segment));
        if (segment[0] == '\0') {
            break;
        }

        /* Synthesize each short segment, append all decoded s16le/16kHz/mono
         * PCM into one file, then play once. Playing after every segment can
         * block on some boards while nxplayer waits for AUDIO_MSG_COMPLETE. */
        printf("TTS: synthesizing \"%s\" ...\n", segment);
        ret = voice_tts_speak(segment, pcm,
            AGENT_VOICE_PCM_BUF_SIZE, &pcm_len);
        if (ret != 0) {
            close(fd);
            unlink(tmp_path);
            free(pcm);
            free(speech);
            syslog(LOG_WARNING, "ai_agent: TTS synth failed: %d\n", ret);
            printf("TTS failed: %d\n", ret);
            return;
        }

        ret = tts_write_all(fd, pcm, pcm_len);
        if (ret != 0) {
            close(fd);
            unlink(tmp_path);
            free(pcm);
            free(speech);
            syslog(LOG_WARNING, "ai_agent: TTS write failed: %d\n", ret);
            printf("TTS failed: write %s: %d\n", tmp_path, ret);
            return;
        }

        total_pcm += pcm_len;
    }

    free(pcm);
    free(speech);
    if (close(fd) < 0) {
        ret = -errno;
        unlink(tmp_path);
        syslog(LOG_WARNING, "ai_agent: TTS close failed: %d\n", ret);
        printf("TTS failed: close %s: %d\n", tmp_path, ret);
        return;
    }

    if (total_pcm == 0) {
        unlink(tmp_path);
        printf("TTS failed: empty PCM\n");
        return;
    }

    if (rename(tmp_path, pcm_path) < 0) {
        ret = -errno;
        unlink(tmp_path);
        printf("TTS failed: publish %s: %d\n", pcm_path, ret);
        return;
    }

    printf("TTS OK: %zu bytes -> %s\n", total_pcm, pcm_path);

    ret = audio_output_submit(pcm_path, request_id, 3000);
    if (ret != 0) {
        syslog(LOG_WARNING, "ai_agent: TTS playback failed: %d\n", ret);
        printf("TTS playback failed: %d\n", ret);
    }
}
#include "tools/tool_registry.h"
#ifdef CONFIG_IR_SCENE_MANAGER
#include "tools/tool_aircon.h"
#ifdef CONFIG_IR_SCENE_MANAGER
#include "ir_scene_manager.h"
#endif
#include "tools/tool_env_housekeeper.h"
#endif
#ifdef CONFIG_AI_AGENT_MCP
#include "tools/mcp_bridge.h"
#endif
#include "llm/llm_cache.h"
#include "infra/vela_tls.h"
#if AGENT_SKILL_SYNC_ENABLED
#include "tools/skill_sync.h"
#endif
#ifdef CONFIG_AI_AGENT_WEIXIN
#include "channels/weixin_channel.h"
#endif
#ifdef CONFIG_AI_AGENT_XIAOZHI
#include "channels/xiaozhi_channel.h"
#endif
#ifdef CONFIG_AI_AGENT_LVGL_UI
#include "ui/lvgl_ui_channel.h"
#endif

#define AI_AGENT_DIRECT_MAX_ARGS 16

static const char* TAG = "agent";

/* ── stdout mutex — shared with nsh_commands.c ──────────────── */
/* Prevents concurrent printf from outbound_dispatch_task and cli_thread
 * which causes adbd shell_service_uv assert (wait_ack != 0). */
pthread_mutex_t g_stdout_lock = PTHREAD_MUTEX_INITIALIZER;

/* ── Global shutdown flag ─────────────────────────────────────── */
/* Set by cmd_quit via agent_request_shutdown(); checked by main loop
 * to trigger graceful teardown instead of calling exit(). */
static volatile bool g_shutdown_requested = false;
static volatile bool g_agent_running = false;
static volatile bool g_agent_stopping = false;

#if CONFIG_EXAMPLES_AI_AGENT_VELA_PRIORITY > 10
#define AI_AGENT_DAEMON_PRIORITY (CONFIG_EXAMPLES_AI_AGENT_VELA_PRIORITY - 10)
#else
#define AI_AGENT_DAEMON_PRIORITY CONFIG_EXAMPLES_AI_AGENT_VELA_PRIORITY
#endif

void agent_request_shutdown(void)
{
    g_shutdown_requested = true;
}

bool agent_shutdown_requested(void)
{
    return g_shutdown_requested;
}

static void agent_usage(void)
{
    printf("Usage:\n");
    printf("  ai_agent              Show this help only\n");
    printf("  ai_agent ask <text>   Run local smart-furniture hardware action\n");
    printf("  ai_agent ask_llm <text>  Run foreground LLM Agent request (network)\n");
    printf("  ai_agent llm_test [text]  Run minimal LLM HTTP test (network)\n");
    printf("  ai_agent env [--auto-led]  Diagnose local sensors and RGB LED\n");
    printf("  ai_agent smart_env  Run smart-furniture hardware + LLM summary\n");
    printf("  ai_agent set_llm <preset> <key>  Configure LLM backend\n");
    printf("  ai_agent start        Disabled on ADB; use 'ai_agent ask'\n");
    printf("  ai_agent start_full   Start full background mode (debug)\n");
    printf("  ai_agent console      Run foreground vela> console (debug only)\n");
    printf("  ai_agent <cli-cmd>    Run one console command, e.g. config_show\n");
    printf("  ai_agent status       Show agent state\n");
    printf("  ai_agent stop         Stop running agent\n");
    printf("\n");
    printf("ADB note: do not use background mode for normal testing.\n");
    printf("Use 'ai_agent ask ...' for local hardware tests.\n");
    printf("Use 'ai_agent ask_llm ...' only after network and LLM config are ready.\n");
    printf("No network: use 'ai_agent env --auto-led' to test hardware locally.\n");
}

static void agent_print_status(void)
{
    if (g_agent_running) {
        printf("ai_agent: %s\n", g_agent_stopping ? "stopping" : "running");
    } else {
        printf("ai_agent: stopped\n");
    }
}

static int ai_agent_run_env(int argc, char** argv)
{
    char output[1024];
    bool auto_led = false;
    int rc;

    if (argc >= 3 && strcmp(argv[2], "--auto-led") == 0) {
        auto_led = true;
    }

    memset(output, 0, sizeof(output));
    rc = tool_diagnose_environment_execute(
        auto_led ? "{\"auto_led\":true}" : "{\"auto_led\":false}",
        output, sizeof(output));
    printf("%s\n", output);
    return rc == OK ? OK : ERROR;
}

static bool ai_agent_has_explicit_auto_permission(const char *text)
{
    return text && (strstr(text, "自动处理") != NULL ||
        strstr(text, "根据环境处理") != NULL ||
        strstr(text, "根据环境调节") != NULL ||
        strstr(text, "根据环境自动") != NULL ||
        strstr(text, "帮我调节") != NULL ||
        strstr(text, "帮我处理") != NULL ||
        strstr(text, "自动调节") != NULL ||
        strstr(text, "自动调灯") != NULL ||
        strstr(text, "管家模式") != NULL);
}

static void ai_agent_join_user_text(int argc, char** argv, int first,
    char* out, size_t out_size);

static int ai_agent_run_local_env_answer(bool explicit_auto)
{
    char output[1024];
    int rc;

    memset(output, 0, sizeof(output));
    rc = tool_diagnose_environment_execute(
        explicit_auto ? "{\"auto_led\":true}" : "{\"auto_led\":false}",
        output, sizeof(output));
    printf("ai_agent: network is not connected; using local hardware tools.\n");
    printf("[Agent]: %s\n", output);
    fflush(stdout);
    return rc == OK ? OK : ERROR;
}

static int ai_agent_run_local_env_from_ask(int argc, char** argv)
{
    char user_text[256];

    if (argc < 3) {
        printf("Usage: ai_agent ask <message>\n");
        return ERROR;
    }

    ai_agent_join_user_text(argc, argv, 2, user_text, sizeof(user_text));
    printf("ai_agent: using local smart-furniture hardware tools.\n");
    return ai_agent_run_local_env_answer(
        ai_agent_has_explicit_auto_permission(user_text));
}

static bool ai_agent_is_smart_env_request(const char* text)
{
    if (!text || !text[0]) {
        return false;
    }

    return strstr(text, "环境") != NULL
        || strstr(text, "自动处理") != NULL
        || strstr(text, "自动调节") != NULL
        || strstr(text, "湿度") != NULL
        || strstr(text, "光照") != NULL
        || strstr(text, "灯") != NULL
        || strcasestr(text, "environment") != NULL
        || strcasestr(text, "sensor") != NULL
        || strcasestr(text, "led") != NULL;
}

static void ai_agent_join_user_text(int argc, char** argv, int first,
    char* out, size_t out_size)
{
    out[0] = '\0';
    for (int i = first; i < argc; i++) {
        strncat(out, argv[i], out_size - strlen(out) - 1);
        if (i < argc - 1) {
            strncat(out, " ", out_size - strlen(out) - 1);
        }
    }
}

static bool ai_agent_is_voice_command(const char* cmd)
{
    return strcmp(cmd, "set_voice_tts") == 0
        || strcmp(cmd, "set_voice_asr") == 0
        || strcmp(cmd, "voice_test_tts") == 0
        || strcmp(cmd, "voice_play_tts") == 0
        || strcmp(cmd, "voice_test_asr") == 0
        || strcmp(cmd, "voice_start") == 0
        || strcmp(cmd, "voice_stop") == 0
        || strcmp(cmd, "voice_status") == 0
        || strcmp(cmd, "ask_llm") == 0
        || strcmp(cmd, "smart_env") == 0
        || strcmp(cmd, "env_llm") == 0;
}

static int ai_agent_prepare_direct_command(const char* cmd)
{
    if (ai_agent_is_voice_command(cmd)) {
        int rc = voice_channel_init();

        if (rc != OK) {
            printf("ai_agent: failed to initialize voice channel: %d\n", rc);
            return ERROR;
        }
    }

    return OK;
}

static const char AI_AGENT_HOUSEKEEPER_PROMPT[] =
    "你是贴心、可靠的智能家具管家。请用自然、连贯的中文口语简短回答，"
    "像在家中直接与用户交谈。不要使用带冒号的标签式分项，不要使用 Markdown，"
    "不要逐条罗列生硬标题。";

static const char AI_AGENT_SMART_ENV_PROMPT_TEMPLATE[] =
    "用户请求：%s\n"
    "硬件工具 diagnose_environment 已执行，结果 JSON：%s\n"
    "请用简短中文回答，必须包含温度、湿度、光照等级、舒适度判断、"
    "接近状态、可用的等效CO2/TVOC空气质量、RGB 灯是否已自动处理及颜色。"
    "必须先检查 sgp30_usable 和 sgp30_quality：只有 sgp30_usable=true 才能"
    "引用 CO2/TVOC 数值并按阈值判断；SATURATED 表示传感器已饱和、无法量化，"
    "WARMING_UP、STALE 或 IO_ERROR 表示空气质量暂不可用，不能把 raw 值说成测量值。"
    "灯光规则是：Power和Red Alert开启且接近传感器检测到物体时，"
    "红灯最高优先级持续点亮且白灯熄灭；任一许可关闭时不得触发红灯；"
    "无接近物体时，根据 light_lux 调节白灯亮度，环境越暗白灯越亮，环境足够亮则关灯。"
    "不要再调用工具，不要输出 Markdown 表格。";

static void normalize_housekeeper_reply(char *text)
{
    unsigned char *p = (unsigned char *)text;

    while (*p != '\0') {
        if (p[0] == 0xef && p[1] == 0xbc && p[2] == 0x9a) {
            p[2] = 0x8c; /* Full-width colon -> Chinese comma. */
            p += 3;
            continue;
        }

        if (*p == ':' || *p == '\n' || *p == '\r') {
            *p = ' ';
        }

        p++;
    }
}

#ifdef CONFIG_IR_SCENE_MANAGER
#ifndef CONFIG_ENV_HOUSEKEEPER_HOT_TEMP
#define CONFIG_ENV_HOUSEKEEPER_HOT_TEMP 30
#endif

/* Build a Chinese description of the scene that was actually sent, from the
 * aircon_control tool output JSON ("制冷，26度" / "除湿" / "送风"). desc is left
 * empty when the tool did not report a usable mode. Temperature is only spoken
 * for COOL/HEAT, where it is meaningful.
 */

static void ai_agent_describe_scene(const char *tool_output, char *desc,
                                    size_t desc_size)
{
    cJSON *root;
    cJSON *mode_item;
    cJSON *temp_item;
    cJSON *off_item;
    int mode;
    int temp_c;

    desc[0] = '\0';
    root = cJSON_Parse(tool_output ? tool_output : "{}");
    if (!root) return;

    off_item = cJSON_GetObjectItem(root, "is_off");
    if (cJSON_IsBool(off_item) && cJSON_IsTrue(off_item)) {
        cJSON_Delete(root);
        return;
    }

    mode_item = cJSON_GetObjectItem(root, "mode");
    temp_item = cJSON_GetObjectItem(root, "temperature_c");
    mode = cJSON_IsNumber(mode_item) ? (int)mode_item->valuedouble : -1;
    temp_c = cJSON_IsNumber(temp_item) ? (int)temp_item->valuedouble : 0;

    switch (mode) {
        case IR_SCENE_MODE_COOL:
            snprintf(desc, desc_size, "当前模式为制冷，%d度", temp_c);
            break;
        case IR_SCENE_MODE_HEAT:
            snprintf(desc, desc_size, "当前模式为制热，%d度", temp_c);
            break;
        case IR_SCENE_MODE_DRY:
            snprintf(desc, desc_size, "当前模式为除湿");
            break;
        case IR_SCENE_MODE_FAN:
            snprintf(desc, desc_size, "当前模式为送风");
            break;
        case IR_SCENE_MODE_AUTO:
            snprintf(desc, desc_size, "当前模式为自动");
            break;
        default:
            break;
    }

    cJSON_Delete(root);
}

/* Parse an air-conditioner temperature (16-30 C) from Chinese/Arabic text.
 * Returns the temperature, or -1 if none in range is found. Arabic digits are
 * scanned first ("设置为22度"), then a bounded Chinese-numeral table
 * ("二十二度"). The table is ordered so multi-char forms (二十二) are matched
 * before their prefixes (二十, 十).
 */

static int ai_agent_parse_temp_c(const char *text)
{
    static const struct { const char *cn; int c; } tbl[] = {
        {"三十", 30},
        {"二十九", 29}, {"二十八", 28}, {"二十七", 27}, {"二十六", 26},
        {"二十五", 25}, {"二十四", 24}, {"二十三", 23}, {"二十二", 22},
        {"二十一", 21}, {"二十", 20},
        {"十九", 19}, {"十八", 18}, {"十七", 17}, {"十六", 16},
    };
    const char *p;
    size_t i;

    if (!text) return -1;

    for (p = text; *p; ) {
        if (*p >= '0' && *p <= '9') {
            int v = 0;
            while (*p >= '0' && *p <= '9') {
                v = v * 10 + (*p - '0');
                p++;
            }
            if (v >= 16 && v <= 30) return v;
        } else {
            p++;
        }
    }

    for (i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (strstr(text, tbl[i].cn)) return tbl[i].c;
    }

    return -1;
}

static int ai_agent_run_aircon_direct(const char *text, bool *handled)
{
    char output[512] = {0};
    char speech[160];
    char temp_args[64];
    const char *args = NULL;
    int temp_c = -1;
    int rc;

    *handled = false;
    if (!text || strstr(text, "不要") || strstr(text, "别打开")) return OK;

    /* Only EXPLICIT air-conditioner commands are short-circuited here. The
     * temperature-based automatic cooling ("根据环境帮我处理" and similar)
     * is intentionally handled inside ai_agent_run_smart_env_llm() so that a
     * single request applies the lighting policy AND cools when hot, with one
     * combined spoken reply. Leaving it here would short-circuit the lighting
     * path.
     */

    /* Route A: "把空调设置为22度" -> send the learned COOL scene tagged 22C.
     * A specific temperature is more specific than open, so check it first.
     */

    if (strstr(text, "空调") || strstr(text, "空調") || strstr(text, "冷气")) {
        temp_c = ai_agent_parse_temp_c(text);
        if (temp_c >= 16 && temp_c <= 30) {
            snprintf(temp_args, sizeof(temp_args),
                     "{\"action\":\"set_temp\",\"temperature\":%d}", temp_c);
            args = temp_args;
        }
    }

    /* Route A for modes: "除湿"/"送风" send the learned DRY/FAN scene. */
    if (!args && (strstr(text, "除湿") || strstr(text, "抽湿"))) {
        args = "{\"action\":\"dry\"}";
    } else if (!args && (strstr(text, "送风") || strstr(text, "吹风"))) {
        args = "{\"action\":\"fan\"}";
    }

    if (!args && (strstr(text, "关闭空调") || strstr(text, "关掉空调"))) {
        args = "{\"action\":\"close\"}";
    } else if (!args && (strstr(text, "打开空调") || strstr(text, "开启空调"))) {
        args = "{\"action\":\"open\"}";
    }
    if (!args) return OK;

    *handled = true;
    rc = tool_aircon_control_execute(args, output, sizeof(output));
    if (rc == OK) {
        char desc[64];
        ai_agent_describe_scene(output, desc, sizeof(desc));

        if (strstr(args, "close")) {
            /* Power-off scene: no mode/temperature to describe. */
            snprintf(speech, sizeof(speech), "好的，已为您关闭空调。");
        } else if (strstr(args, "set_temp")) {
            snprintf(speech, sizeof(speech), "好的，已将空调设为%d度制冷。",
                     temp_c);
        } else if (strstr(args, "\"dry\"")) {
            snprintf(speech, sizeof(speech), "好的，已为您切换到除湿模式。");
        } else if (strstr(args, "\"fan\"")) {
            snprintf(speech, sizeof(speech), "好的，已为您切换到送风模式。");
        } else if (strstr(args, "auto_cool")) {
            if (desc[0])
                snprintf(speech, sizeof(speech), "室温偏高，已为您开启制冷，%s。",
                         desc);
            else
                snprintf(speech, sizeof(speech), "室温偏高，已经发送自动制冷场景。");
        } else { /* open */
            if (desc[0])
                snprintf(speech, sizeof(speech), "好的，已为您打开空调，%s。", desc);
            else
                snprintf(speech, sizeof(speech), "好的，已为您打开空调。");
        }
    } else if (args == temp_args) {
        snprintf(speech, sizeof(speech),
                 "还没有学习%d度的制冷场景，请先在空调页面学习并保存这个温度。",
                 temp_c);
    } else if (args && strstr(args, "\"dry\"")) {
        snprintf(speech, sizeof(speech),
                 "还没有学习除湿场景，请先在空调页面学习并保存除湿模式。");
    } else if (args && strstr(args, "\"fan\"")) {
        snprintf(speech, sizeof(speech),
                 "还没有学习送风场景，请先在空调页面学习并保存送风模式。");
    } else {
        snprintf(speech, sizeof(speech),
                 "这次没有成功发送空调指令，请先确认对应场景已经学习并设置好。");
    }
    printf("[Tool]: %s\n[Agent]: %s\n", output, speech);
    tts_speak(speech);
    return rc == OK ? OK : ERROR;
}
#endif

static int ai_agent_run_plain_llm(int argc, char** argv)
{
    char user_text[256];
    char response[1024] = { 0 };
    cJSON* messages = NULL;
    cJSON* msg = NULL;
    char* messages_json = NULL;
    int ret;

    if (argc < 3) {
        printf("Usage: ai_agent ask_llm <message>\n");
        return ERROR;
    }

    ai_agent_join_user_text(argc, argv, 2, user_text, sizeof(user_text));

    if (config_store_init() != OK) {
        printf("[LLM error]: failed to load config\n");
        return ERROR;
    }

    llm_proxy_init();
    llm_router_init();
    llm_router_apply(0);

    messages = cJSON_CreateArray();
    msg = cJSON_CreateObject();
    if (!messages || !msg) {
        cJSON_Delete(messages);
        cJSON_Delete(msg);
        printf("[LLM error]: out of memory\n");
        return ERROR;
    }

    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", user_text);
    cJSON_AddItemToArray(messages, msg);
    messages_json = cJSON_PrintUnformatted(messages);
    cJSON_Delete(messages);

    if (!messages_json) {
        printf("[LLM error]: failed to build request\n");
        return ERROR;
    }

    printf("ai_agent: calling LLM...\n");
    fflush(stdout);

    ret = llm_chat(AI_AGENT_HOUSEKEEPER_PROMPT,
        messages_json, response, sizeof(response));
    free(messages_json);

    if (ret == OK && response[0]) {
        normalize_housekeeper_reply(response);
        printf("[Agent]: %s\n", response);
        tts_speak(response);
        return OK;
    }

    printf("[LLM error]: %s\n", response[0] ? response : "request failed");
    return ERROR;
}

/* force_auto=true grants auto-processing without an explicit permission phrase.
 * Voice requests pass true (a spoken "看一下环境" is treated as consent to act);
 * text ask_llm passes false so it still requires "帮我处理"-style wording.
 */

static int ai_agent_run_smart_env_llm(int argc, char** argv, bool force_auto)
{
    char user_text[256];
    char tool_output[1024];
    char* prompt = NULL;
    char response[1024] = { 0 };
    cJSON* messages = NULL;
    cJSON* msg = NULL;
    char* messages_json = NULL;
    size_t prompt_cap;
    int prompt_len;
    bool explicit_auto;
    int rc;
    int ret = ERROR;

    if (argc < 3) {
        printf("Usage: ai_agent ask_llm <message>\n");
        return ERROR;
    }

    ai_agent_join_user_text(argc, argv, 2, user_text, sizeof(user_text));
    explicit_auto = force_auto ||
                    ai_agent_has_explicit_auto_permission(user_text);

    memset(tool_output, 0, sizeof(tool_output));
    rc = tool_diagnose_environment_execute(
        explicit_auto ? "{\"auto_led\":true}" : "{\"auto_led\":false}",
        tool_output, sizeof(tool_output));

    printf("ai_agent: smart-furniture hardware tool: diagnose_environment\n");
    printf("[Tool]: %s\n", tool_output);

#ifdef CONFIG_IR_SCENE_MANAGER
    /* Merged environment handling: when the user gave explicit auto
     * permission ("根据环境帮我处理" etc.), the lighting policy was already
     * applied via auto_led above. Now, if the room is hot, also send the
     * learned AUTO_COOL air-conditioner scene, and record the action so the
     * LLM reply can mention lighting AND cooling in one spoken response.
     */

    if (explicit_auto) {
        cJSON *env_root = cJSON_Parse(tool_output);
        cJSON *temp_item = env_root
            ? cJSON_GetObjectItem(env_root, "temperature_c") : NULL;

        if (cJSON_IsNumber(temp_item) &&
            temp_item->valuedouble >= CONFIG_ENV_HOUSEKEEPER_HOT_TEMP) {
            char aircon_out[256] = {0};
            int aircon_rc = tool_aircon_control_execute(
                "{\"action\":\"auto_cool\"}", aircon_out, sizeof(aircon_out));

            printf("ai_agent: hot room, sending AUTO_COOL scene\n");
            printf("[Tool]: %s\n", aircon_out);

            strncat(tool_output,
                    aircon_rc == OK
                        ? " [空调] 室温偏高，已发送自动制冷场景。"
                        : " [空调] 室温偏高，但自动制冷场景发送失败，"
                          "请确认已在Aircon学习并设置Auto Cool场景。",
                    sizeof(tool_output) - strlen(tool_output) - 1);
        }

        cJSON_Delete(env_root);
    }
#endif

    if (config_store_init() != OK) {
        printf("[Agent]: %s\n", tool_output);
        return rc == OK ? OK : ERROR;
    }

    llm_proxy_init();
    llm_router_init();
    llm_router_apply(0);

    prompt_cap = strlen(AI_AGENT_SMART_ENV_PROMPT_TEMPLATE)
        + strlen(user_text) + strlen(tool_output) + 1;
    prompt = malloc(prompt_cap);
    if (!prompt) {
        printf("[Agent]: %s\n", tool_output);
        return rc == OK ? OK : ERROR;
    }

    prompt_len = snprintf(prompt, prompt_cap,
        AI_AGENT_SMART_ENV_PROMPT_TEMPLATE,
        user_text, tool_output);
    if (prompt_len < 0 || (size_t)prompt_len >= prompt_cap) {
        free(prompt);
        printf("[Agent]: %s\n", tool_output);
        return rc == OK ? OK : ERROR;
    }

    messages = cJSON_CreateArray();
    msg = cJSON_CreateObject();
    if (!messages || !msg) {
        free(prompt);
        cJSON_Delete(messages);
        cJSON_Delete(msg);
        printf("[Agent]: %s\n", tool_output);
        return rc == OK ? OK : ERROR;
    }

    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", prompt);
    free(prompt);
    cJSON_AddItemToArray(messages, msg);
    messages_json = cJSON_PrintUnformatted(messages);
    cJSON_Delete(messages);

    if (!messages_json) {
        printf("[Agent]: %s\n", tool_output);
        return rc == OK ? OK : ERROR;
    }

    printf("ai_agent: calling LLM...\n");
    fflush(stdout);

    ret = llm_chat(AI_AGENT_HOUSEKEEPER_PROMPT,
        messages_json, response, sizeof(response));
    free(messages_json);

    if (ret == OK && response[0]) {
        normalize_housekeeper_reply(response);
        printf("[Agent]: %s\n", response);
        tts_speak(response);
        return OK;
    }

    printf("[LLM error]: %s\n", response[0] ? response : "request failed");
    printf("[Agent]: %s\n", tool_output);
    return rc == OK ? OK : ERROR;
}

static int ai_agent_run_voice_stop_direct(void)
{
    char text[256];
    int ret = voice_channel_direct_stop_with_text(text, sizeof(text));

    if (ret != OK) {
        printf("Voice stop failed: %d (state=%s)\n",
            ret, voice_channel_state_name());
        if (ret == -EINVAL) {
            printf("No active recording. Run 'ai_agent voice_start' first; "
                   "if it printed no recording message, voice_start failed.\n");
        }
        return ERROR;
    }

    if (text[0] == '\0') {
        printf("ASR: (empty)\n");
        printf("未识别到语音。\n");
        return OK;
    }

    printf("ASR: %s\n", text);

#ifdef CONFIG_IR_SCENE_MANAGER
    {
        bool handled;
        int aircon_rc = ai_agent_run_aircon_direct(text, &handled);
        if (handled) return aircon_rc;
    }
#endif

    char *voice_argv[] = {
        "ai_agent",
        "ask_llm",
        text,
        NULL
    };

    if (ai_agent_is_smart_env_request(text)) {
        /* Voice query: treat as consent to auto-handle lights AND cooling. */
        return ai_agent_run_smart_env_llm(3, voice_argv, true);
    }

    return ai_agent_run_plain_llm(3, voice_argv);
}

static int ai_agent_run_voice_start_direct(void)
{
    int ret = voice_channel_direct_start();

    if (ret == OK) {
        printf("Voice: recording... (run 'ai_agent voice_stop' to finish)\n");
        return OK;
    }

    printf("Voice start failed: %d (state=%s)\n",
        ret, voice_channel_state_name());
    printf("Check ASR credentials with 'ai_agent config_show' and audio device "
           "%s if capture open/start fails.\n",
        AGENT_AUDIO_CAPTURE_DEV);
    return ERROR;
}

/* ── Network watcher (async) ──────────────────────────────────── */

#ifdef CONFIG_AI_AGENT_NET_RPMSG
static volatile bool g_net_services_started = false;

static void net_state_change_cb(net_state_t state, void* arg)
{
    (void)arg;
    if (state == NET_STATE_CONNECTED && !g_net_services_started) {
        syslog(LOG_INFO, "[%s] Network recovered, starting services\n", TAG);
#ifdef CONFIG_AI_AGENT_FEISHU
        feishu_bot_start();
#endif
        agent_loop_start();
        ws_server_start();
#ifdef CONFIG_AI_AGENT_NODE
        node_client_start();
#endif
#ifdef CONFIG_AI_AGENT_MQTT
        mqtt_channel_start();
#endif
#ifdef CONFIG_AI_AGENT_WEIXIN
        weixin_channel_start();
#endif
#ifdef CONFIG_AI_AGENT_XIAOZHI
        xiaozhi_channel_start();
#endif
        g_net_services_started = true;
    } else if (state == NET_STATE_DISCONNECTED) {
        syslog(LOG_WARNING,
            "[%s] Network lost, services may be affected\n", TAG);
        /* Services will handle disconnection via their own error paths.
         * We just log the event here. g_net_services_started stays true
         * so we don't re-start services that are already running. */
    }
}
#endif

/**
 * Runs in a background thread: waits for network, then starts all
 * network-dependent services. Main thread is NOT blocked.
 */
static void* network_watch_task(void* arg)
{
    (void)arg;
    syslog(LOG_INFO, "[%s] Network watcher started\n", TAG);

    network_wifi_reconnect();

    if (network_wait_connected(30000) == OK) {
        syslog(LOG_INFO, "[%s] Network connected: %s\n", TAG, network_get_ip());

#if AGENT_SKILL_SYNC_ENABLED
        /* Sync skills from Bitable before starting agent loop */
        if (skill_sync_from_bitable() != OK) {
            syslog(LOG_WARNING, "[%s] Bitable skill sync failed, using local skills\n", TAG);
        }
#endif

#ifdef CONFIG_AI_AGENT_FEISHU
        if (feishu_bot_start() != OK)
            syslog(LOG_WARNING, "[%s] feishu_bot_start failed\n", TAG);
#endif
        if (agent_loop_start() != OK)
            syslog(LOG_WARNING, "[%s] agent_loop_start failed\n", TAG);
        if (ws_server_start() != OK)
            syslog(LOG_WARNING, "[%s] ws_server_start failed\n", TAG);
#ifdef CONFIG_AI_AGENT_NODE
        if (node_client_start() != OK)
            syslog(LOG_WARNING, "[%s] node_client_start failed\n", TAG);
#endif
#ifdef CONFIG_AI_AGENT_MQTT
        if (mqtt_channel_start() != OK)
            syslog(LOG_WARNING, "[%s] mqtt_channel_start failed\n", TAG);
#endif
#ifdef CONFIG_AI_AGENT_WEIXIN
        if (weixin_channel_start() != OK)
            syslog(LOG_WARNING, "[%s] weixin_channel_start failed\n", TAG);
#endif
#ifdef CONFIG_AI_AGENT_XIAOZHI
        if (xiaozhi_channel_start() != OK)
            syslog(LOG_WARNING, "[%s] xiaozhi_channel_start failed\n", TAG);
#endif

        syslog(LOG_INFO, "[%s] All network services started!\n", TAG);

#ifdef CONFIG_AI_AGENT_NET_RPMSG
        g_net_services_started = true;
#endif
    } else {
        syslog(LOG_WARNING, "[%s] Network timeout — net services not started.\n", TAG);
        syslog(LOG_WARNING, "[%s] Use 'config_show' / 'set_*' CLI commands to configure.\n", TAG);
    }

#ifdef CONFIG_AI_AGENT_NET_RPMSG
    /* Register listener for network state changes — auto-restart services on reconnect */
    network_register_listener(net_state_change_cb, NULL);

    /* Keep thread alive to handle reconnection events */
    while (!g_shutdown_requested) {
        sleep(1);
    }
#endif

    return NULL;
}

/* ── Outbound dispatch ────────────────────────────────────────── */

/* ── Voice failure cooldown — prevent error-message cascade ──── */

static volatile bool s_voice_cooldown;
static time_t s_voice_cooldown_until;

/**
 * Reads messages from the outbound queue and dispatches them to the
 * appropriate channel (Feishu, WebSocket, CLI, etc.).
 */
static void* outbound_dispatch_task(void* arg)
{
    (void)arg;
    syslog(LOG_INFO, "[%s] Outbound dispatch started\n", TAG);

    while (!g_shutdown_requested) {
        agent_msg_t msg;
        if (message_bus_pop_outbound(&msg, 1000) != OK)
            continue;
        msg.channel[sizeof(msg.channel) - 1] = '\0';
        msg.chat_id[sizeof(msg.chat_id) - 1] = '\0';

        if (!msg.content) {
            syslog(LOG_WARNING, "[%s] Skip outbound message with NULL content\n", TAG);
            continue;
        }

        syslog(LOG_INFO, "[%s] Dispatching response → %s:%s\n", TAG, msg.channel, msg.chat_id);

        /* Let registered taps intercept before normal dispatch */
        if (mbus_tap_try_deliver(&msg)) {
            free(msg.content);
            continue;
        }

        if (strcmp(msg.channel, AGENT_CHAN_FEISHU) == 0) {
            bool delivered = false;
#ifdef CONFIG_AI_AGENT_FEISHU
            const char* app_id = feishu_get_app_id();
            if (app_id && app_id[0] != '\0') {
                feishu_send_message(msg.chat_id, msg.content);
                delivered = true;
            }
#endif
#ifdef CONFIG_AI_AGENT_NODE
            if (!delivered) {
                delivered = node_client_send_chat_message(
                    msg.channel, msg.chat_id, msg.content) == OK;
            }
#endif
            if (!delivered) {
                syslog(LOG_WARNING,
                    "[%s] Feishu message dropped: no local config "
                    "and no gateway\n",
                    TAG);
            }
        } else if (strcmp(msg.channel, AGENT_CHAN_WEBSOCKET) == 0) {
            ws_server_send(msg.chat_id, msg.content);
#ifdef CONFIG_AI_AGENT_MQTT
        } else if (strcmp(msg.channel, AGENT_CHAN_MQTT) == 0) {
            mqtt_channel_send(msg.chat_id, msg.content);
#endif
        } else if (strcmp(msg.channel, AGENT_CHAN_VOICE) == 0) {
            /* Check voice cooldown — skip voice dispatch if a recent
             * speak call failed, to prevent error-message cascade. */
            if (s_voice_cooldown && time(NULL) < s_voice_cooldown_until) {
                syslog(LOG_WARNING,
                    "[%s] voice cooldown active, dropping message\n", TAG);
            } else {
                s_voice_cooldown = false;
                int vret = voice_channel_speak(msg.content);
                if (vret != 0) {
                    syslog(LOG_ERR, "[%s] voice_channel_speak failed: %d\n", TAG, vret);
                    s_voice_cooldown = true;
                    s_voice_cooldown_until = time(NULL) + 5;
                }
            }
#ifdef CONFIG_AI_AGENT_LVGL_UI
        } else if (strcmp(msg.channel, AGENT_CHAN_LVGL_UI) == 0) {
            int uret = lvgl_ui_channel_send(msg.content);
            if (uret != 0) {
                syslog(LOG_ERR, "[%s] lvgl_ui_channel_send failed: %d\n", TAG, uret);
            }
#endif
#ifdef CONFIG_AI_AGENT_WEIXIN
        } else if (strcmp(msg.channel, AGENT_CHAN_WEIXIN) == 0) {
            /* chat_id format: "from_user_id|context_token" */
            char uid[64] = "";
            const char* ctx = "";
            char* sep = strchr(msg.chat_id, '|');
            if (sep) {
                size_t ulen = (size_t)(sep - msg.chat_id);
                if (ulen >= sizeof(uid))
                    ulen = sizeof(uid) - 1;
                memcpy(uid, msg.chat_id, ulen);
                uid[ulen] = '\0';
                ctx = sep + 1;
            } else {
                strncpy(uid, msg.chat_id, sizeof(uid) - 1);
            }
            weixin_channel_send(uid, ctx, msg.content);
#endif
        } else if (strcmp(msg.channel, AGENT_CHAN_SYSTEM) == 0) {
            syslog(LOG_INFO, "[%s] System message [%s]: %.128s\n", TAG, msg.chat_id, msg.content);
        } else if (strcmp(msg.channel, "cli") == 0) {
            pthread_mutex_lock(&g_stdout_lock);
            printf("\n[Agent]: %s\nvela> ", msg.content);
            fflush(stdout);
            pthread_mutex_unlock(&g_stdout_lock);
            syslog(LOG_INFO, "[agent] [Agent]: %s\n", msg.content);
        } else {
            syslog(LOG_WARNING, "[%s] Unknown channel: %s\n", TAG, msg.channel);
        }

        free(msg.content);
    }

    syslog(LOG_INFO, "[%s] Outbound dispatch exiting\n", TAG);
    return NULL;
}

/* ── Entry point ──────────────────────────────────────────────── */

/* ── Startup timing helpers ───────────────────────────────────── */

static inline long boot_ms(struct timespec* t0)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)((now.tv_sec - t0->tv_sec) * 1000L + (now.tv_nsec - t0->tv_nsec) / 1000000L);
}

#define BOOT_LOG(t0, phase, msg) \
    syslog(LOG_INFO, "[%s] [boot +%ldms] " phase ": " msg "\n", TAG, boot_ms(t0))

#define BOOT_LOG_RC(t0, phase, msg, rc) \
    syslog((rc) == OK ? LOG_INFO : LOG_WARNING, \
        "[%s] [boot +%ldms] " phase ": " msg " (rc=%d)\n", TAG, boot_ms(t0), (rc))

static int ai_agent_run(bool console_enabled, bool full_services)
{
    g_shutdown_requested = false;
    g_agent_stopping = false;
    g_agent_running = true;

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    syslog(LOG_INFO, "[%s] AI Agent - Vela AI Agent starting (build: %s)\n",
        TAG, AGENT_BUILD_VERSION);

    /* ── Phase 0: Timezone ──────────────────────────────────── */
    /* Set TZ before any time calls so localtime_r returns CST+8.
     * NuttX with CONFIG_LIBC_LOCALTIME+CONFIG_LIBC_ZONEINFO supports
     * both POSIX ("CST-8") and zoneinfo ("Asia/Shanghai") formats. */
    setenv("TZ", AGENT_TIMEZONE, 1);
#ifdef CONFIG_LIBC_LOCALTIME
    tzset();
#endif
    BOOT_LOG(&t0, "P0", "timezone set");

    /* ── Phase 0: Storage Bootstrapping (Auto-mount & Mkdir) ── */

    struct stat st;
    if (stat("/data", &st) != 0) {
#if defined(CONFIG_ARCH_CHIP_GOLDFISH_ARM64) || defined(CONFIG_ARCH_CHIP_QEMU_ARM)
        syslog(LOG_INFO, "[%s] Mounting /data as tmpfs for simulation...\n", TAG);
        if (mount(NULL, "/data", "tmpfs", 0, NULL) < 0) {
            syslog(LOG_WARNING, "[%s] Failed to mount tmpfs on /data: %d\n",
                TAG, errno);
        }
#else
        syslog(LOG_WARNING,
            "[%s] /data is not mounted; persistent agent state may be unavailable\n",
            TAG);
        mkdir("/data", 0755);
#endif
    }

    /* Ensure directory structure exists (No more manual mkdir needed!) */
    mkdir(AGENT_DATA_DIR, 0755);
    mkdir(AGENT_CONFIG_DIR, 0755);
    mkdir(AGENT_MEMORY_DIR, 0755);
    mkdir(AGENT_SESSION_DIR, 0755);
    mkdir(AGENT_SKILLS_DIR, 0755);
    BOOT_LOG(&t0, "P0", "storage ready");

    /* Memory info */
    {
        struct mallinfo mi = mallinfo();
        syslog(LOG_INFO, "[%s] [boot +%ldms] heap: arena=%d free=%d used=%d\n",
            TAG, boot_ms(&t0), mi.arena, mi.fordblks, mi.uordblks);
    }

    /* ── Phase 1: Core infrastructure ──────────────────────── */
    {
        int rc;
        rc = config_store_init();
        BOOT_LOG_RC(&t0, "P1", "config_store_init", rc);

        rc = message_bus_init();
        BOOT_LOG_RC(&t0, "P1", "message_bus_init", rc);
        if (rc != OK)
            return -1;

        rc = memory_store_init();
        BOOT_LOG_RC(&t0, "P1", "memory_store_init", rc);

        rc = session_mgr_init();
        BOOT_LOG_RC(&t0, "P1", "session_mgr_init", rc);
    }

    /* ── Phase 2: Proxy / networking ───────────────────────── */
    {
        int rc = http_proxy_init();
        BOOT_LOG_RC(&t0, "P2", "http_proxy_init", rc);
    }

    /* ── Phase 3: Application services ─────────────────────── */
    {
        int rc;
#ifdef CONFIG_AI_AGENT_FEISHU
        rc = feishu_bot_init();
        BOOT_LOG_RC(&t0, "P3", "feishu_bot_init", rc);
#endif

        rc = llm_proxy_init();
        BOOT_LOG_RC(&t0, "P3", "llm_proxy_init", rc);

        rc = llm_router_init();
        BOOT_LOG_RC(&t0, "P3", "llm_router_init", rc);

        /* node_manager must init BEFORE tool_registry so it can
         * register itself as a tool provider. */
#ifdef CONFIG_AI_AGENT_NODE
        rc = node_manager_init();
        BOOT_LOG_RC(&t0, "P3", "node_manager_init", rc);
#endif

        rc = tool_registry_init();
        BOOT_LOG_RC(&t0, "P3", "tool_registry_init", rc);

        rc = tool_guard_init();
        BOOT_LOG_RC(&t0, "P3", "tool_guard_init", rc);

        /* Skills must init AFTER tool_registry so executable skills
         * can register themselves as tools. */
        rc = skill_loader_init();
        BOOT_LOG_RC(&t0, "P3", "skill_loader_init", rc);

        rc = agent_loop_init();
        BOOT_LOG_RC(&t0, "P3", "agent_loop_init", rc);

        rc = cron_service_init();
        BOOT_LOG_RC(&t0, "P3", "cron_service_init", rc);

        rc = heartbeat_init();
        BOOT_LOG_RC(&t0, "P3", "heartbeat_init", rc);

#ifdef CONFIG_AI_AGENT_NODE
        rc = node_client_init();
        BOOT_LOG_RC(&t0, "P3", "node_client_init", rc);
#endif

#ifdef CONFIG_AI_AGENT_MQTT
        rc = mqtt_channel_init();
        BOOT_LOG_RC(&t0, "P3", "mqtt_channel_init", rc);
#endif

        rc = voice_channel_init();
        BOOT_LOG_RC(&t0, "P3", "voice_channel_init", rc);

#ifdef CONFIG_AI_AGENT_WEIXIN
        rc = weixin_channel_init();
        BOOT_LOG_RC(&t0, "P3", "weixin_channel_init", rc);
#endif

#ifdef CONFIG_AI_AGENT_XIAOZHI
        rc = xiaozhi_channel_init();
        BOOT_LOG_RC(&t0, "P3", "xiaozhi_channel_init", rc);
#endif

#ifdef CONFIG_AI_AGENT_LVGL_UI
        rc = lvgl_ui_channel_init();
        BOOT_LOG_RC(&t0, "P3", "lvgl_ui_channel_init", rc);
#endif
    }

    /* ── Phase 4: CLI — register commands only, no thread yet ── */
    {
        int rc = nsh_commands_init();
        BOOT_LOG_RC(&t0, "P4", "nsh_commands_init", rc);
    }

    /* ── Phase 5: Runtime services ─────────────────────────── */

    if (!full_services) {
        int rc = agent_loop_start();
        BOOT_LOG_RC(&t0, "P5", "agent_loop_start (adb-safe)", rc);
        if (rc != OK)
            return -1;

        BOOT_LOG(&t0, "P5", "full background services skipped");
        goto phase6_cli;
    }

    /* ── Full mode: Network — async, does NOT block ready ───── */

    /* Kick off WiFi reconnect and start outbound dispatch immediately.
     * Network-dependent services (feishu, agent, ws, node) are started
     * inside the network_watch thread once the link comes up. */

    /* Outbound dispatch thread — start before network so queued messages
     * are drained even during the connection window. */
    if (agent_task_create(outbound_dispatch_task, "outbound",
            AGENT_OUTBOUND_STACK, NULL,
            AGENT_OUTBOUND_PRIO)
        != OK) {
        syslog(LOG_ERR, "[%s] Failed to start outbound dispatch thread\n", TAG);
        return -1;
    }
    BOOT_LOG(&t0, "P5", "outbound dispatch thread started");

    /* Cron + heartbeat don't need network */
    cron_service_start();
    heartbeat_start();
    BOOT_LOG(&t0, "P5", "cron + heartbeat started");

#ifdef CONFIG_AI_AGENT_LVGL_UI
    if (lvgl_ui_channel_start() != OK)
        syslog(LOG_WARNING, "[%s] lvgl_ui_channel_start failed\n", TAG);
    BOOT_LOG(&t0, "P5", "lvgl_ui_channel started");
#endif

    /* Network watcher thread: reconnect + wait + start net services */
    if (agent_task_create(network_watch_task, "net_watch",
            AGENT_OUTBOUND_STACK, NULL,
            AGENT_OUTBOUND_PRIO)
        != OK) {
        syslog(LOG_WARNING, "[%s] Failed to start network_watch thread\n", TAG);
    }
    BOOT_LOG(&t0, "P5", "network_watch thread started (async)");

phase6_cli:
    /* ── Phase 6: CLI thread — only in explicit foreground console mode ── */
    if (console_enabled) {
        int rc = nsh_commands_start();
        BOOT_LOG_RC(&t0, "P6", "nsh_commands_start", rc);
    } else {
        BOOT_LOG(&t0, "P6", "console disabled");
    }

    syslog(LOG_INFO, "[%s] [boot +%ldms] AI Agent ready. Type 'help' in NSH for commands.\n",
        TAG, boot_ms(&t0));

    /* Block main thread until shutdown is requested */
    while (!g_shutdown_requested) {
        sleep(1);
    }

    g_agent_stopping = true;

    syslog(LOG_INFO, "[%s] Shutdown requested — stopping services...\n", TAG);

    /* Wake all threads blocked on message bus before stopping services */
    message_bus_wakeup();

    /* ── Graceful teardown (reverse of startup order) ──────── */

    /* Phase 5 services (network-dependent) */
#ifdef CONFIG_AI_AGENT_WEIXIN
    weixin_channel_stop();
#endif
#ifdef CONFIG_AI_AGENT_XIAOZHI
    xiaozhi_channel_stop();
#endif
#ifdef CONFIG_AI_AGENT_NODE
    node_client_stop();
#endif
#ifdef CONFIG_AI_AGENT_MQTT
    mqtt_channel_stop();
#endif
    ws_server_stop();
    /* feishu_bot and agent_loop have no _stop(); they will exit
     * naturally once their blocking I/O returns an error after
     * the network sockets are closed below, or they can check
     * agent_shutdown_requested() in their loops. */

#ifdef CONFIG_AI_AGENT_LVGL_UI
    lvgl_ui_channel_stop();
#endif

    /* Phase 5 services (non-network) */
    cron_service_stop();
    heartbeat_stop();

    /* Give threads a moment to notice and exit */
    usleep(500 * 1000);

    /* Cleanup — reverse order of init */
    tool_media_cleanup();
#ifdef CONFIG_AI_AGENT_MCP
    mcp_bridge_cleanup();
#endif
    tool_guard_cleanup();
    tool_registry_cleanup();
    llm_cache_cleanup();
    vela_tls_pool_cleanup();
    message_bus_destroy();

    syslog(LOG_INFO, "[%s] Shutdown complete.\n", TAG);

    g_agent_running = false;
    g_agent_stopping = false;

    return 0;
}

static int ai_agent_daemon_main(int argc, char* argv[])
{
    (void)argc;

    bool full_services = argc >= 2 && strcmp(argv[1], "--full") == 0;
    return ai_agent_run(false, full_services);
}

static int ai_agent_start_background(bool full_services)
{
    posix_spawnattr_t attr;
    char* argv_safe[] = { "ai_agentd", NULL };
    char* argv_full[] = { "ai_agentd", "--full", NULL };
    char** spawn_argv = full_services ? argv_full : argv_safe;
    int ret;

    if (g_agent_running) {
        printf("ai_agent: already %s\n",
            g_agent_stopping ? "stopping" : "running");
        return OK;
    }

    ret = posix_spawnattr_init(&attr);
    if (ret != OK) {
        printf("ai_agent: failed to init spawn attrs: %d\n", ret);
        return ERROR;
    }

    ret = posix_spawnattr_setpriority(&attr, AI_AGENT_DAEMON_PRIORITY);
    if (ret == OK) {
        ret = posix_spawnattr_setstacksize(&attr,
            CONFIG_EXAMPLES_AI_AGENT_VELA_STACKSIZE);
    }
    if (ret != OK) {
        printf("ai_agent: failed to set spawn attrs: %d\n", ret);
        posix_spawnattr_destroy(&attr);
        return ERROR;
    }

    ret = task_spawn("ai_agentd", ai_agent_daemon_main, NULL, &attr,
        spawn_argv, NULL);

    posix_spawnattr_destroy(&attr);

    if (ret < 0) {
        printf("ai_agent: failed to start daemon: %d\n", ret);
        return ERROR;
    }

    printf("ai_agent: starting in %s background mode (pid=%d)\n",
        full_services ? "full" : "adb-safe", ret);
    printf("ai_agent: use 'ai_agent set_llm <preset> <key>' and 'ai_agent ask_llm <text>'\n");
    fflush(stdout);
    return OK;
}

int ai_agent_main(int argc, char* argv[])
{
    const char* cmd = argc >= 2 ? argv[1] : "help";

    if (strcmp(cmd, "start") == 0) {
        printf("ai_agent: background start is disabled on ADB shell.\n");
        printf("ai_agent: use 'ai_agent ask <text>' for local hardware requests.\n");
        printf("ai_agent: use 'ai_agent ask_llm <text>' after network is ready.\n");
        printf("ai_agent: use 'ai_agent env --auto-led' without network.\n");
        return OK;
    }

    if (strcmp(cmd, "start_full") == 0) {
        return ai_agent_start_background(true);
    }

    if (strcmp(cmd, "console") == 0) {
        if (g_agent_running) {
            printf("ai_agent: already %s; stop it before console mode\n",
                g_agent_stopping ? "stopping" : "running");
            return OK;
        }

        printf("ai_agent: starting foreground console; type 'quit' to exit\n");
        return ai_agent_run(true, true);
    }

    if (strcmp(cmd, "status") == 0) {
        agent_print_status();
        return OK;
    }

    if (strcmp(cmd, "stop") == 0 || strcmp(cmd, "quit") == 0) {
        if (!g_agent_running) {
            printf("ai_agent: stopped\n");
            return OK;
        }

        agent_request_shutdown();
        printf("ai_agent: stop requested\n");
        return OK;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "-h") == 0 ||
        strcmp(cmd, "--help") == 0) {
        agent_usage();
        return OK;
    }

    if (strcmp(cmd, "env") == 0 || strcmp(cmd, "diagnose") == 0) {
        return ai_agent_run_env(argc, argv);
    }

    if (strcmp(cmd, "smart_env") == 0 || strcmp(cmd, "env_llm") == 0) {
        char* smart_argv[] = {
            "ai_agent",
            "ask_llm",
            "自动处理环境",
            NULL
        };
        if (ai_agent_prepare_direct_command(cmd) != OK) {
            return ERROR;
        }
        return ai_agent_run_smart_env_llm(3, smart_argv, true);
    }

    if (strcmp(cmd, "ask") == 0) {
        return ai_agent_run_local_env_from_ask(argc, argv);
    }

    if (strcmp(cmd, "ask_llm") == 0) {
        char user_text[256];

        if (ai_agent_prepare_direct_command(cmd) != OK) {
            return ERROR;
        }

        ai_agent_join_user_text(argc, argv, 2, user_text, sizeof(user_text));
#ifdef CONFIG_IR_SCENE_MANAGER
        {
            bool handled;
            int aircon_rc = ai_agent_run_aircon_direct(user_text, &handled);
            if (handled) return aircon_rc;
        }
#endif
        if (ai_agent_is_smart_env_request(user_text)) {
            /* Text ask_llm: still require explicit permission wording. */
            return ai_agent_run_smart_env_llm(argc, argv, false);
        }

        return ai_agent_run_plain_llm(argc, argv);
    }

    if (nsh_commands_init() != OK) {
        printf("ai_agent: failed to initialize command handlers\n");
        return ERROR;
    }
    config_store_init();
    llm_proxy_init();
    llm_router_init();

    if (ai_agent_prepare_direct_command(cmd) != OK) {
        return ERROR;
    }

    if (strcmp(cmd, "voice_start") == 0) {
        return ai_agent_run_voice_start_direct();
    }

    if (strcmp(cmd, "voice_stop") == 0) {
        return ai_agent_run_voice_stop_direct();
    }

    if (argc >= 2) {
        char* direct_argv[AI_AGENT_DIRECT_MAX_ARGS];
        int direct_argc = argc - 1;

        if (direct_argc > AI_AGENT_DIRECT_MAX_ARGS) {
            direct_argc = AI_AGENT_DIRECT_MAX_ARGS;
        }

        for (int i = 0; i < direct_argc; i++) {
            direct_argv[i] = argv[i + 1];
        }

        return nsh_commands_dispatch(direct_argc, direct_argv);
    }

    printf("ai_agent: unknown command '%s'\n", cmd);
    agent_usage();
    return ERROR;
}
