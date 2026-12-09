/*
 * Copyright (C) 2024 MiBee Cam Authors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "log_upload.h"

#include "config_manager.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_heap_caps.h"
#include "day_night.h"
#include "mjpeg_streamer.h"
#include "rtsp_server.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "log_up";

/* ---- RAM 日志环（PSRAM）------------------------------------------ */

#define RING_SIZE (96u * 1024u)
/* 单行上限：日志钩子在任意任务上下文调用，临时缓冲**不能走栈**——
 * 2026-12-04 曾改成 `char tmp[512]` 栈缓冲，结果 FreeRTOS 定时器任务
 * （Tmr Svc，CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=2048B）打印
 * `Retry N (network failures: …)` 时栈溢出，踩坏就绪链表 →
 * `prvSelectHighestPriorityTaskSMP tasks.c:3642 (xTaskScheduled == 1)`
 * 每日 02:00 AP 重启后必崩 3 连（2026-12-05/06/07 各 3 次，全部发生在
 * 该行日志后 7ms 内）。教训：**vprintf 钩子等于给全系统每个任务加栈开销，
 * 必须按最小栈任务（2KB）预算**。现改为 PSRAM 静态缓冲 + 0 超时互斥：
 * 拿不到锁就丢这一行（控制台不受影响），既不占栈也不抖动堆。 */
#define RING_LINE_MAX 512u
static char *s_ring = NULL;
static char *s_line = NULL;         /* 共享行缓冲（PSRAM，不占任何任务栈） */
static SemaphoreHandle_t s_line_mtx = NULL;
static size_t s_ring_head = 0;      /* 写入位置 */
static size_t s_ring_used = 0;      /* 有效数据（≤RING_SIZE） */
static size_t s_ring_total = 0;     /* 累计写入字节（饱和，用于判断回绕） */
static vprintf_like_t s_orig_vprintf = NULL;

/* ---- 增量上传游标与退避（2026-12-09 资源预算版）--------------------
 * 每次只上传"上次成功之后"的新增日志：不重复、不丢（超出 96KB 环容量
 * 的最旧部分自然丢弃）。失败不前进游标，下轮自动重发。
 * 周期默认 10min，连续失败指数退避到 60min 封顶。 */
#define LOG_UPLOAD_PERIOD_S      600u
#define LOG_UPLOAD_MAX_FAILBACK 3u
#define LOG_UPLOAD_RAW_CAP       (32u * 1024u)  /* 单次最多上传的原始日志字节 */
static size_t   s_uploaded_total = 0;
static uint32_t s_fail_streak    = 0;

/* ---- Warm（重要事件）层：分层保留策略（2026-12-09）------------------
 *   Hot   96KB PSRAM 环   全部日志；随时可丢；断电即失
 *   Warm  16 条 NVS      重要事件（崩溃/断路器/WiFi 转变/昼夜切换/OTA/SD）；
 *                        跨重启与断网保留；**确认上传后**才前进游标
 *   Cold  8 条 NVS/5min  周期状态快照（heap/temp）
 * 钩子只做分类 + memcpy（它可能跑在 2KB 定时器任务甚至 panic 路径），
 * NVS 落盘一律由 health 任务在安全上下文完成：限频 60s、单条 ≤160B、
 * 只有新事件才写 → flash 磨损与缓存停顿有硬上限。 */
#define WARM_NS            "cam_evt"
#define WARM_RING          16
#define WARM_LINE          160
#define WARM_PERSIST_MIN_S 60
static char     *s_warm = NULL;            /* WARM_RING * WARM_LINE（PSRAM） */
static uint32_t  s_warm_seq = 0;           /* 本机累计条目（NVS "eseq" 为持久刻度） */
static uint32_t  s_warm_persisted = 0;     /* 已落 NVS 的 seq */
static uint32_t  s_warm_uploaded = 0;      /* 已确认上传的 seq（NVS "eupl"） */
static int64_t   s_warm_last_save_us = 0;

/* 有界子串查找（日志行不一定以 NUL 结尾于 len 处） */
static bool line_contains(const char *line, size_t len, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0 || len < n) return false;
    for (size_t i = 0; i + n <= len; i++) {
        if (memcmp(line + i, needle, n) == 0) return true;
    }
    return false;
}

/* 重要性分类：只有这些进 Warm 层，其余（day_night hold、SD 重挂载错误、
 * WiFi 重试、httpd 404…）只留在可丢弃的 Hot 环里。 */
static bool line_is_important(const char *line, size_t len)
{
    static const char *const pats[] = {
        "assert failed", "Guru Meditation", "Backtrace:",
        "Stack canary watchpoint", "abort() was called",
        "Task watchdog got triggered",
        "crash_brk:", "SELF-HEAL",
        "auto switch ->",                 /* day_night 状态切换 */
        "WiFi connected to", "WiFi disconnected, retrying",
        "SD card init failed",
        "OTA ", "ota_updater",
        "Capture tasks did not signal exit",
    };
    for (size_t i = 0; i < sizeof(pats) / sizeof(pats[0]); i++) {
        if (line_contains(line, len, pats[i])) return true;
    }
    return false;
}

/* IDF v6：esp_log_set_vprintf 的钩子签名是 vprintf_like_t
 * (int (*)(const char*, va_list))——返回写入字符数。 */

static int ring_tee_vprintf(const char *fmt, va_list args)
{
    /* 先交原处理器（控制台照常输出），再把同内容追加进环 */
    int ret = 0;
    if (s_orig_vprintf) {
        va_list copy;
        va_copy(copy, args);
        ret = s_orig_vprintf(fmt, copy);
        va_end(copy);
    }

    if (s_ring && s_line && s_line_mtx &&
        xSemaphoreTake(s_line_mtx, 0) == pdTRUE) {
        /* 共享缓冲 + 单次 vsnprintf：不碰堆、不占栈；两核并发时串行化。 */
        va_list copy2;
        va_copy(copy2, args);
        int n = vsnprintf(s_line, RING_LINE_MAX, fmt, copy2);
        va_end(copy2);
        if (n > 0) {
            size_t len = (size_t)n;
            if (len >= RING_LINE_MAX) len = RING_LINE_MAX - 1;   /* 超长行截断 */
            /* 追加到环（顺序写，满后从头覆盖） */
            for (size_t i = 0; i < len; i++) {
                s_ring[s_ring_head] = s_line[i];
                s_ring_head = (s_ring_head + 1) % RING_SIZE;
            }
            if (len > (size_t)-1 - s_ring_total) {
                s_ring_total = (size_t)-1;               /* 饱和，防溢出 */
            } else {
                s_ring_total += len;
            }
            s_ring_used = (s_ring_total < RING_SIZE) ? s_ring_total : RING_SIZE;

            /* Warm 分类：只 memcpy，绝不在此写 flash（任意任务/panic 上下文） */
            if (s_warm && line_is_important(s_line, len)) {
                char *slot = s_warm + (size_t)(s_warm_seq % WARM_RING) * WARM_LINE;
                size_t cl = len < WARM_LINE - 1 ? len : WARM_LINE - 1;
                memcpy(slot, s_line, cl);
                slot[cl] = '\0';
                s_warm_seq++;
            }
        }
        xSemaphoreGive(s_line_mtx);
    }
    return ret;
}

bool log_upload_ring_init(void)
{
    if (s_ring) return true;
    s_ring = (char *)heap_caps_calloc(1, RING_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        s_ring = (char *)heap_caps_calloc(1, RING_SIZE, MALLOC_CAP_8BIT);
    }
    if (!s_ring) {
        ESP_LOGE(TAG, "ring alloc failed (96KB)");
        return false;
    }
    s_line = (char *)heap_caps_malloc(RING_LINE_MAX, MALLOC_CAP_SPIRAM);
    if (!s_line) {
        s_line = (char *)heap_caps_malloc(RING_LINE_MAX, MALLOC_CAP_8BIT);
    }
    if (!s_line) {
        ESP_LOGE(TAG, "line buffer alloc failed (512B)");
        return false;
    }
    s_line_mtx = xSemaphoreCreateMutex();
    if (!s_line_mtx) {
        ESP_LOGE(TAG, "line mutex create failed");
        return false;
    }
    s_warm = (char *)heap_caps_calloc(WARM_RING, WARM_LINE, MALLOC_CAP_SPIRAM);
    if (!s_warm) {
        ESP_LOGW(TAG, "warm ring alloc failed (%uB) — important events stay RAM-only",
                 (unsigned)(WARM_RING * WARM_LINE));
    } else {
        nvs_handle_t h;
        if (nvs_open(WARM_NS, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u32(h, "eseq", &s_warm_seq);
            s_warm_persisted = s_warm_seq;
            nvs_get_u32(h, "eupl", &s_warm_uploaded);
            if (s_warm_uploaded > s_warm_seq) s_warm_uploaded = s_warm_seq;
            nvs_close(h);
        }
        ESP_LOGI(TAG, "warm event layer ready: seq=%lu uploaded=%lu",
                 (unsigned long)s_warm_seq, (unsigned long)s_warm_uploaded);
    }
    s_orig_vprintf = esp_log_set_vprintf(ring_tee_vprintf);
    ESP_LOGI(TAG, "log ring ready (%uKB PSRAM, vprintf tee installed)",
             RING_SIZE / 1024);
    return true;
}

const char *log_upload_ring_data(void) { return s_ring; }
size_t log_upload_ring_size(void) { return RING_SIZE; }
size_t log_upload_ring_used(void) { return s_ring_used; }
size_t log_upload_ring_head(void) { return s_ring_head; }

/* ---- NVS 状态日志（8 条环形，60s/条）------------------------------ */

#define JOURNAL_NS   "cam_brk"
#define JOURNAL_CNT  "j_cnt"
#define JOURNAL_MAX  8
#define JOURNAL_KEYP "j%u"

static void journal_put(const char *rec)
{
    nvs_handle_t h;
    if (nvs_open(JOURNAL_NS, NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t jn = 0;
    nvs_get_u8(h, JOURNAL_CNT, &jn);
    char key[8];
    snprintf(key, sizeof(key), JOURNAL_KEYP, (unsigned)(jn % JOURNAL_MAX));
    nvs_set_str(h, key, rec);
    nvs_set_u8(h, JOURNAL_CNT, (uint8_t)(jn + 1));
    nvs_commit(h);
    nvs_close(h);
}

void log_upload_journal_tick(float chip_temp)
{
    static int64_t last = 0;
    int64_t now = esp_timer_get_time();
    if (now - last < 300 * 1000000LL) return;  /* 5min 节流：flash 写 + commit
                                               * 每 55s 一次是 24x7 的磨损与
                                               * 缓存停顿来源；周期上传已把
                                               * 上下文送到服务器，NVS 只需
                                               * 覆盖"重启前后"的窗口 */
    last = now;

    char rec[160];
    snprintf(rec, sizeof(rec),
             "{\"t\":%.0f,\"heap\":%u,\"psram_l\":%u,\"temp\":%.1f}",
             (double)(now / 1000000LL),
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             chip_temp);
    journal_put(rec);
}

/* ---- 上报客户端 ---------------------------------------------------- */

static volatile bool s_upload_busy = false;

/* JSON 字符串转义追加：剥离 ANSI 色码（ESP 控制台色码污染检索），
 * 转义引号/反斜杠/控制字符。返回写入长度。 */
static size_t vl_escape_append(char *dst, size_t cap, const char *src, size_t srclen)
{
    size_t o = 0;
    int ansi = 0;
    for (size_t i = 0; i < srclen && o + 7 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (ansi) {                       /* ESC [ ... 参数/终结字母 */
            if (c >= 0x40 && c <= 0x7e) ansi = 0;
            continue;
        }
        if (c == 0x1b) { ansi = 1; continue; }
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c == '\r') { }
        else if (c == '\t') { dst[o++] = ' '; }
        else if (c < 0x20) { }
        else dst[o++] = (char)c;
    }
    dst[o] = '\0';
    return o;
}

/* 追加一行 VictoriaLogs jsonline：{"device":..,"fw":..,"kind":..,"_msg":".."} */
static size_t vl_append_line(char *body, size_t cap, size_t blen,
                             const char *fw, const char *kind,
                             const char *msg, size_t msg_len)
{
    static const char *pre = "{\"device\":\"mibee-cam\",\"fw\":\"";
    static const char *mid = "\",\"kind\":\"";
    static const char *msgf = "\",\"_msg\":\"";
    size_t need = strlen(pre) + strlen(fw) * 2 + strlen(mid) + strlen(kind) +
                  strlen(msgf) + msg_len * 2 + 8;
    if (blen + need >= cap) return blen;   /* 容量不足：放弃该行（诊断截断可接受） */
    size_t o = blen;
    o += (size_t)snprintf(body + o, cap - o, "%s", pre);
    o += vl_escape_append(body + o, cap - o, fw, strlen(fw));
    o += (size_t)snprintf(body + o, cap - o, "%s", mid);
    o += vl_escape_append(body + o, cap - o, kind, strlen(kind));
    o += (size_t)snprintf(body + o, cap - o, "%s", msgf);
    o += vl_escape_append(body + o, cap - o, msg, msg_len);
    o += (size_t)snprintf(body + o, cap - o, "\"}\n");
    return o;
}

static void upload_task(void *arg)
{
    char *event = (char *)arg;   /* NULL = boot report；否则事件名 */

    const cam_config_t *cfg = config_get();
    if (!cfg->log_upload_en || cfg->log_upload_url[0] == '\0') {
        free(event);
        s_upload_busy = false;
        vTaskDelete(NULL);
        return;
    }

    /* 开机报告：等 STA 就绪（SAFE 态 AP-only 时 90s 超时放弃——无路由可走） */
    if (!event) {
        int waited = 0;
        while (wifi_get_state() != WIFI_STATE_STA_CONNECTED && waited < 90) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            waited++;
        }
        if (wifi_get_state() != WIFI_STATE_STA_CONNECTED) {
            ESP_LOGW(TAG, "boot report skipped (no STA within 90s — SAFE/AP mode?)");
            free(event);
            s_upload_busy = false;
            vTaskDelete(NULL);
            return;
        }
    }

    /* 组装 JSON 报告：诊断头 + NVS 状态日志全量 + 日志环尾（32KB） */
    nvs_handle_t h = 0;
    nvs_open(JOURNAL_NS, NVS_READONLY, &h);

    esp_reset_reason_t rr = esp_reset_reason();
    /* 断路器计数（cam_brk 命名空间与 crash_breaker 共享） */
    uint8_t cnt = 0, limp = 0, try_lan = 0;
    if (h) {
        nvs_get_u8(h, "cnt", &cnt);
        nvs_get_u8(h, "limp", &limp);
        nvs_get_u8(h, "try_lan", &try_lan);
    }

    /* Warm 条目（跨重启保留）：从 s_warm_uploaded+1 到 eseq，按序拼进 body。
     * 先读刻度，避免上传期间新增条目造成空洞。注意 h 是 cam_brk 的句柄，
     * cam_evt 必须单独打开（2026-12-09 实测：共用句柄导致 warm 行全丢）。 */
    nvs_handle_t hw = 0;
    nvs_open(WARM_NS, NVS_READONLY, &hw);
    uint32_t warm_eseq = 0;
    if (hw) nvs_get_u32(hw, "eseq", &warm_eseq);
    uint32_t warm_newest = 0;   /* 本次实际带上的最大 seq（成功后前进游标） */

    /* 增量窗口：只取上次成功上传之后的部分（按 s_ring_total 累计刻度）。
     * 环已回绕时从最旧可用位置开始；单次上限 RAW_CAP，剩余留到下轮。 */
    size_t raw_from = 0, raw_len = 0;
    char *tail = NULL;
    if (s_ring && event != NULL) {   /* 开机报告时环必为空，跳过 */
        size_t oldest = (s_ring_total > RING_SIZE) ? s_ring_total - RING_SIZE : 0;
        raw_from = s_uploaded_total < oldest ? oldest : s_uploaded_total;
        raw_len = (size_t)(s_ring_total - raw_from);
        if (raw_len > LOG_UPLOAD_RAW_CAP) raw_len = LOG_UPLOAD_RAW_CAP;
        if (raw_len > 0) {
            tail = (char *)heap_caps_malloc(raw_len + 1, MALLOC_CAP_SPIRAM);
            if (tail) {
                /* 与 vprintf 钩子共用行锁：避免拷到写了一半的行。
                 * 钩子是 0 超时取锁，拷贝期间日志行最多被丢弃，不阻塞任务。 */
                if (s_line_mtx && xSemaphoreTake(s_line_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                    size_t start = raw_from % RING_SIZE;
                    for (size_t k = 0; k < raw_len; k++) {
                        tail[k] = s_ring[(start + k) % RING_SIZE];
                    }
                    xSemaphoreGive(s_line_mtx);
                } else {
                    raw_len = 0;
                }
                tail[raw_len] = '\0';
            } else {
                raw_len = 0;
            }
        }
    }

    /* VictoriaLogs jsonline（NDJSON）组装：
     * 行 1 = 诊断报告（结构化字段）；行 2.. = NVS 状态日志逐条；之后 = 日志环逐行 */
    const char *fwv = esp_app_get_description()->version;
    time_t now_t = time(NULL);
    char time_iso[32] = "";
    struct tm tmv;
    if (localtime_r(&now_t, &tmv) && tmv.tm_year > 120) {
        strftime(time_iso, sizeof(time_iso), "%Y-%m-%dT%H:%M:%S%z", &tmv);
    }

    char rep[320];
    int rep_n = snprintf(rep, sizeof(rep),
        "event=%s rst=%d panic_cnt=%u limp=%u try_lan=%u uptime_s=%.0f "
        "heap=%u fs=%u q=%u dn=%u ir_gpio=%u ir_br=%u",
        event ? event : "boot", (int)rr, cnt, limp, try_lan,
        (double)(esp_timer_get_time() / 1000000LL),
        (unsigned)esp_get_free_heap_size(),
        cfg->cam_framesize, cfg->cam_quality, cfg->day_night_mode,
        cfg->ir_gpio, cfg->ir_brightness);

    /* 最坏情况每字节转义成 3 字节（引号/反斜杠），PSRAM 分配不挤内部堆 */
    size_t body_cap = 4096 + raw_len * 3 + 512;
    char *body = (char *)heap_caps_malloc(body_cap, MALLOC_CAP_SPIRAM);
    if (!body) body = (char *)malloc(body_cap);
    size_t blen = 0;
    if (body) {
        /* 行 1：诊断报告（结构化字段 + _msg 摘要） */
        blen += (size_t)snprintf(body + blen, body_cap - blen,
            "{\"_time\":\"%s\",\"_msg\":\"%.*s\",\"device\":\"mibee-cam\","
            "\"fw\":\"%s\",\"rst\":%d,\"panic_cnt\":%u,\"limp\":%u,"
            "\"try_lan\":%u,\"fs\":%u,\"q\":%u,\"dn\":%u,"
            "\"ir_gpio\":%u,\"ir_br\":%u}\n",
            time_iso, rep_n > 0 ? rep_n : 0, rep,
            fwv, (int)rr, cnt, limp, try_lan,
            cfg->cam_framesize, cfg->cam_quality, cfg->day_night_mode,
            cfg->ir_gpio, cfg->ir_brightness);

        /* 行 2：资源/状态快照（与 /metrics 的诊断区同源）——部署后无 USB，
         * 这一行就是随时间序列分析 heap/栈/掉线/昼夜的抓手 */
        {
            day_night_state_t dn = {0};
            day_night_get_state(&dn);
            uint32_t wd = 0, wr = 0;
            wifi_get_diag(&wd, &wr);
            uint32_t mc = 0, mr = 0;
            mjpeg_streamer_get_diag(&mc, &mr);
            int rssi = -1;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
            blen += (size_t)snprintf(body + blen, body_cap - blen,
                "{\"_time\":\"%s\",\"_msg\":\"diag\",\"device\":\"mibee-cam\",\"kind\":\"diag\","
                "\"int_free\":%u,\"int_min\":%u,\"int_blk\":%u,\"psram_free\":%u,"
                "\"rssi\":%d,\"wifi_disc\":%u,\"wifi_retry\":%u,"
                "\"mjpeg_c\":%u,\"mjpeg_r\":%u,\"rtsp_c\":%d,"
                "\"dn\":\"%s\",\"dn_luma\":%d,\"dn_sw\":%u,\"dn_probe\":%u,\"dn_pbr\":%u,"
                "\"tmr_hwm\":%u}\n",
                time_iso,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                rssi, (unsigned)wd, (unsigned)wr,
                (unsigned)mc, (unsigned)mr, rtsp_server_client_count(),
                dn.effective == DN_EFFECT_BW ? "bw" : "color",
                dn.luma, (unsigned)dn.switches,
                (unsigned)dn.probe_total, (unsigned)dn.probe_bright,
                (unsigned)uxTaskGetStackHighWaterMark(xTaskGetHandle("Tmr Svc")));
        }

        /* 行 3..：NVS 状态日志逐条（仅开机报告：它跨越重启保留上一次的
         * 上下文；周期上传不发，避免同一批记录每 10 分钟重复入库） */
        if (h && event == NULL) {
            uint8_t jn = 0;
            nvs_get_u8(h, JOURNAL_CNT, &jn);
            uint8_t base = (uint8_t)(jn > JOURNAL_MAX ? jn - JOURNAL_MAX : 0);
            for (uint8_t i = base; i < jn && blen < body_cap - 256; i++) {
                char key[8];
                snprintf(key, sizeof(key), JOURNAL_KEYP, (unsigned)(i % JOURNAL_MAX));
                size_t rl = 0;
                nvs_get_str(h, key, NULL, &rl);
                if (rl == 0) continue;
                char *rec = (char *)malloc(rl);
                if (!rec) continue;
                if (nvs_get_str(h, key, rec, &rl) == ESP_OK) {
                    blen = vl_append_line(body, body_cap, blen, fwv,
                                          "journal", rec, rl);
                }
                free(rec);
            }
        }

        /* 行：Warm 重要事件（未确认上传的） */
        if (hw && warm_eseq > s_warm_uploaded) {
            for (uint32_t sq = s_warm_uploaded + 1; sq <= warm_eseq && blen < body_cap - 256; sq++) {
                char key[8], rec[WARM_LINE + 24];
                size_t rl = sizeof(rec);
                snprintf(key, sizeof(key), "e%lu", (unsigned long)(sq % WARM_RING));
                if (nvs_get_str(hw, key, rec, &rl) != ESP_OK) continue;
                unsigned long got = strtoul(rec, NULL, 10);
                if (got != (unsigned long)sq) continue;   /* 被覆盖/不匹配 */
                const char *bar = strchr(rec, '|');
                blen = vl_append_line(body, body_cap, blen, fwv, "warm",
                                      bar ? bar + 1 : rec, bar ? strlen(bar + 1) : rl);
                warm_newest = sq;
            }
        }

        /* 行 ..：RAM 日志环逐行（剥离 ANSI 色码由转义器完成） */
        if (tail) {
            size_t line_start = 0;
            for (size_t i = 0; i < raw_len && blen < body_cap - 256; i++) {
                if (tail[i] == '\n' || i == raw_len - 1) {
                    size_t ll = i - line_start + (tail[i] == '\n' ? 0 : 1);
                    if (ll > 2) {
                        blen = vl_append_line(body, body_cap, blen, fwv,
                                              "log", tail + line_start, ll);
                    }
                    line_start = i + 1;
                }
            }
        }
    }

    /* POST NDJSON 到 VictoriaLogs /insert/jsonline */
    esp_http_client_config_t hc = {
        .url = cfg->log_upload_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&hc);
    if (cli) {
        esp_http_client_set_header(cli, "Content-Type", "application/json");
        esp_err_t err = esp_http_client_open(cli, (int)blen);
        bool ok = false;
        if (err == ESP_OK) {
            ok = (!body || esp_http_client_write(cli, body, blen) == (int)blen);
            int status = esp_http_client_fetch_headers(cli);
            esp_http_client_close(cli);
            if (ok && status >= 0) status = esp_http_client_get_status_code(cli);
            ok = ok && status >= 200 && status < 300;
            if (ok) {
                ESP_LOGI(TAG, "uploaded %uB jsonline to %s (event=%s)",
                         (unsigned)blen, cfg->log_upload_url, event ? event : "boot");
            } else {
                ESP_LOGW(TAG, "upload failed: http %d", status);
            }
        } else {
            ESP_LOGW(TAG, "upload open failed: %s", esp_err_to_name(err));
        }
        if (ok) {
            /* 只有确认送达才前进游标；周期上传的增量不重复发 */
            if (event) s_uploaded_total = raw_from + raw_len;
            if (warm_newest > s_warm_uploaded) {
                nvs_handle_t he;
                if (nvs_open(WARM_NS, NVS_READWRITE, &he) == ESP_OK) {
                    nvs_set_u32(he, "eupl", warm_newest);
                    nvs_commit(he);
                    nvs_close(he);
                    s_warm_uploaded = warm_newest;
                }
            }
            s_fail_streak = 0;
        } else {
            if (s_fail_streak < 8) s_fail_streak++;
        }
        esp_http_client_cleanup(cli);
    }

    free(body);
    free(tail);
    if (hw) nvs_close(hw);
    if (h) nvs_close(h);
    free(event);
    s_upload_busy = false;
    vTaskDelete(NULL);
}

static void spawn_upload(const char *event)
{
    if (s_upload_busy) return;   /* 上一次还在传 */

    /* 核心服务优先（2026-12-09 预算）：上传只是诊断能力，永远不该和
     * 推流/录像抢资源。非开机报告还要求 WiFi 已连（开机报告在任务内
     * 等 STA，因为它要报告"重启前"的上下文）。
     * 门槛：内部堆 12KB 总量 + 5KB 连续块 ≈ 6KB 任务栈 + http 客户端缓冲。 */
    const cam_config_t *cfg = config_get();
    if (!cfg->log_upload_en || cfg->log_upload_url[0] == '\0') return;
    if (event && wifi_get_state() != WIFI_STATE_STA_CONNECTED) return;
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 12 * 1024 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 5 * 1024) {
        ESP_LOGD(TAG, "upload skipped: internal heap tight");
        return;
    }
    s_upload_busy = true;
    char *ev = NULL;
    if (event) {
        ev = strdup(event);
        if (!ev) { s_upload_busy = false; return; }
    }
    if (xTaskCreate(upload_task, "log_up", 6144, ev, 1, NULL) != pdPASS) {
        free(ev);
        s_upload_busy = false;
    }
}

void log_upload_boot_report(void)
{
    spawn_upload(NULL);
}

void log_upload_notify_event(const char *event)
{
    if (event) spawn_upload(event);
}

/* Warm 落盘：由 health 任务每 60s 调用。只在有新重要事件、且距上次写
 * ≥60s 时提交一次；单次最多写 WARM_RING 条。失败不前进刻度（下轮重试）。 */
void log_upload_warm_tick(void)
{
    if (!s_warm || s_warm_seq == s_warm_persisted) return;
    int64_t now = esp_timer_get_time();
    if (now - s_warm_last_save_us < WARM_PERSIST_MIN_S * 1000000LL) return;

    nvs_handle_t h;
    if (nvs_open(WARM_NS, NVS_READWRITE, &h) != ESP_OK) return;

    uint32_t latest = s_warm_seq;
    uint32_t seq = s_warm_persisted;
    /* 落后超过环容量：最旧的已被覆盖，只能从最新-容量开始 */
    if (latest - seq > WARM_RING) seq = latest - WARM_RING;
    bool wrote = false;
    for (; seq < latest; seq++) {
        char rec[WARM_LINE + 24];
        if (xSemaphoreTake(s_line_mtx, pdMS_TO_TICKS(100)) != pdTRUE) break;
        const char *src = s_warm + (size_t)(seq % WARM_RING) * WARM_LINE;
        int n = snprintf(rec, sizeof(rec), "%lu|%s", (unsigned long)(seq + 1), src);
        xSemaphoreGive(s_line_mtx);
        if (n <= 0) continue;
        char key[8];
        snprintf(key, sizeof(key), "e%lu", (unsigned long)((seq + 1) % WARM_RING));
        if (nvs_set_str(h, key, rec) == ESP_OK) wrote = true;
    }
    if (wrote && nvs_set_u32(h, "eseq", latest) == ESP_OK && nvs_commit(h) == ESP_OK) {
        s_warm_persisted = latest;
        s_warm_last_save_us = now;
        ESP_LOGI(TAG, "warm events persisted up to seq %lu", (unsigned long)latest);
    }
    nvs_close(h);
}

/* 周期上传节拍：由 health_monitor 的 60s 循环调用（不新增任务/定时器）。
 * 连续失败指数退避（10 → 20 → 40 → 60min 封顶），成功后复位。 */
void log_upload_periodic_tick(void)
{
    static uint32_t elapsed_s = 0;
    elapsed_s += 60;
    uint32_t shift = s_fail_streak > LOG_UPLOAD_MAX_FAILBACK ? LOG_UPLOAD_MAX_FAILBACK
                                                             : s_fail_streak;
    uint32_t period = LOG_UPLOAD_PERIOD_S << shift;
    if (period > 3600u) period = 3600u;
    if (elapsed_s < period) return;
    elapsed_s = 0;
    spawn_upload("periodic");
}

bool log_upload_manual_upload(void)
{
    spawn_upload("manual");
    return true;
}
