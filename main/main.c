/*
 * MiBee Cam v0.1 — Main application entry point
 *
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
 *
 * Boot sequence:
 *   1. NVS flash
 *   2. Config manager (loads from NVS)
 *   3. Status LED
 *   4. SPIFFS (Web UI assets)
 *   5. SD card storage
 *   5a. Boot-time cleanup of incomplete AVI files
 *   6. Config SD override
 *   7. WiFi (AP or STA)
 *   8. Camera
 *   9. Time sync (NTP, if STA connected)
 *  10. NAS uploader
 *  10a. Frame broadcaster (decouples camera FB consumers)
 *  10b. Audio broadcaster (G.711 frames to RTSP + AVI muxer)
 *  10c. Audio driver (I2S PDM mic init)
 *  11. Video recorder
 *  11a. SD card structured logging (/sdcard/logs/)
 *  12. MJPEG streamer
 *  13. Web server + streamer registration
 *  13a. OTA updater
 *  14. LED update for WiFi state
 *  15. Start recording + audio driver + RTSP server
 *  16. BOOT button monitor (factory reset on 5s hold)
 *  17. Watchdog (30s)
 *  18. SD monitor task (polling 10s)
 *  19. Health monitor task (60s) */

#include <stdio.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_camera.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"

/* Module headers */
#include "config_manager.h"
#include "watchdog.h"
#include "status_led.h"
#include "storage_manager.h"
#include "wifi_manager.h"
#include "time_sync.h"
#include "camera_driver.h"
#include "video_recorder.h"
#include "web_server.h"
#include "at_command.h"
#include "csi_motion.h"
#include "day_night.h"  /* day_night_mode=2 自动模式采样 */
#include "flash_led.h"  /* IR 补光灯 GPIO5（契约 v1.11 /api/led） */
#include "crash_breaker.h" /* PIT-062 自愈：崩溃断路器 + 安全捕获档 */
#include "log_upload.h"    /* PIT-062 远程诊断：日志环 + NVS 状态日志 + 上报 */
#include "wifi_channel_health.h"
#include "mjpeg_streamer.h"
#include "nas_uploader.h"
#include "ota_updater.h"
#include "onvif_port.h"
#include "frame_broadcaster.h"
#include "audio_broadcaster.h"
#include "audio_driver.h"
#include "sd_log.h"
#include "rtsp_server.h"
#include "driver/temperature_sensor.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

static const char *TAG = "main";

static float s_chip_temp = 0.0f;
static bool s_camera_ok = false;

/* 温度传感器句柄 —— 在 app_main 启动序列中提前安装并启用（曾放在健康监控任务里，
 * 且循环先睡 60s 才首读，导致开机后 /api/status 的 chip_temp 长时间为 0）。
 * 量程 20~110°C：默认 10~80°C 档在本机高负载 96~103°C 时已超出测量范围。 */
static temperature_sensor_handle_t s_temp_sensor = NULL;

float get_chip_temp(void) { return s_chip_temp; }

/** @brief 安装并启用温度传感器，立刻读一次（供 /api/status 启动即可用）。
 *  S3 硬件只有固定测量档：[-10,80] / [20,100] / [50,125] / [-30,50]，
 *  请求的区间必须完整落入某一档，跨档会被驱动拒绝（"Out of testing range"）。
 *  本机高负载 96~103°C，故优先选高温档，依次回退。 */
static void chip_temp_init(void)
{
    static const temperature_sensor_config_t candidates[] = {
        TEMPERATURE_SENSOR_CONFIG_DEFAULT(50, 125),
        TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100),
        TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80),
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        s_temp_sensor = NULL;
        if (temperature_sensor_install(&candidates[i], &s_temp_sensor) == ESP_OK &&
            temperature_sensor_enable(s_temp_sensor) == ESP_OK) {
            temperature_sensor_get_celsius(s_temp_sensor, &s_chip_temp);
            ESP_LOGI(TAG, "Temp sensor ready (range %d~%d°C), first read %.1f°C",
                     (int)candidates[i].range_min, (int)candidates[i].range_max, s_chip_temp);
            return;
        }
    }
    ESP_LOGW(TAG, "Temperature sensor init failed — chip_temp stays 0");
}

bool camera_is_available(void) { return s_camera_ok; }

/* Factory-reset: hold BOOT button (GPIO0) for 5 seconds */
#define BOOT_BTN_GPIO    0
#define RESET_HOLD_MS    5000

/**
 * @brief 录像分段完成回调函数
 *
 * 当 video_recorder 完成一个 AVI 分段文件时调用此回调。
 * 将完成的文件路径加入 NAS 上传队列，并触发存储空间清理（循环删除旧文件）,
 * 确保存储空间不会耗尽。
 *
 * @param filepath 完成的分段文件路径
 * @param size     文件大小（字节）
 */
/* ------------------------------------------------------------------ */
/*  Recording segment callback — enqueue for NAS upload               */
/* ------------------------------------------------------------------ */

static void on_segment_complete(const char *filepath, size_t size)
{
    ESP_LOGI(TAG, "Segment complete: %s (%zu bytes)", filepath, size);

    storage_register_file(filepath, size);
    nas_uploader_enqueue(filepath);
    storage_cleanup();
}

/**
 * @brief 初始化 SPIFFS 文件系统
 *
 * 挂载 SPIFFS 分区用于存放 Web 管理界面的静态资源文件（HTML 页面）。
 * 配置最大打开文件数为 8，挂载失败时自动格式化分区。
 * 挂载点为 /spiffs，Web 服务器从此路径提供 UI 页面。
 */
/* ------------------------------------------------------------------ */
/*  SPIFFS mount for Web UI static assets                             */
/* ------------------------------------------------------------------ */

static void init_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path              = "/spiffs",
        .partition_label        = NULL,     /* default SPIFFS partition */
        .max_files              = 8,
        .format_if_mount_failed = true,
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "SPIFFS mounted");
    }
}

/**
 * @brief BOOT 按键监控任务
 *
 * FreeRTOS 任务，持续监测 BOOT 按键（GPIO0）状态。
 * 当检测到按键持续按下超过 5 秒时，执行恢复出厂设置：
 * 重置配置 → LED 显示错误状态 → 延时 2 秒 → 重启设备。
 *
 * @param arg 未使用的任务参数
 */
/* ------------------------------------------------------------------ */
/*  BOOT button monitor task (factory reset on 5 s hold)              */
/* ------------------------------------------------------------------ */

static void boot_button_monitor(void *arg)
{
    gpio_config_t io_conf = {
        .pin_bit_mask  = (1ULL << BOOT_BTN_GPIO),
        .mode          = GPIO_MODE_INPUT,
        .pull_up_en    = GPIO_PULLUP_ENABLE,
        .pull_down_en  = GPIO_PULLDOWN_DISABLE,
        .intr_type     = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    while (1) {
        if (gpio_get_level(BOOT_BTN_GPIO) == 0) {
            int held_ms = 0;
            while (gpio_get_level(BOOT_BTN_GPIO) == 0 && held_ms < RESET_HOLD_MS) {
                vTaskDelay(pdMS_TO_TICKS(100));
                held_ms += 100;
            }
            if (held_ms >= RESET_HOLD_MS) {
                ESP_LOGW(TAG, "BOOT button held 5s — FACTORY RESET");
                config_reset();
                led_set_status(LED_ERROR);
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_restart();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/**
 * @brief SD 卡热插拔监控任务
 *
 * FreeRTOS 任务，每 10 秒轮询一次 SD 卡状态，实现热插拔检测：
 * - 拔出检测：发现 SD 卡移除后立即停止录像，记录之前录像状态用于自动恢复
 * - 插入检测：发现 SD 卡重新插入后自动重新挂载、清理文件，
 *   若之前正在录像则自动恢复录像
 *
 * @param arg 未使用的任务参数
 */
/* ------------------------------------------------------------------ */
/*  SD card monitor task — polls every 10s, handles removal/insertion  */
/* ------------------------------------------------------------------ */

static bool s_was_recording = false;

static void sd_monitor_task(void *arg)
{
    (void)arg;
    bool prev_available = storage_is_available();
    /* 2026-09-04：TWDT 复位后 SD 卡常停在错误总线状态，boot 时
     * sdmmc_card_init 连续 0x107 超时 → storage_check() 永远 FAIL 且无
     * 边沿可触发重挂载。每 60s 慢速重试一次（卡常在数分钟内自行恢复）。 */
    int remount_retry_ticks = 0;
    /* 失败退避阶梯（tick=10s）：60s → 2min → 5min → 10min 封顶。
     * 没插卡时旧实现每 60s 硬试一次，sdmmc 驱动每次刷 2 行 ERROR，
     * 约 3000 行/天，96KB 日志环 5h 就被冲掉（故障现场全没了）。
     * 插卡恢复仍能在 ≤10min 内被发现；成功即回落到 60s 快重试。 */
    int remount_backoff_ticks = 6;

    ESP_LOGI(TAG, "SD monitor started");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));

        bool now_available = (storage_check() == ESP_OK);
        bool just_remounted = false;

        if (!now_available && ++remount_retry_ticks >= remount_backoff_ticks) {
            remount_retry_ticks = 0;
            if (storage_remount() == ESP_OK) {
                now_available = (storage_check() == ESP_OK);
                just_remounted = true;
                remount_backoff_ticks = 6;
            } else if (remount_backoff_ticks < 12) {
                remount_backoff_ticks = 12;
            } else if (remount_backoff_ticks < 30) {
                remount_backoff_ticks = 30;
            } else if (remount_backoff_ticks < 60) {
                remount_backoff_ticks = 60;
            }
            ESP_LOGI(TAG, "SD remount retry: next in %d0s", remount_backoff_ticks);
        } else if (now_available) {
            remount_retry_ticks = 0;
            remount_backoff_ticks = 6;
        }

        if (prev_available && !now_available) {
            /* SD card removed */
            ESP_LOGW(TAG, "SD card removed detected");
            recorder_state_t state = recorder_get_state();
            if (state == RECORDER_RECORDING || state == RECORDER_PAUSED) {
                s_was_recording = true;
                recorder_stop();
                sd_log_pause();
                ESP_LOGW(TAG, "Recording stopped due to SD removal");
            } else if (state == RECORDER_ERROR) {
                /* Recorder already detected SD failure — still mark for auto-resume */
                s_was_recording = true;
            } else {
                s_was_recording = false;
            }
            led_set_status(LED_ERROR);
        }

        if (!prev_available && now_available) {
            /* SD card reinserted (or recovered via periodic retry above) */
            ESP_LOGI(TAG, "SD card reinserted — remounting...");
            if (just_remounted || storage_remount() == ESP_OK) {
                /* Verify SD is actually writable before resuming */
                FILE *tf = fopen("/sdcard/.health", "w");
                if (!tf || fputs("ok\n", tf) < 0 || fclose(tf) != 0) {
                    ESP_LOGW(TAG, "SD write test failed after remount — staying disabled");
                    storage_mark_io_error();
                } else {
                    remove("/sdcard/.health");
                    storage_cleanup();
                    if (s_was_recording) {
                        ESP_LOGI(TAG, "Auto-resuming recording after SD reinsert");
                        recorder_start();
                        sd_log_resume();
                        s_was_recording = false;
                        led_set_status(LED_RUNNING);
                    }
                }
            }
        }

        prev_available = now_available;
    }
}

/* ------------------------------------------------------------------ */
/*  httpd port-80 health probe (issue #1 self-heal)                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Probe the local httpd on port 80 with a real HTTP request.
 *
 * A plain TCP connect is NOT enough: when httpd workers are all stuck on
 * slow handlers (e.g. ONVIF processing) or sockets are exhausted, LWIP
 * still accepts the connection at the TCP layer but the app layer never
 * responds — the exact "pingable but ONVIF-dead" symptom of issue #1.
 *
 * This sends a minimal HTTP/1.0 GET to /status and checks for any response
 * bytes, which requires an httpd worker to actually process the request.
 *
 * @return true if httpd responded with any bytes, false on any failure.
 * @note socket()/connect() 因 EMFILE/ENOBUFS 失败时返回 true（视为"未知，不计数"）—
 *       2026-09-02 夜间循环重启事故：上传连接风暴挤占 lwIP 池时，探针自己也拿不到
 *       socket，被误判为 httpd 死亡并触发 esp_restart()，每 ~30 分钟循环重启一整晚。
 *       只有"TCP 连上了但应用层无响应"才判定 httpd 疑似卡死。
 */
static bool probe_httpd_port80(void)
{
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        /* socket 池紧张（很可能是 TIME_WAIT 洪泛，会自行恢复）— 不计入卡死判定 */
        ESP_LOGW(TAG, "httpd probe: no socket available (errno=%d) — not counted", errno);
        return true;
    }

    /* 3s timeout — well under the 60s health cycle. */
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dest = {
        .sin_family = AF_INET,
        .sin_port = htons(80),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };

    bool ok = false;
    int cr = connect(sock, (struct sockaddr *)&dest, sizeof(dest));
    if (cr == 0) {
        static const char req[] =
            "GET /status HTTP/1.0\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: close\r\n\r\n";
        if (send(sock, req, sizeof(req) - 1, 0) > 0) {
            char buf[32];
            int n = recv(sock, buf, sizeof(buf), 0);
            ok = (n > 0);  /* any HTTP response bytes = httpd worker is alive */
        }
    } else {
        /* 本机回环 connect 失败：EMFILE/ENOBUFS 属资源紧张，同样不计数 */
        ESP_LOGW(TAG, "httpd probe: connect failed (errno=%d) — not counted", errno);
        ok = true;
    }
    close(sock);
    return ok;
}

/**
 * @brief 系统健康状态监控任务
 *
 * FreeRTOS 任务，每 60 秒采集并记录一次系统资源使用情况：
 * - 可用堆内存（heap）
 * - 可用 PSRAM（外部 SPIRAM）
 * - 录像任务和 NAS 上传任务的栈高水位线（stack HWM）
 *
 * 当可用堆内存低于 20KB 时输出 CRITICAL 告警，
 * 当可用 PSRAM 低于 500KB 时输出 WARNING 告警。
 *
 * @param arg 未使用的任务参数
 */
/* ------------------------------------------------------------------ */
/*  Health monitor task — logs heap/PSRAM/stack every 60s              */
/* ------------------------------------------------------------------ */

static void health_monitor_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Health monitor started");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(60000));

        /* 崩溃断路器恢复巡检：安全档 + 单次开机干净运行 30 分钟 → 还原用户
         * 捕获配置并重启（PIT-062 自愈闭环出口） */
        crash_breaker_recovery_poll((uint32_t)(esp_timer_get_time() / 1000000ULL));

        /* NVS 状态日志（5min 节流）：崩溃前最后状态远程可查（PIT-062） */
        log_upload_journal_tick(s_chip_temp);

        /* Warm 重要事件落盘（限频 60s，只在有新事件时写 flash） */
        log_upload_warm_tick();

        /* 周期日志上报（默认 10min，失败退避到 60min；未配置时立即返回） */
        log_upload_periodic_tick();

        uint32_t free_heap = esp_get_free_heap_size();
        uint32_t free_psram = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        /* Largest contiguous free block: catches fragmentation that total-free
         * hides. A frame_buf_t alloc of ~50KB JPEG fails if the largest block
         * is smaller, even when free_psram reports MB available. */
        uint32_t heap_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
        uint32_t psram_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        uint32_t rec_hwm = recorder_get_stack_hwm();
        uint32_t nas_hwm = nas_uploader_get_stack_hwm();

        temperature_sensor_get_celsius(s_temp_sensor, &s_chip_temp);

        ESP_LOGI(TAG, "HEALTH: heap=%lu(lb=%lu) PSRAM=%lu(lb=%lu) rec_hwm=%lu nas_hwm=%lu temp=%.1f°C rtsp=%d audio=%s",
                 (unsigned long)free_heap, (unsigned long)heap_largest,
                 (unsigned long)free_psram, (unsigned long)psram_largest,
                 (unsigned long)rec_hwm, (unsigned long)nas_hwm, s_chip_temp,
                 rtsp_server_client_count(),
                 audio_driver_is_running() ? "on" : "off");

        if (free_heap < 20000) {
            ESP_LOGE(TAG, "CRITICAL: Free heap below 20KB (%lu bytes)", (unsigned long)free_heap);
        }
        if (free_psram < 500000) {
            ESP_LOGW(TAG, "WARNING: Free PSRAM below 500KB (%lu bytes)", (unsigned long)free_psram);
        }
        /* Fragmentation alert: if the largest PSRAM block is <30% of total free,
         * a large JPEG alloc may fail despite apparently ample free PSRAM. */
        if (free_psram > 200000 && psram_largest < free_psram / 4) {
            ESP_LOGW(TAG, "WARNING: PSRAM fragmented — largest block %lu of %lu free",
                     (unsigned long)psram_largest, (unsigned long)free_psram);
        }
        if (s_chip_temp > 70.0f) {
            ESP_LOGW(TAG, "WARNING: Chip temperature high (%.1f°C)", s_chip_temp);
        }

        /* MJPEG 满员观察（2026-09-02 起不再重启）：满员本身是正常负载状态——
         * 手机+电脑+后台挂一晚就是 3/3 真实观众，旧逻辑会误判"卡死满员"并
         * esp_restart()，造成整夜循环重启。真正的僵尸满员已由 LRU 踢除 +
         * TCP keepalive（mjpeg_streamer.c）解决，这里只记录不动作。 */
        int mjpeg_clients = mjpeg_streamer_client_count();
        if (mjpeg_clients >= 3) {
            ESP_LOGW(TAG, "MJPEG at max clients (%d) — normal load, watching", mjpeg_clients);
        }

        /* httpd port-80 self-heal (issue #1): symmetric with the MJPEG check.
         * If the HTTP/ONVIF server stops responding to a local probe for
         * multiple consecutive cycles (workers stuck / sockets exhausted),
         * reboot to recover. 5 cycles * 60s = 5 min of unresponsiveness. */
        static int httpd_stuck_count = 0;
        if (!probe_httpd_port80()) {
            httpd_stuck_count++;
            ESP_LOGW(TAG, "httpd :80 probe failed for %d cycles", httpd_stuck_count);
            if (httpd_stuck_count >= 5) {
                ESP_LOGE(TAG, "httpd :80 unresponsive for 5 cycles — rebooting");
                esp_restart();
            }
        } else {
            httpd_stuck_count = 0;
        }
    }
}

/**
 * @brief 应用程序主入口函数
 *
 * ESP-IDF 固件入口点，执行 19 步有序初始化流程：
 *   1.  NVS 非易失性存储初始化
 *   2.  配置管理器初始化（从 NVS 加载配置）
 *   3.  状态 LED 初始化
 *   4.  SPIFFS 文件系统挂载（Web UI 资源）
 *   5.  摄像头初始化（GPIO10 作为 XCLK，必须在 SD 卡之前）
 *   6.  SD 卡存储初始化
 *   6a. 启动时清理不完整的 AVI 文件
 *   7.  从 SD 卡配置文件覆盖 NVS 配置
 *   8.  WiFi 初始化（AP 或 STA 模式）
 */
/* ------------------------------------------------------------------ */
/*  app_main                                                           */
/* ------------------------------------------------------------------ */

void app_main(void)
{
    log_upload_ring_init();   /* PIT-062：日志 tee 尽早安装（app_main 首行） */
    watchdog_init();
    /* ---- 0. OTA rollback self-test (PENDING_VERIFY detection) ---- */
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    const esp_partition_t *running = esp_ota_get_running_partition();
    bool ota_pending = false;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK
        && ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ota_pending = true;
        ESP_LOGI(TAG, "First boot after OTA — self-test pending");
    }

    ESP_LOGI(TAG, "MiBee Cam v" FW_VERSION " starting...");
    ESP_LOGI(TAG, "Free heap: %lu  Free PSRAM: %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* ---- 1. NVS flash ------------------------------------------------ */
    /* 第1步：初始化NVS非易失性存储，损坏时自动擦除重建 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition corrupt, erasing...");
        nvs_flash_erase();
        nvs_flash_init();
    }

    /* ---- 2. Config manager ------------------------------------------- */
    /* 第2步：初始化配置管理器，从NVS加载保存的配置参数 */
    config_init();
    cam_config_t *cfg = config_get();

    /* ---- 2a. Crash breaker（PIT-062 自愈）---------------------------- */
    /* 第2a步：异常复位计数与安全捕获档判定（连续 panic ≥3 次时本开机强制
     * SVGA/彩色/IR熄，用户配置备份进 NVS；30 分钟干净运行后自动还原）。
     * 必须在 camera_init 之前执行，越界者详情见 PITFALLS PIT-062。 */
    bool limp_mode = crash_breaker_check_and_arm();

    /* ---- 3. Status LED ----------------------------------------------- */
    /* 第3步：初始化状态LED，显示启动中状态 */
    led_init();
    led_set_status(LED_STARTING);

    /* ---- 4. SPIFFS for Web UI ---------------------------------------- */
    /* 第4步：挂载SPIFFS文件系统，用于存放Web管理界面页面 */
    init_spiffs();

    /* ---- 5. Camera (GPIO10 as XCLK) --------------------------------- */
    /* 第5步：初始化摄像头（必须在SD卡之前，避免GDMA通道冲突） */
    {
        /* 家族刻度（契约 v1.3 §5）：cam_framesize 值即 camera_res_t 枚举
         * （10=VGA … 15=UXGA），恒等传递；越界由 camera_init 内部钳制。 */
        camera_res_t res = (camera_res_t)cfg->cam_framesize;
        uint8_t quality = cfg->cam_quality;
        if (quality < 10) quality = 10; // Floor to prevent oversized frames
        esp_err_t cam_err = camera_init(res, cfg->cam_fps, quality);
        if (cam_err == ESP_OK) {
            s_camera_ok = true;
        } else {
            ESP_LOGE(TAG, "Camera init failed: %s \xe2\x80\x94 continuing without camera", esp_err_to_name(cam_err));
        }
    }

    /* Apply camera flip/mirror from config */
    if (s_camera_ok) {
        camera_set_flip(cfg->cam_vflip, cfg->cam_hmirror);
        camera_set_day_night(cfg->day_night_mode);
    }

    /* 第5a步：IR 补光灯（config 键 ir_gpio，默认 GPIO5=丝印 D4，LEDC）——
     * 初始化即占住引脚防悬空发虚亮；起步熄灭，day_night mode=2 判暗确认后
     * 点亮，手动控制走 POST /api/led，换脚走 POST /api/camera 的 ir_gpio */
    flash_led_set_gpio(cfg->ir_gpio);

    /* SELFTEST 自检行（工作区 AGENTS.md"固件自检行"规范）：一行可 grep
     * 的开机体检证据，serialtap 按前缀聚合做台架异常发现（板间横向对比：
     * PSRAM 没起来、传感器换了、flash 缩水一眼可见）。wifi 部分由
     * wifi_start_sta 在连接前快扫后补一行 SELFTEST: wifi ...。 */
    {
        esp_chip_info_t ci;
        esp_chip_info(&ci);
        uint32_t flsz = 0;
        esp_flash_get_size(NULL, &flsz);   /* v6：NULL=默认主 flash */
        size_t psz = esp_psram_get_size();
        sensor_t *s = esp_camera_sensor_get();
        char sensor[32] = "none";
        if (s && s->id.PID) {
            snprintf(sensor, sizeof(sensor), "0x%04X", s->id.PID);
        }
        char psram_str[12];
        if (psz) snprintf(psram_str, sizeof(psram_str), "%uMB", (unsigned)(psz >> 20));
        else     strlcpy(psram_str, "none", sizeof(psram_str));
        ESP_LOGI(TAG, "SELFTEST: board=seeed-esp32s3-cam fw=v0.1 chip=%s rev=v%d.%d"
                      " cores=%u flash=%uMB psram=%s sensor=%s heap=%uKB",
                 CONFIG_IDF_TARGET, ci.revision / 100, ci.revision % 100, ci.cores,
                 (unsigned)(flsz >> 20), psram_str, sensor,
                 (unsigned)(esp_get_free_heap_size() >> 10));
    }

    /* ---- 6. SD card storage (SPI mode: CS=21, SCK=7, MOSI=9, MISO=8) --- */
    /* 第6步：初始化SD卡存储管理器（在摄像头之后，避免GDMA通道冲突） */
    storage_init();

    /* ---- 6a. Boot-time cleanup of incomplete AVI files --------------- */
    /* 第6a步：清理上次异常关机遗留的不完整AVI文件 */
    if (storage_is_available()) {
        recorder_cleanup_incomplete();
    }

    /* ---- 7. Config SD override --------------------------------------- */
    /* 第7步：从SD卡的wifi.txt/nas.txt文件读取配置，覆盖NVS中的值 */
    config_load_from_sd();
    cfg = config_get();
    crash_breaker_reassert();   /* 安全档期间 SD 覆盖不得改写捕获字段 */

    /* ---- 8. WiFi ----------------------------------------------------- */
    /* 第8步：初始化WiFi，根据配置启动AP热点或STA客户端模式 */
    if (crash_breaker_limp_active() && !crash_breaker_lan_try_active()) {
        /* PIT-062 自愈安全态：跳过 STA 入网，仅保 AP 热点生命线（整夜实证
         * 唯一稳定态）。NVS 凭据不动，SSID 仅在内存态清空并随即还原。 */
        char ssid_keep[sizeof(cfg->wifi_ssid)];
        memcpy(ssid_keep, cfg->wifi_ssid, sizeof(ssid_keep));
        ESP_LOGW(TAG, "SELF-HEAL: limp — AP-only lifeline this boot (STA deferred, NVS creds kept)");
        memset(cfg->wifi_ssid, 0, sizeof(cfg->wifi_ssid));
        wifi_init();
        memcpy(cfg->wifi_ssid, ssid_keep, sizeof(cfg->wifi_ssid));
    } else {
        wifi_init();
    }
    /* 开机诊断报告（异步任务内部等 STA 就绪；SAFE 态 AP-only 时 90s 超时放弃） */
    log_upload_boot_report();

    /* ---- 8a. OTA self-test validation (commit or rollback) -------- */
    if (ota_pending) {
        if (s_camera_ok) {
            ESP_LOGI(TAG, "OTA self-test passed — marking app valid");
            esp_ota_mark_app_valid_cancel_rollback();
        } else {
            ESP_LOGE(TAG, "OTA self-test FAILED (camera init) — rolling back");
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
    }

    /* ---- 8b. ESPectre CSI motion sensing (optional) ----------------- */
    /* 第8b步：启动 WiFi CSI 运动感知（CONFIG_MIBEE_CSI_MOTION，默认关；
     * 运行时自行挂 WiFi/IP 事件并处理已连接场景，须在 wifi_init() 之后） */
    csi_motion_init();
    wifi_channel_health_init();   /* 契约 v1.7 ①b：信道健康感知（CSI 无关，四仓共享） */

    /* ---- 9. Time sync (only if STA connected) ----------------------- */

    /* ---- 9. Time sync (only if STA connected) ----------------------- */
    /* 第9步：仅在STA已连接时初始化SNTP时间同步 */
    if (wifi_get_state() == WIFI_STATE_STA_CONNECTED) {
        time_sync_init();
    }

    /* ---- 10. NAS uploader -------------------------------------------- */
    /* 第10步：初始化NAS上传调度器，准备WebDAV/HTTP上传队列 */
    nas_uploader_init();

    /* ---- 10a. Frame broadcaster ---------------------------------------- */
    /* 第10a步：初始化帧广播器，统一分发camera帧给recorder/MJPEG */
    if (s_camera_ok) {
        fbroadcast_init();
    }
    if (s_camera_ok) {
        day_night_start();   /* 自动日夜切换采样（帧源就绪后；mode!=2 时只空转） */
    }

    /* ---- 10b. Audio broadcaster --------------------------------------- */
    audio_bcast_init();

    /* ---- 10c. Audio driver (I2S PDM mic) ----------------------------- */
    esp_err_t audio_err = audio_driver_init();
    if (audio_err != ESP_OK) {
        ESP_LOGW(TAG, "Audio driver init failed (0x%x) — audio disabled", audio_err);
    }

    /* ONVIF WS-Discovery deferred to step 15 (needs WiFi) */

    /* ---- 11. Video recorder ------------------------------------------ */
    /* 第11步：初始化视频录像引擎，注册分段完成回调 */
    if (s_camera_ok) {
        recorder_init();
        recorder_set_segment_cb(on_segment_complete);
    } else {
        ESP_LOGW(TAG, "Skipping recorder_init \xe2\x80\x94 camera not available");
    }

    /* ---- 11a. SD card structured logging ------------------------------ */
    if (config_get()->sd_log_enabled) {
        sd_log_init();
        ESP_LOGI(TAG, "SD log enabled");
    } else {
        ESP_LOGI(TAG, "SD log disabled (config)");
    }

    /* ---- 12. MJPEG streamer ------------------------------------------ */
    /* 第12步：初始化MJPEG实时视频流服务 */
    if (s_camera_ok) {
        mjpeg_streamer_init();
    } else {
        ESP_LOGW(TAG, "Skipping mjpeg_streamer_init \xe2\x80\x94 camera not available");
    }

    /* ---- 13. Web server + MJPEG registration ------------------------- */
    /* 第13步：启动Web服务器(端口80)并注册MJPEG流端点 */
    web_server_start(80);

    /* 家族统一 AT 指令面（USB-JTAG CDC，docs/at-command.md v1.0，2026-09-04） */
    at_command_init();

    /* ---- 13a. OTA updater -------------------------------------------- */
    /* 第13a步：初始化OTA固件更新模块 */
    ota_updater_init();
    /* ---- 14. LED reflects WiFi state --------------------------------- */
    /* 第14步：根据当前WiFi状态更新LED显示模式 */
    if (wifi_get_state() == WIFI_STATE_AP) {
        led_set_status(LED_AP_MODE);
    } else {
        led_set_status(LED_WIFI_CONNECTING);
    }

    /* ---- 15. Wait for STA connection, then start recording ----------- */
    /* 第15步：STA模式下等待最多30秒连接WiFi，成功后同步时间并启动录像 */
    if (wifi_get_state() != WIFI_STATE_AP) {
        for (int i = 0; i < 30; i++) {
            if (wifi_get_state() == WIFI_STATE_STA_CONNECTED) break;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }

        if (wifi_get_state() == WIFI_STATE_STA_CONNECTED) {
            time_sync_init();   /* retry / ensure synced */
            /* 契约核心字段 onvif_enable（默认 1=历史行为）：门控收进
             * onvif_port_start（onvif-c 组件：SOAP 处理器注册 + WS-Discovery
             * 一体；原 web_server_start 内的注册门同源合并）。
             * 变更经 POST /api/config 保存，重启生效。 */
            onvif_port_start();
            led_set_status(LED_RUNNING);
        }
    }

    /* 开机自动录像（家族默认行为）。2026-09-04 起可经 record_on_boot 配置关闭；
     * SD 未就绪时不硬启，等 sd_monitor 重挂载成功后走自动恢复路径。 */
    if (s_camera_ok && config_get()->record_on_boot) {
        if (storage_is_available()) {
            recorder_start();
            ESP_LOGI(TAG, "Recording started (record_on_boot=1)");
        } else {
            ESP_LOGW(TAG, "SD not ready at boot — recording deferred until SD recovers");
            s_was_recording = true;   /* SD 恢复后由 sd_monitor 自动补启 */
        }
    }

    /* ---- 15b. Audio driver start + RTSP server ----------------------- */
    if (audio_driver_is_running() == false) {
        audio_driver_start();
    }
    esp_err_t rtsp_err = rtsp_server_init();
    if (rtsp_err == ESP_OK) {
        rtsp_err = rtsp_server_start();
        if (rtsp_err == ESP_OK) {
            ESP_LOGI(TAG, "RTSP server started on port 554");
        } else {
            ESP_LOGW(TAG, "RTSP server start failed (0x%x)", rtsp_err);
        }
    } else {
        ESP_LOGW(TAG, "RTSP server init failed (0x%x)", rtsp_err);
    }

    /* ---- 16. BOOT button monitor task -------------------------------- */
    /* 第16步：创建BOOT按键监控任务，长按5秒恢复出厂设置 */
    xTaskCreate(boot_button_monitor, "boot_btn", 2048, NULL, 1, NULL);

    /* ---- 17. Watchdog (30s timeout) ---------------------------------- */
    /* 第17步：配置任务看门狗，30秒超时触发panic重启 */
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms     = 30000,
        .idle_core_mask = (1 << 0) | (1 << 1),
        .trigger_panic  = true,
    };
    /* Default TWDT is initialized by esp_system; reconfigure it. */
    esp_task_wdt_reconfigure(&wdt_config);

    /* ---- 18. SD monitor task (Core 1) -------------------------------- */
    /* 第18步：创建SD卡热插拔监控任务，绑定到Core 1，优先级2 */
    xTaskCreatePinnedToCore(sd_monitor_task, "sd_monitor", 4096, NULL, 2, NULL, 1);

    /* ---- 19. Health monitor task (Core 1) ----------------------------- */
    /* 第19步：创建健康状态监控任务，绑定到Core 1，优先级1 */
    chip_temp_init();  /* 温度传感器提前安装（否则 /api/status 前 1 分钟 chip_temp=0） */
    xTaskCreatePinnedToCore(health_monitor_task, "health_mon", 4096, NULL, 1, NULL, 1);

    /* ---- Done -------------------------------------------------------- */
    /* 初始化完成，打印摄像头型号、分辨率和WiFi连接信息 */
    ESP_LOGI(TAG, "MiBee Cam v" FW_VERSION " initialized successfully");
    if (s_camera_ok) {
        ESP_LOGI(TAG, "Camera: %s @ %s",
            camera_get_sensor() == CAMERA_SENSOR_OV2640 ? "OV2640" :
            camera_get_sensor() == CAMERA_SENSOR_OV3660 ? "OV3660" :
            camera_get_sensor() == CAMERA_SENSOR_OV5640 ? "OV5640" : "unknown",
            camera_res_to_str(camera_get_resolution()));
    }
    ESP_LOGI(TAG, "WiFi: %s, IP: %s",
        wifi_get_state() == WIFI_STATE_AP            ? "AP" :
        wifi_get_state() == WIFI_STATE_STA_CONNECTED ? "STA" : "disconnected",
        wifi_get_ip_str());
}
