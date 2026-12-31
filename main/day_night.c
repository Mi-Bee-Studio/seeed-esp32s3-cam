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

#include "day_night.h"

#if CONFIG_MIBEE_DAY_NIGHT_AUTO

#include "camera_driver.h"
#include "config_manager.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "frame_broadcaster.h"
#include "flash_led.h"     /* IR 补光联动（2026-11-09，GPIO5） */
#include "jpeg_decoder.h"
#include <string.h>

static const char *TAG = "day_night";

/* 判定参数（0-255 luma 尺度）。迟滞死带 40/65 防黄昏抖动；
 * 连续 2 次同向采样才切换（10s 周期 → ~20s 确认）。 */
#define DN_SAMPLE_PERIOD_S   10
#define DN_DARK_LUMA         40
#define DN_BRIGHT_LUMA       65
/* IR 补光激活期间的亮阈值：点亮后画面回授会顶过常规 65（判暗→IR 亮→
 * luma 升→判亮→IR 灭→luma 降→自锁振荡）。实测（2026-11-09，本板 OV5640 +
 * 2×940nm 并联各串 220Ω ≈18mA）：暗场景 31 → IR 点亮 124，故 110 不够、
 * 定 160——IR 回授过不了这档，真白天环境光轻松越过。
 * 已知边界：极近反光面把 IR 回授顶到 >160 的场景会锁在黑白+IR（画面可用，
 * 手动 day_night_mode=0 可退出）。 */
#define DN_IR_BRIGHT_LUMA    160
#define DN_CONFIRM_SAMPLES   2

/* 环境光探针（2026-12-08）：黑白 + IR 点亮时画面 luma 恒在 ~110，永远落在
 * [DARK 40, IR_BRIGHT 160] 死带里——白天也无从判亮，实测 2026-12-07 16:02
 * 切黑白后锁死 21 小时（整夜 + 整个白天），IR 灯一直亮。修法：黑白期间每
 * DN_PROBE_PERIOD_S 关 IR 1.2s 采一次"纯环境光"，越过亮阈值就切彩色；
 * 否则恢复 IR。首次探针在启动后 DN_PROBE_FIRST_S 内完成（重启即自纠）。 */
#define DN_PROBE_FIRST_S     30
#define DN_PROBE_PERIOD_S    600
#define DN_PROBE_SETTLE_MAX_MS 8000   /* 等 10 个 IR-off 新帧的上限（2fps 时 5s） */
/* hold 日志降频：每 10s 一条 → 每 60s 一条（日志环 96KB 原本约 6h 被冲掉） */
#define DN_HOLD_LOG_EVERY    6

/* 1/8 解码输出缓冲上限：UXGA(1600x1200)/8 = 200x150x3 = 90KB */
#define DN_RGB_MAX_BYTES     (96u * 1024u)

static struct {
    bool          started;
    bool          bw_supported;    /* 支持度探测结果（未知=true，失败后置否） */
    bool          probed;
    dn_effective_t effective;
    bool          applied_by_auto; /* 自动模式曾施加特效（退出时需恢复彩色） */
    int           luma;
    uint32_t      samples;
    uint32_t      switches;
    int           confirm_cnt;     /* 同向确认计数（负=暗向，正=亮向） */
    TickType_t    probe_due;       /* 下一次环境光探针的刻度（0=未排期） */
    uint32_t      probe_total;     /* 探针执行次数 */
    uint32_t      probe_bright;    /* 探针判亮次数 */
    /* 解码工作区（PSRAM，惰性分配） */
    uint8_t      *rgb;
    size_t        rgb_cap;
    uint8_t      *tjpgd_ws;
} s_dn;

/* 从广播器缓存帧取 1/8 缩放平均 luma；
 * 失败返回 -2 无帧 / -3 info 失败 / -4 超上限 / -5 分配失败 / -6 解码失败 */
static int sample_luma(void)
{
    frame_msg_t msg = {0};
    if (!fbroadcast_get_latest(&msg) || !msg.fb) {
        return -2;
    }

    esp_jpeg_image_output_t info = {};
    esp_jpeg_image_cfg_t dec = {};
    dec.indata = msg.fb->data;
    dec.indata_size = (uint32_t)msg.fb->len;
    dec.out_format = JPEG_IMAGE_FORMAT_RGB888;
    dec.out_scale = JPEG_IMAGE_SCALE_1_8;
    if (esp_jpeg_get_image_info(&dec, &info) != ESP_OK) {
        fbroadcast_release(&msg);
        return -3;
    }
    /* esp_jpeg_get_image_info 的 info 路径 width/height 未除 scale、
     * 唯独 output_len 已按 scale 换算——以 output_len 为准（解码器源码
     * jpeg_decoder.c:155-159 实证）。 */
    size_t need = info.output_len;
    if (need > DN_RGB_MAX_BYTES) {
        fbroadcast_release(&msg);
        return -4;
    }
    if (s_dn.rgb_cap < need) {
        free(s_dn.rgb);
        s_dn.rgb = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
        s_dn.rgb_cap = s_dn.rgb ? need : 0;
        if (!s_dn.rgb) {
            fbroadcast_release(&msg);
            return -5;
        }
    }
    if (!s_dn.tjpgd_ws) {
        s_dn.tjpgd_ws = (uint8_t *)heap_caps_malloc(3100 + 512, MALLOC_CAP_SPIRAM);
        if (!s_dn.tjpgd_ws) {
            fbroadcast_release(&msg);
            return -5;
        }
    }
    dec.outbuf = s_dn.rgb;
    dec.outbuf_size = (uint32_t)s_dn.rgb_cap;
    dec.advanced.working_buffer = s_dn.tjpgd_ws;
    dec.advanced.working_buffer_size = 3100 + 512;

    esp_err_t err = esp_jpeg_decode(&dec, &info);
    fbroadcast_release(&msg);      /* 像素已在我们缓冲里，立刻归还帧 */
    if (err != ESP_OK) return -6;

    /* 平均 luma：Y ≈ (77R + 150G + 29B) >> 8（整数近似 BT.601） */
    const uint8_t *p = s_dn.rgb;
    uint32_t acc = 0;
    size_t n = info.output_len / 3;
    for (size_t i = 0; i < n; i++, p += 3) {
        acc += (uint32_t)p[0] * 77 + (uint32_t)p[1] * 150 + (uint32_t)p[2] * 29;
    }
    return (int)(acc >> 8) / (n > 0 ? n : 1);
}

/* 等到广播器至少前进 count 个新帧（seq 单调）。超时返回 false。
 * 用途：探针必须在 **IR 关掉之后拍的新帧** 上测光。 */
static bool wait_frames_after(uint32_t from_seq, uint32_t count, int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 50) {
        frame_msg_t msg = {0};
        if (fbroadcast_get_latest(&msg) && msg.fb) {
            uint32_t seq = msg.fb->seq;
            fbroadcast_release(&msg);
            if (seq >= from_seq + count) return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

/* 关 IR 采一次纯环境光；返回 luma（<0 采样失败）。采样失败也会恢复 IR。
 * 2026-12-09 修复：旧实现固定睡 1.2s 后取"最新帧"——但那仍是 IR 亮着时
 * 拍的缓存帧（探针 luma 恒 ≈ IR 开灯亮度 110-125），于是夜里每 10min 就
 * 在 彩色→黑白 之间来回振荡（23:44 probe=111 → 20s 后 luma=4 回黑白）。
 * 现在先记下 seq，关 IR 后等 10 个新帧（AEC 在 IR-off 画面收敛）再测。 */
static int probe_ambient(void)
{
    uint32_t seq0 = 0;
    frame_msg_t msg = {0};
    if (fbroadcast_get_latest(&msg) && msg.fb) {
        seq0 = msg.fb->seq;
        fbroadcast_release(&msg);
    }
    flash_led_set_brightness(0);
    bool fresh = wait_frames_after(seq0, 10, DN_PROBE_SETTLE_MAX_MS);
    int luma = sample_luma();
    s_dn.probe_total++;
    ESP_LOGI(TAG, "ambient probe (IR off): luma=%d thr=%d fresh=%d", luma,
             DN_BRIGHT_LUMA, fresh);
    /* 没等到 IR-off 新帧 = 读数是 IR 照亮时的旧帧，不可信：只有极高亮度
     * （>150，真日光过曝级别）才敢判亮，否则维持黑白并恢复 IR。
     * 2026-12-11 17:36 实测 fresh=0 + luma=105 误切彩色一次。 */
    if (fresh ? (luma > DN_BRIGHT_LUMA) : (luma > 150)) {
        s_dn.probe_bright++;
        return luma;                                  /* 调用方切彩色，IR 保持灭 */
    }
    flash_led_set_brightness(config_get()->ir_brightness);
    return luma;
}

static void apply_effect(dn_effective_t eff)
{
    esp_err_t ret = camera_set_day_night(eff == DN_EFFECT_BW ? 1 : 0);
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        if (s_dn.bw_supported) {
            ESP_LOGW(TAG, "sensor lacks grayscale effect — auto mode degrades to color");
        }
        s_dn.bw_supported = false;
        s_dn.effective = DN_EFFECT_COLOR;
        s_dn.applied_by_auto = false;
        return;
    }
    s_dn.probed = true;
    s_dn.bw_supported = true;
    s_dn.effective = eff;
    s_dn.applied_by_auto = true;
    s_dn.switches++;
    ESP_LOGI(TAG, "auto switch -> %s (luma=%d)",
             eff == DN_EFFECT_BW ? "BW" : "color", s_dn.luma);
}

static void dn_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "sampler started (period=%us dark<%d bright>%d confirm=%d)",
             DN_SAMPLE_PERIOD_S, DN_DARK_LUMA, DN_BRIGHT_LUMA, DN_CONFIRM_SAMPLES);
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(DN_SAMPLE_PERIOD_S * 1000));
        const cam_config_t *cfg = config_get();
        if (cfg->day_night_mode != 2) {
            /* 手动模式：退出自动时按用户配置的模式恢复一次（仅当自动曾动过
             * 特效；恢复目标 = 当前手动值——用户要黑白就还他黑白，2026-09-10
             * 实测曾硬编码彩色覆盖过用户的 mode=1） */
            if (s_dn.applied_by_auto) {
                camera_set_day_night(cfg->day_night_mode);
                flash_led_off();   /* 自动引擎释放 IR 补光（mode 0/1 = /api/led 手动接管） */
                s_dn.applied_by_auto = false;
                s_dn.effective = (cfg->day_night_mode == 1) ? DN_EFFECT_BW
                                                            : DN_EFFECT_COLOR;
                s_dn.confirm_cnt = 0;
                ESP_LOGI(TAG, "manual mode — auto effect restored to mode %u",
                         cfg->day_night_mode);
            }
            continue;
        }
        int luma = sample_luma();
        if (luma < 0) {
            ESP_LOGW(TAG, "sample failed: stage=%d", luma);
            continue;
        }
        s_dn.luma = luma;
        s_dn.samples++;

        /* 黑白期间周期探环境光（IR 回授把亮阈值顶到 160，常规采样永远判不出白天） */
        if (s_dn.effective == DN_EFFECT_BW && flash_led_is_on()) {
            TickType_t now = xTaskGetTickCount();
            if (s_dn.probe_due == 0) {
                s_dn.probe_due = now + pdMS_TO_TICKS(DN_PROBE_FIRST_S * 1000);
            }
            if ((int32_t)(now - s_dn.probe_due) >= 0) {
                s_dn.probe_due = now + pdMS_TO_TICKS(DN_PROBE_PERIOD_S * 1000);
                int amb = probe_ambient();
                if (amb > DN_BRIGHT_LUMA) {
                    s_dn.luma = amb;
                    s_dn.confirm_cnt = 0;
                    apply_effect(DN_EFFECT_COLOR);
                    flash_led_set_brightness(0);
                    continue;   /* 本周期已定案，跳过常规判定 */
                }
            }
        }

        /* 迟滞 + 确认计数：暗向累计 -N、亮向累计 +N 才切换（IR 激活时亮阈值抬档防回授） */
        const bool ir_on = flash_led_is_on();
        /* IR 灭（彩色）时没有回授风险，暗门槛直接用亮阈值：否则 luma 落在
         * [40,65] 死带会停在"彩色 + IR 灭"的又暗又糊画面（2026-12-11 现场：
         * luma=41 保持彩色）。IR 亮时仍守 40/160 迟滞，由环境光探针判白天。 */
        const int dark_thr = ir_on ? DN_DARK_LUMA : DN_BRIGHT_LUMA;
        const int bright_thr = ir_on ? DN_IR_BRIGHT_LUMA : DN_BRIGHT_LUMA;
        if (luma < dark_thr) {
            s_dn.confirm_cnt = (s_dn.confirm_cnt > 0) ? -1 : s_dn.confirm_cnt - 1;
        } else if (luma > bright_thr) {
            s_dn.confirm_cnt = (s_dn.confirm_cnt < 0) ? 1 : s_dn.confirm_cnt + 1;
        } else {
            s_dn.confirm_cnt = 0;      /* 死带内保持 */
        }

        dn_effective_t want = s_dn.effective;
        if (s_dn.confirm_cnt <= -DN_CONFIRM_SAMPLES) {
            want = DN_EFFECT_BW;
            s_dn.confirm_cnt = 0;
        } else if (s_dn.confirm_cnt >= DN_CONFIRM_SAMPLES) {
            want = DN_EFFECT_COLOR;
            s_dn.confirm_cnt = 0;
        }
        if (want != s_dn.effective || !s_dn.probed) {
            apply_effect(want);
        } else if ((s_dn.samples % DN_HOLD_LOG_EVERY) == 0) {
            ESP_LOGI(TAG, "luma=%d hold %s", luma,
                     s_dn.effective == DN_EFFECT_BW ? "BW" : "color");
        }

        /* 自动模式拥有 IR 补光：每周期重申——判暗按配置档位（ir_brightness，
         * 契约 v2.3）亮灯、判亮熄灯（手动 /api/led 本模式下存活 ≤1 周期）。
         * 传感器不支持 grayscale 时 effective 恒 COLOR → 补光保持灭（同降级）。 */
        flash_led_set_brightness(
            s_dn.effective == DN_EFFECT_BW ? config_get()->ir_brightness : 0);
    }
}

esp_err_t day_night_start(void)
{
    if (s_dn.started) return ESP_OK;
    s_dn.bw_supported = true;      /* 乐观初值，首 apply 探测校正 */
    if (xTaskCreate(dn_task, "day_night", 4096, NULL, 2, NULL) != pdPASS) {
        return ESP_FAIL;
    }
    s_dn.started = true;
    return ESP_OK;
}

void day_night_get_state(day_night_state_t *out)
{
    if (!out) return;
    out->configured = config_get()->day_night_mode;
    out->effective = s_dn.effective;
    out->bw_supported = s_dn.bw_supported;
    out->luma = s_dn.samples ? s_dn.luma : -1;
    out->samples = s_dn.samples;
    out->switches = s_dn.switches;
    out->probe_total = s_dn.probe_total;
    out->probe_bright = s_dn.probe_bright;
}

#else /* !CONFIG_MIBEE_DAY_NIGHT_AUTO */

esp_err_t day_night_start(void) { return ESP_OK; }
void day_night_get_state(day_night_state_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->configured = config_get()->day_night_mode;
    out->effective = DN_EFFECT_COLOR;
    out->bw_supported = false;
    out->luma = -1;
    out->probe_total = 0;
    out->probe_bright = 0;
}

#endif /* CONFIG_MIBEE_DAY_NIGHT_AUTO */
