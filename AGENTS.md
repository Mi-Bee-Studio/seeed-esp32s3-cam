# PROJECT KNOWLEDGE BASE

**Updated:** 2026-06-13
**Commit:** d02b987
**Branch:** main

## AT command interface (family contract v1.0, 2026-09-04)

统一契约：`docs/at-command.md`（四仓 md5 一致，地位同 api-contract）。核心集：
`AT / AT+HELP / AT+GMR / AT+STATUS / AT+WIFI?|= / AT+IP? / AT+CAMRES?|= / AT+CAMQUAL?|= /
AT+REBOOT / AT+RESTORE`（+能力裁剪项）。红线：**任何读指令不回显密码**；CAMQUAL 边界
10-63（PIT-021）。本板通道是 USB-JTAG CDC（/dev/ttyACM0，open 不复位）——主控制台是 UART0、stdin 不通 CDC，故 at_command.c 用 usb_serial_jtag 驱动直收直发（IDF v6 驱动安装收配置结构体）。CAMRES 保存+重启（PIT-019）、CAMQUAL 热应用。2026-09-04 新建模块。

## OVERVIEW

MiBee Cam — ESP-IDF firmware that turns a XIAO ESP32-S3 Sense into a surveillance camera. C (ESP-IDF v5.x/v6.0), CMake build, dual-core RTOS, no Arduino.

**Sensor note (2026-09-02):** the unit on this desk reports `Camera: OV5640 @ HD` at
boot even though this board is documented as OV2640 everywhere — the esp32-camera driver
auto-detects whichever sensor is wired. Do not assume a specific sensor model when
testing; read it from the boot log or `GET /api/status` (`camera` field).

## STRUCTURE

```
./
├── main/            # All firmware code (flat layout, 27 C modules)
│   └── web_ui/      # SPA four-file bundle (index/app/i18n/style) embedded into SPIFFS
├── docs/            # Dual-language docs (en/ + zh/)
├── partitions.csv   # Custom partition table (dual OTA + SPIFFS)
├── sdkconfig.defaults  # All hardware pin mappings, PSRAM, watchdog config
└── .github/workflows/release.yml  # Tag-triggered build+release CI
```

## RTOS TASK LAYOUT

| Task | Core | Priority | Role |
|------|------|----------|------|
| `audio_capture` | 0 | 5 | I2S PDM mic capture, G.711 encode, audio_bcast_publish (HIGHEST user task on Core 0) |
| `recorder` | 0 | 3 | Camera capture, motion detect, frame_buf alloc/publish, enqueue to sd_writer (was prio 5 - lowered to fix audio dropouts during SD writes) |
| `mjpeg_cli` | 1 | 2 | MJPEG HTTP streamer per-client task (port 81) |
| `rtsp_video` | 1 | 2 | RTSP video feed (espp) |
| `rtsp_audio` | 0 | 2 | RTSP audio feed (G.711) - moved to Core 0 for low-latency near I2S capture (was Core 1) |
| `sd_writer` | 1 | 2 | NEW: Dedicated SD write task. Drains write queue from recorder, performs async write_avi_frame + audio mux. Eliminates capture-loop blocking on SD I/O |
| WebSocket/httpd | 0/1 | 1 | HTTP server + WebSocket handlers |

**Rationale:**
- Audio capture at prio 5 is the highest user task - never preempted by SD writes.
- Recorder lowered to prio 3 (was 5) - stays on Core 0 to avoid preempting streamers on Core 1.
- sd_writer on Core 1 - I/O bound, doesn't need CPU proximity to camera.


## WHERE TO LOOK

| Task | Location | Notes |
|------|----------|-------|
| Boot sequence | `main/main.c` `app_main()` | 20-step init, see comment block lines 19-41 |
| REST API (16 endpoints) | `main/web_server.c` | Route table `s_uris[]` at top of file + reading map in file header (2026-09-17 前置) |
| Recording (3 modes) | `main/video_recorder.c` | AVI MJPEG segmented, continuous/timelapse/dynamic |
| Motion detection | `main/motion_detect.c` | Frame-difference, score 0-100 |
| ONVIF auto-discovery | `main/onvif_discovery.c` + `main/onvif_service.c` | WS-Discovery + SOAP, Synology/Milestone compatible |
| Frame broadcaster | `main/frame_broadcaster.c` | Decouples camera FB consumers (record + stream) |
| Config system | `main/config_manager.c` | NVS + SD card override (wifi.txt/config.txt/nas.txt) |
| WiFi | `main/wifi_manager.c` | AP/STA dual-mode, backup SSID, auto-fallback |
| OTA | `main/ota_updater.c` | SHA-256 verified, web upload or URL trigger |
| WebSocket push | `main/ws_server.c` | Real-time status + motion events |
| Web UI | `main/web_ui/*.html` | 6 pages, embedded via SPIFFS, purple theme |
| Camera hardware | `sdkconfig.defaults` lines 31-49 | Pin mapping for XIAO ESP32-S3 Sense |
| CI/CD | `.github/workflows/release.yml` | Tag-triggered, `espressif/idf:v6.0` container, hybrid release body |
| Audio capture | `main/audio_driver.c` | I2S PDM mic, GPIO41/42, DSR_16S (1.024MHz), 8kHz + DC removal + spectral NS + noise gate |
| Audio noise suppression | `main/audio_ns.c` | 256-pt FFT spectral subtraction, Wiener gain, min-statistics noise est |
| Audio codec | `main/g711_codec.c` | G.711 μ-law encode/decode |
| RTSP server | `main/rtsp_server.cpp` | MJPEG+G.711, port 554, digest auth |
| SD logging | `main/sd_log.c` | Event log to /sdcard/logs/, 512KB rotation |
| SD writer task | `main/video_recorder.c` | Async SD I/O task on Core 1, drains write queue from recorder, performs write_avi_frame + audio mux |

## REST API Endpoints

> **2026-09-02 契约 v1.0 统一化**（权威规范：`docs/api-contract.md`，下表已部分过时）：
> 新增 `GET /api/config`（原死代码已注册）、`GET/POST /api/camera`（含 `supported_resolutions`）、
> `POST /api/reboot`、`GET /api/auth`；capabilities 增加 `api_version`/`wifi_scan`，
> `timelapse` 修正为 true（录像模式含延时）；status 字段对齐契约（`wifi_mode`→`wifi_state` 小写枚举、
> 新增 `device_name`/`min_heap`/`stream_clients`/`stream_clients_max`）。
> WS 推送已激活（motion/recording/wifi 事件，格式 `{"type","timestamp","data"}`）。
> **陷阱**：`/ws` 必须先于 `GET /*` 通配符静态处理器注册，否则被吞 404（已修，勿回退）。
> Web UI 为 4 文件 SPA（index/app/i18n/style，非 6 页紫色 MPA——旧描述有误）。
> **2026-09-02 UI v3 "Honey" 重设计**：蜂蜜琥珀主色（#FFB020/#E8930C）+ 暗色优先双主题、
> 视频主舞台 + 玻璃控制条 + 指标 chips + 分段式控制台；交互含鉴权抽屉（401 自动唤起并重试原操作）、
> 自定义模态确认（替代 confirm()）、按钮 busy 态、滑杆轨道填充、断流骨架屏、全屏。
> 资源共 ~110KB（SPIFFS 256KB）。设计令牌集中在 style.css 顶部，改样式先改令牌。
>
> **契约 v1.1（2026-09-02）**：家族统一公开默认密码 `mibeecam2026`（Kconfig `CONFIG_MIBEE_CAM_DEFAULT_WEB_PASSWORD` 默认值，可入文档；本地可在 gitignored sdkconfig 覆盖）；
> 空密码加载自动迁移 + 存量设备一次性种子（NVS `pw_seed_v1`，只跑一次）；服务端拒绝 <6 位密码；
> 新增 `GET /api/record`、UI"修改密码"模态；api_version=1.1。
> **（2026-09-18 契约 v1.9 已推翻：设备级 Web 密码全家族移除——X-Password/
> web_password/SET_PASSWORD_FIRST/`/api/auth`/pw_seed_v1 均不复存在；
> 本段仅作历史记录。）**

All business endpoints use the `/api/` prefix. Returns JSON envelope `{"ok":true,"data":...}` on success, `{"ok":false,"error":"..."}` on failure.

| Method | Path | Auth | Description |
|--------|------|------|-------------|
| GET | `/api/status` | open | Device status (WiFi, camera, system, storage) |
| GET | `/api/config` | open | Current configuration (passwords masked) |
| POST | `/api/config` | open | Partial config update |
| GET | `/api/camera` | open | Camera sensor settings |
| POST | `/api/camera` | open | Update camera settings (framesize/quality may reinit) |
| GET | `/api/capabilities` | open | Board capability flags (12 booleans) |
| GET | `/api/capture` | open | Single JPEG snapshot (`image/jpeg`, not JSON) |
| GET | `/api/scan` | open | WiFi AP scan |
| POST | `/api/time` | open | Manually set system time |
| POST | `/api/record` | open | Start/stop recording (`?action=start|stop`) |
| GET | `/api/record` | open | Recording status |
| GET | `/api/files` | open | List SD files |
| DELETE | `/api/files` | open | Delete a file (`?name=...`) |
| GET | `/api/download` | open | Download file (`?name=...&type=photo|recording`) |
| POST | `/api/format` | open | Format SD card |
| GET | `/api/ota/info` | open | OTA status/info |
| POST | `/api/ota/upload` | open | Upload firmware binary |
| POST | `/api/ota/spiffs` | open | Upload SPIFFS image |
| GET | `/api/led` | open | Flash LED state |
| OPTIONS | `/*` | — | CORS preflight (204 No Content) |

**Auth:** none (contract v1.9, 2026-09-18): device-level passwords (web admin `X-Password`/`web_password` and RTSP digest `rtsp_user`/`rtsp_pass`) were removed family-wide; all endpoints incl. OTA and RTSP are open on the trusted LAN (boundary = router WPA2). AP-mode WiFi passphrase unchanged.

**MJPEG stream:** Separate TCP server on port `:81` (independent of main web server on port 80).

**Exempt paths:** `/metrics` (Prometheus), `/ws` (WebSocket), `/onvif/*` (SOAP), `/api/audio` (audio stream) are not under the unified business API surface.

## Web UI

Single-page application served from SPIFFS. Four files:
- `index.html` — page structure
- `app.js` — logic and API calls
- `style.css` — light/dark theme styles
- `i18n.js` — zh/en bilingual translations (auto-detect, persisted in localStorage)

Controls are shown or hidden based on `GET /api/capabilities`. The SPA baseline originates from `esp32s3-n16r8-cam` and is ported to all boards.

## Capabilities

This board returns the following from `GET /api/capabilities`:

| Capability | Supported |
|------------|-----------|
| ai | ❌ |
| sd | ✅ |
| audio | ✅ |
| ota | ✅ |
| mic | ✅ |
| flash_led | ✅（2026-11-09 起：IR 补光灯，`ir_gpio`/`ir_brightness` 可配） |
| recording | ✅ |
| timelapse | ✅（录像 3 模式含 continuous/timelapse/dynamic，见 video_recorder.c） |
| onvif | ✅ |
| rtsp | ✅ |
| websocket | ✅ |
| mdns | ✅ |

## BUILD

```bash
# Setup (first time)
source ~/.espressif/v6.0.1/esp-idf/export.sh   # or v5.4/v5.5 for older builds
idf.py set-target esp32s3

# Build
idf.py build

# Flash full image (bootloader + partition-table + app + SPIFFS)
# DEFAULT DELIVERY = Web OTA (flashing policy, root AGENTS.md 2026-09-04):
#   curl -X POST http://<ip>/api/ota/upload \
#        -H 'Content-Type: application/octet-stream' --data-binary @build/mibee_cam.bin
#   (UI: same but /api/ota/spiffs with build/spiffs.bin; verify /api/ota/info
#   running_partition flip + device /app.js md5 == repo — PIT-017. Slot limit ~1.9MB.)
# USB below only for blank chips / rescue / unreachable devices.
idf.py -p /dev/ttyACM0 flash

# Flash app only (fast, for iterative development)
esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  --before default-reset --after hard-reset \
  write-flash 0x10000 build/mibee_cam.bin

# Flash all partitions manually
esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  --before default-reset --after hard-reset write-flash \
  0x0 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0x10000 build/mibee_cam.bin \
  0x3b0000 build/ota_data_initial.bin \
  0x3b2000 build/spiffs.bin

# Clean rebuild
idf.py fullclean && idf.py set-target esp32s3 && idf.py build
```

- **Serial port**: XIAO ESP32-S3 Sense uses USB-Serial/JTAG → `/dev/ttyACM0` (not ttyUSB)
- **Baudrate**: 115200 (firmware default, not 9600)
- **ESP-IDF**: v6.0.1 installed at `~/.espressif/v6.0.1/esp-idf/`
- **Serial device path**: `/dev/serial/by-id/usb-Espressif_USB_JTAG_*-if00 → /dev/ttyACM0`
- **Permission**: User must be in `uucp` group (or dialout on Debian/Ubuntu)
- **Vendored espp__rtsp**: the RTSP component lives in `components/espp__rtsp/` (NOT
  managed_components) — heavily patched: digest auth (mbedtls), TCP-interleaved RTP,
  max_sessions cap.
- **Vendored espp__socket（2026-12-08）**: `components/espp__socket/`，
  唯一改动是 `tcp_socket.cpp::transmit()` 的 write-all（PIT-069）。通过
  `main/idf_component.yml` 的 `espp/socket: {override_path: ../components/espp__socket}`
  生效；改这个组件时别再往 `managed_components/` 里改（会被覆盖）。 `components/` shadows the registry version, so builds are identical
  locally and in CI. Do NOT re-add `espp/rtsp` to `main/idf_component.yml`; its deps
  (base_component/socket/task) are declared directly instead, and `main/CMakeLists.txt`
  REQUIRES `espp__rtsp` explicitly. Edit the vendored copy in place.

## SERIAL MONITOR

```bash
# Quick capture (15s)
python3 -c "
import serial, time, sys
s = serial.Serial('/dev/ttyACM0', 115200, timeout=0.5)
start = time.time()
while time.time() - start < 15:
    data = s.read(4096)
    if data:
        sys.stdout.write(data.decode('utf-8', errors='replace'))
        sys.stdout.flush()
s.close()
"

# Reset device + capture full boot log (30s)
python3 -c "
import serial, time, sys
s = serial.Serial('/dev/ttyACM0', 115200, timeout=0.1)
s.dtr = True; time.sleep(0.1); s.dtr = False; time.sleep(0.2)
start = time.time()
while time.time() - start < 30:
    data = s.read(4096)
    if data:
        sys.stdout.write(data.decode('utf-8', errors='replace'))
        sys.stdout.flush()
s.close()
"

# Filter for specific log tags
python3 -c "..." | grep -E 'wifi|WiFi|error|ERROR'

# Monitor continuous output (Ctrl+C to stop)
cat /dev/ttyACM0
```

Key log patterns to watch:
- `config: Config loaded from NVS` — config OK
- `config: No stored config, using defaults` — first boot or factory reset
- `wifi: STA mode connecting to SSID=...` — STA mode starting
- `wifi: WiFi connected to ..., IP=...` — connection success
- `wifi: WiFi disconnected, retrying` — connection failure loop
- `wifi: AP mode started` — fallback to AP (no WiFi config)
- `recorder: Recording started` — normal operation

### 2026-09-04 摄像头上限实测 + 三个坑修复（已烧录验证）

**实测矩阵**（重启应用法：改配置→重启→90s 探针；ch11 拥塞网，帧源确认活着）：
| 档位 | 推流 fps | 峰值温度 | 判定 |
|---|---|---|---|
| HD q12 | 7.3 | 81.5°C | 默认档，健康 |
| SXGA q12 | 1.6 | 90.5°C | 可选 |
| UXGA q12 | 0.9 | 93.5°C | **板级上限** |
| FHD q12 | 1.0 | 97.5°C | 剔除（超 85°C 规格）|
| QXGA q12 | 0.77 | 100.5°C | 剔除 |

**修复三件套**（详见 PITFALLS PIT-019/020/021）：
1. **OV5640 运行时 set_framesize 无效**（寄存器写成功但输出帧不变，HD→SXGA 后
   capture 仍 1280x720）→ 分辨率变更改"保存+应答+1s 重启"，`camera_set_resolution()`
   留 ⚠️ 注释仅供启动期；画质走新 `camera_set_quality()`（单寄存器写，热应用实测 OK）。
2. **板级上限 UXGA**：`camera_driver.h` `CAMERA_RES_BOARD_MAX`（FHD/QXGA 温度出局）；
   `camera_get_effective_max_res()` = min(传感器, 板级, 运行时 fb 预算)，
   supported_resolutions/POST 校验/camera_init/NVS 加载全部走它（测试残留的 QXGA
   配置在首次加载被自动钳到 UXGA）。
   **2026-09-04 下午三层化**：传感器层改查 esp32-camera 组件能力表
   （`esp_camera_sensor_get_info().max_size`，删掉了仓内手抄 PID 表——实戴
   OV5640 与文档 OV2640 不符的坑从此由组件自动适配）；memory 层为 PSRAM
   fb 预算校验（fb_count=3、512K floor，只能收紧）；`GET /api/camera`
   新增 `res_cap_source`（sensor/board/memory）报告钳制层。本板 OV5640
   满配不变（0-5、source=board）。
3. **画质 10-63**（`CAMERA_QUALITY_MIN/MAX`，fb=w*h/5 预算）+ `GET /api/camera`
   新增 `quality_min/quality_max`（SPA 滑杆钳制）。
- **停录像 = 杀流已修（PIT-020，2026-09-04）**：`RECORDER_PREVIEW` 状态 + 引用计数，
  有观众时停录降级预览继续供帧、恢复录像不重启任务。修复过程挖出并修掉两个潜伏
  bug（segment_open 标志提前消耗 → 恢复时写已关 FILE* 崩溃；sd_writer 状态机漏
  PREVIEW → sentinel 屏障死等 TWDT）。测流前仍建议先查 `/api/record`。

## NOTES

### 2026-09-02 套接字耗尽事故（Web UI 整体不可用的根因，已修复）

症状：设备 ping 通但 :80 连接被重置，串口持续刷 `httpd_accept_conn: error in accept (23)`（EMFILE）。
机理：NAS 上传器对不可达目标每文件发起 ≈9 个短连接（HEAD + 递归 MKCOL×N + PUT×3 重试），
连续失败 10 次才熔断 → 连接风暴把 `LWIP_MAX_SOCKETS=14` 的池打进 TIME_WAIT（2×60s MSL），
期间 httpd 无法 accept，Web UI 数分钟不可用，随每个录像段（300s）的上传周期反复发作。

修复四件套（勿单独回退任一项）：
1. `sdkconfig.defaults`：`LWIP_MAX_SOCKETS 14→24`、`LWIP_TCP_MSL 60000→15000`（TIME_WAIT 120s→30s）。
   生成文件 `sdkconfig` 已同步手改，无需 fullclean 重生成。
2. `nas_uploader.c`：`MAX_CONSEC_FAILS 10→3`（更早熔断进 5 分钟暂停）。
3. `web_server.c`：httpd `max_open_sockets 11→8`（给 :81/:554/上传器留余量）。
4. `ws_server.c`：30s ping 回收器摘除死 WS 客户端（浏览器异常断开不发 CLOSE 帧会一直占坑）；
   UI 侧 `beforeunload` 主动关闭 WS/音频连接。

### 2026-09-02 MJPEG 死帧事故（第二类槽位滞留，已修复）

症状：页面播放一段时间画面冻在最后一帧，重开也"连接中"，`:81` 槽位 3/3 满员。
机理：浏览器渲染器停滞时 TCP 连接依然健康（内核代答 ACK），recv 探测与 send 超时均无法
发现 —— 槽位被永久占用；重连/重载被 503 拒绝。修复（勿单独回退）：
1. `mjpeg_streamer.c`：客户端 fd 注册表 + **满员 LRU 踢除**（shutdown 最旧连接，
   新连接永远能赢，最多等 2s 后才 503）+ TCP keepalive（10s/5s×3）清 NAT 僵尸。
### 2026-09-03 整夜循环重启事故（三因叠加，已修复）

症状：设备过夜运行反复重启（实际 8h+，UI 显示 uptime 仅 ~30min），reset_reason=3（esp_restart 主动调用）。
完整链条：NAS 夜间不可达 → 每段录像(5min)入队后上传器**无失败延迟**地连环重试队列（单轮可 ~150 连接）
→ lwIP 池被 TIME_WAIT 挤占 → 健康监控的两个旧自愈逻辑误判 → esp_restart() 循环：
1. httpd 探针把 `socket()<0`（EMFILE）也判为"httpd 死"（探针自己也拿不到 socket）→ 连续 5 周期(60s) 重启。
2. "MJPEG 满员 5 分钟即重启" —— 但 3 个真实观众挂机整晚就是正常满员，必误杀。
修复（勿单独回退）：
- `main.c` probe_httpd_port80：socket/connect 的 EMFILE/ENOBUFS 归为"资源紧张不计数"，
  只有 TCP 连上但应用层无响应才累计；MJPEG 满员检查改为仅记录不重启（僵尸满员已由 LRU+keepalive 解决）。
- `nas_uploader.c`：上传失败后退避 30s 再取下一文件（原为立即连环重试）。

### 2026-09-03 内部 DRAM 枯竭（13KB → 54KB，已修复）

上述连接风暴期间暴露：内部 RAM 仅剩 ~13KB → `sdmmc allocate_dma_buf` 失败（录像丢帧风险）、
MJPEG 客户端任务栈(4KB)创建失败。注意 `/api/status.free_heap` 含 PSRAM（6MB+），看不到内部枯竭，
要看 `/metrics` 的 `node_memory_MemFree_bytes`（MALLOC_CAP_INTERNAL）。
修复：`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`（WiFi/lwIP 缓冲迁 PSRAM）。
教训：扩 `LWIP_MAX_SOCKETS`（14→24）这类修复要同时关注内部 DRAM 预算。

排查工具：`tools/overnight_log.py`（整夜串口采集，输出 overnight_serial.log + overnight_reboots.log，
自动标记 rst:0x 重启 banner 与错误行；烧录前先停采集器，否则串口冲突）。
**2026-09-03 加固**：USB 重新枚举会让 pyserial 阻塞在死 fd 上不抛错（10:43 重启因此漏抓）——
已加宽异常捕获 + 120s 静默看门狗强制重开。姐妹仓 luatos 已拷贝此版（端口改 ttyACM1）。

### 2026-09-03 停录崩溃（Guru LoadProhibited，重启循环真凶，已修复）

**现象**：停录/分段完成后 ~10s `Guru Meditation: Core 0 LoadProhibited (EXCVADDR 0x4)` → 重启；
修复前一度 46s 一崩连环重启（11:15-11:19 五连崩）。栈：`uxListRemove ← vTaskDelete ←
recorder_stop (video_recorder.c)`。
**根因**：`sd_writer_task` 自删（`vTaskDelete(NULL)`）前**不置空 `s_writer_handle`**，
`recorder_stop` 等待循环等满 10s 超时后对已释放 TCB 调 `vTaskDelete` → FreeRTOS 链表
use-after-free。对已释放内存的删除是"俄罗斯轮盘"——多数时候侥幸不崩，故此前未暴露。
修复：writer 退出前置空句柄（录制任务本就正确置空）+ drain 循环 `xTaskNotifyGive` 判空。
验证：3 轮 启动→停止→双停 压力零重启；修复后 40+ 分钟零 Guru。
副产品：修复前停录必卡 httpd ~10s（等待循环空转）也是此 bug。

### 2026-09-03 浏览器全面测试（UI 四修复，三仓共享已 md5 同步）

1. **StreamWatch 画布跨源污染**：流在 :81（跨源），img 未设 crossOrigin → no-cors 加载 →
   canvas `getImageData` 每 3s 抛 SecurityError → **防死帧看门狗自上线起整体失效**
   （三 SPA 板皆中）。服务端本就发 ACAO，客户端补 `img.crossOrigin='anonymous'` 即愈。
   tick 外加 try/catch 兜底。
2. **静态资源 max-age=3600**：UI 更新后浏览器最多跑 1 小时旧 JS（本次 crossOrigin 修复
   被缓存吞掉才暴露）。改全部 no-cache（LAN ~60KB 可忽略）。n16r8 本就 no-cache。
3. **api() 401 重试用旧 headers**：密码在入口只读一次，AuthSheet 认证后重试仍无
   X-Password → 首次写操作必二次 401。密码读取移入 attempt()。
4. **video-stage 宽高比**：`max-height:58vh` 会把 4:3 容器钳成 ~2:1（画面左右黑带）。
   改 `width:min(100%, calc(58vh*4/3))` + 首帧后按流自然比例动态设 aspect-ratio
   （HD 16:9 与 VGA 4:3 都满幅）。
5'. **boot 链自愈（2026-09-03 晚追加）**：原 DOMContentLoaded 里 caps 之后的任何异常
   都会让 `pollStatus()` 永不启动 → 骨架屏死锁（ai 弱射频首载撞掉线窗口实测复现，
   chips 几分钟不填充）。修复：状态轮询无条件前置 + capabilities 失败重试
   （10×5s）成功后再应用能力/拉配置。stats-strip 同时改 `flex-wrap:wrap`
   （6 芯片 751px > 列宽 658px，原隐藏滚动条方案把"已运行"永久挡在视区外）。
   **弱射频板部署校验方法**：curl 校验 app.js 必须用 -m 60（-m 10 会在空口竞争下
   自掐造成"截断"假象，实测 50409B 完整文件 hash 与仓库一致）。
5. **构建系统陷阱**：`spiffs_create_partition_image` 目录级依赖**不随文件内容编辑触发**
   （build/spiffs.bin 比新 app.js 旧 → 烧的是旧 UI，今日实锤）。三仓 CMakeLists 已加
   `file(GLOB) + DEPENDS` 显式文件依赖；改 web_ui 后核对 `md5(设备 /app.js) == md5(仓库文件)`。

### 2026-09-03 深夜 推流吞吐 + 契约 v1.2（已烧录验证）

1. **"推流没有内容"根因 = 信道拥塞 × TCP 窗口过小**。实测 ping RTT 169-330ms、
   丢包 40%（本板在 ch11 拥塞网，真实 SSID 脱敏；对照 ai-thinker 在 ch2：8ms/0%），
   16KB SND_BUF × 250ms RTT 把每条 MJPEG 流钳在 ~64KB/s ≈ <1fps@55KB。
   修复：`CONFIG_LWIP_TCP_SND_BUF_DEFAULT 16384→49152`、
   `CONFIG_LWIP_TCP_WND_DEFAULT 16384→32768`（defaults 与生成 sdkconfig 同步手改，
   大缓冲经 SPIRAM_USE_MALLOC 走 PSRAM）。修复后单客户端 ~4fps/79KB/s。
   **固件只能缓解；根治需把板挪到不拥塞的网/信道（用户侧动作）**。
2. **契约 v1.2**：`POST /api/files/batch` 新增 `{scope:"all|recordings|photos"}`
   （递归删除、不受 GET 列表 64 条上限约束、跳过正在写的录像段）；
   `api_version`→1.2。SPA 存储页新增类型筛选/分页/勾选批量/按类清空/格式化
   （双重确认），四仓 md5 已拉齐。
3. 审计结论（round-trip 全部键 + 越界值探测）：本板配置面 55 项全过、
   非法值全部 400；仅 /api/files 最多返回 64 条（已知，scope 清空可兜底）。
   录像期间 /api/download 被 409 拒绝（既有设计，防写坏 AVI）。

悬案（未证实）：两次无解释 POWERON 重启（10:43、13:0x 附近）与**同集线器上刷写其他板**
的时间窗重合——疑似 hub 电流冲击；无证据不下结论，采集器继续盯着。

### 2026-09-03 晚 Web OTA 实战验证 + wifi_net 字段（未走串口烧录）

1. **OTA 能力端到端可用**（本次固件+UI 全程 WiFi 刷写，无串口参与）：
   `POST /api/ota/upload`（裸二进制流，非 multipart；Content-Length 即文件大小，
   X-Password 认证）→ 写入 next 分区 → 应答后 1s 自动重启；
   `POST /api/ota/spiffs` 同为裸流，先整擦 SPIFFS 再写、随后自动重启。
   实测 1.64MB 固件 17.6s（~93KB/s @ ch11 拥塞网）、256KB SPIFFS 2.7s；
   切换 ota_0→ota_1 干净启动无回滚。**上限：镜像 ≤1.9MB（OTA 槽尺寸）**。
2. **status 新增 `wifi_net`**（`primary|secondary`，`wifi_using_backup()`）——与
   ai-thinker/luatos 契约对齐，SPA WiFi 页"主网络/备用网络"标识依赖它。
3. **板载 SPA 已更新到双 WiFi 版本**（含备用 SSID 表单 + 当前连接行），
   `md5(设备 /app.js) == md5(仓库)` 验证通过（5e5c9a5d…）。
   OTA 场景下这条 md5 校验尤其重要——SPIFFS 上传失败中途 = UI 丢，只能串口救。

### 温度读数 0°C / 超量程（2026-09-02 修复）

温度传感器原本在 health_monitor_task 内安装、且循环先睡 60s 才首读 → 开机后
`/api/status.chip_temp` 长时间为 0。已改为 `chip_temp_init()` 在 app_main 序列提前安装并
立即首读。**S3 温度传感器只有固定测量档**（[-10,80] / [20,100] / [50,125] / [-30,50]），
请求区间必须完整落入某一档，跨档会被驱动拒绝（"Out of testing range"）。
本机高负载 96~103°C，`chip_temp_init()` 按 (50,125) → (20,100) → (-10,80) 依次尝试。
 luatos 同步改量程 (10,50)→(20,100)。

2. UI `app.js`：StreamWatch 看门狗 —— 3s 像素采样（24×18 签名），连续 3 次不变判定死帧
   自动重连（退避 0/5/30/60s）；服务端报 `stream_clients:0` 立即重连；每 90s 无条件换新流兜底。

- **PSRAM Octal** — 8MB, must use 64B cache line, boot-init, malloc enabled
- **Dual OTA slots** — 1.75MB each in partitions.csv, OTA via web UI or URL
- **SPIFFS 256KB** — holds 6 web UI HTML files only
- **Watchdog** — TWDT 30s in firmware, sdkconfig sets 10s base timeout
- **Health monitor** — 60s cycle checks heap/PSRAM/stack/chip temp
- **SD hot-plug** — 10s polling, auto stop/resume recording
- **Circular storage** — auto-cleanup at <20% free, hard stop at 30%
- **Max 2 concurrent** clients for MJPEG HTTP stream
- **espressif/esp32-camera ~2.1.6** pinned in idf_component.yml
- **CI container** — `espressif/idf:v6.0`
- **Audio DSP pipeline** — I2S PDM (DSR_16S) → DC removal (IIR) → spectral noise subtraction (256-pt FFT, Wiener gain α=4.0) → 4× gain → noise gate → G.711 μ-law
- **Web audio playback** - `AudioContext({sampleRate:8000})`, separate read/schedule loops with 100ms lookahead, mu-law decode via lookup table

### Perf Optimization Architecture (v0.4.0)
- **Async SD write**: `recording_task` captures and enqueues frame_buf references to a depth-2 queue; `sd_writer_task` on Core 1 drains the queue and performs write_avi_frame. Sentinel barrier (NULL fb + xTaskNotifyGive) ensures segment rotation waits for all queued frames to flush before close_segment.
- **Audio frames in internal RAM**: 160-byte G.711 frames allocate from `MALLOC_CAP_DMA | MALLOC_CAP_8BIT` (internal SRAM), not PSRAM. Avoids cache contention with JPEG DMA traffic.
- **MJPEG TCP_NODELAY**: Client sockets have Nagle's algorithm disabled for lower latency on small part-headers. Combined with 16KB TCP buffer (sdkconfig) and 8KB send chunks for throughput.
- **Cycle-relative frame delay**: MJPEG streamer records cycle_start at loop top, computes target_ticks from fps, only delays if elapsed < target. Actual delivered FPS matches config (was lower because send time was added to absolute delay).
- **WS mutex snapshot pattern**: `ws_broadcast` snapshots client req[] array under mutex, releases mutex, then sends without holding it. Prevents connect/disconnect starvation during slow client sends.
- **frame_buf_t.capture_us**: Added int64_t field for future RTSP AV sync (requires espp upstream patch to send_frame_with_ts; currently unused, default 0).

## ANTI-PATTERNS (Don't)

- **Don't raise recording_task above priority 3** - it preempts audio_capture (prio 5) on Core 0 during SD writes, causing audio dropouts.
- **Don't move recording_task to Core 1** - would make it the highest-prio user task there (prio 3 > streamers' prio 2), preempting MJPEG/RTSP video.
- **Don't hold the ws_server mutex during httpd_ws_send_frame** - use the snapshot pattern (copy req[] array under mutex, release, then send).
- **Don't allocate 160-byte audio frames in PSRAM** - use MALLOC_CAP_DMA (internal RAM). PSRAM cache contention with JPEG traffic hurts audio path latency.
- **Don't reduce TCP_MSS below 1440** - sister repo (ai-thinker-esp32-cam) tried MSS=760, halves throughput. Keep MSS=1440, raise RTO/MAXRTX instead for weak WiFi.

## RELEASE

**HARD RULE: never tag or publish a release unless the user explicitly asks for it in
the current conversation** (see root workspace AGENTS.md — 2026-09-02 rule). The steps
below describe HOW, not WHEN.

Creating a release:

1. **Tag & push**: `git tag v0.x.x && git push origin v0.x.x` — triggers `.github/workflows/release.yml`
2. **Curated highlights**: edit the `### Highlights` section in the YAML heredoc (`release.yml` line ~52) — 5-8 key bullet points
3. **Auto-generated changelog**: `generate_release_notes: true` appends full commit list categorized by type (feat/fix/docs/ci) — no manual work needed
4. **Assets automatically included**: `release/*` glob picks up 5 binaries + `flash_command.txt`

### Release body structure (hybrid)

```
## v0.x.x

### Highlights
(curated, 5-8 bullet points — edit per release)

### Packaging
- Full flash assets: bootloader, partition-table, mibee_cam, ota_data_initial, spiffs
- Complete flash_command.txt included in assets

---

(auto-generated changelog appended by GitHub)
```

### DO
- Tag from `main` branch after all changes for the release are merged
- Write curated highlights in present tense, focusing on user-facing changes
- Verify asset count = 6 (5 binaries + flash_command.txt) in the created release
- Test auto-generated changelog by checking the release page after CI completes

### DO NOT
- Hardcode version numbers in `release.yml` — use `$GITHUB_REF_NAME` instead
- Put `body.md` inside `release/` dir — it will be included as an asset
- Set `generate_release_notes: false` — this is what ensures the changelog is complete

### Assets

| File | Offset | Purpose |
|------|--------|---------|
| `bootloader.bin` | `0x0` | ESP32-S3 bootloader |
| `partition-table.bin` | `0x8000` | Partition table (dual OTA + SPIFFS) |
| `mibee_cam.bin` | `0x10000` | Main firmware app |
| `ota_data_initial.bin` | `0x3b0000` | OTA data initializer |
| `spiffs.bin` | `0x3b2000` | Web UI HTML files (6 pages) |
| `flash_command.txt` | — | Full flash instructions + app-only upgrade command |

### Troubleshooting

- **Release body empty or sparse**: check `generate_release_notes` is `true` in the YAML
- **body.md appears as asset**: it was placed in `release/` dir — move it to `/tmp/release-body.md`
- **Missing commits in changelog**: auto-generation uses PR titles or commit messages — ensure commits follow conventional commit format (`feat:`, `fix:`, `docs:`, `ci:`)
- **Wrong version in flash_command.txt**: ensure heredoc delimiter is unquoted `EOF` (not `'EOF'`) so `$GITHUB_REF_NAME` expands

## 2026-09-04 上午：WS 洪水防护 + SD 慢速重试 + record_on_boot（PIT-023）
- **WS 洪水事故**：LAN 某客户端 ~50Hz 发未掩码帧，旧 ws_handler 违例后 `return ESP_OK`
  → httpd 会话不关 → 无限重入打满 CPU0 → IDLE0 饿死 → TWDT 复位 ×19。连锁表象：
  SD `sdmmc_card_init 0x107` 失败"消失"、每次重启后开机自动录制"复活"、85°C+。
  **修复**：违例/recv 失败一律 `return ESP_FAIL` 关会话；WS connect 记录对端 IP。
- **SD 周期重试**：boot init 失败后 stat 探测永不翻转、无恢复路径 → sd_monitor 每 60s
  `storage_remount()` 重试（卡常在数分钟内自愈，本次重烧后自愈已实证）。
- **record_on_boot 配置**（默认 on=家族原行为）：开机自动录像可关；SD 未就绪时不硬启，
  等 sd_monitor 恢复后自动补启。GET/POST /api/config 已暴露。
- MJPEG accept 补 `SO_SNDTIMEO=10s`（PIT-024 家族同步，探测本仓已有）。
- 静态服务 MIME 表补 `.svg`/`.json`（favicon.svg 曾被当 text/html 回退）。
- 统一 logo favicon.svg（四仓同 md5）；web_ui 新增文件需 `idf.py reconfigure`（PIT-026）。

## 2026-09-05：配置子系统迁移到家族契约 v1.0（unify/v1.3）

权威规范：`docs/config-contract.md` v1.0（配套 `docs/api-contract.md` v1.3）。
本板已对齐 ai-thinker a12489b 的逐键 NVS 方案，要点：

- **持久化**：NVS 命名空间 `cam_config` → **`mibee_cfg`**（逐键，`schema_ver`=u16=1）。
  一次性幂等迁移（`migrate_legacy_namespace`）：旧命名空间只读保留作回滚备份；
  迁移时套用全部历史语义（v3 字段改名回退、FTP→webdav、timelapse 兼容、
  v1→v2 xclk/roam 补种、`pw_seed_v1` 密码种子跨命名空间生效）。
  所有键 `_Static_assert` ≤15 字符（PIT-022）；单键写失败只 WARN。
  顺带修复：旧键 `upload_base_path` 实为 16 字符从未持久化成功 → 新键 `webdav_base`。
- **分辨率刻度**：`cam_framesize` 值 = esp32-camera `framesize_t`
  （10=VGA,11=SVGA,12=XGA,13=HD,14=SXGA,15=UXGA；旧 0-5 由迁移函数翻译，
  6/7 测试残留钳到 UXGA）。`CAMERA_RES_FHD/QXGA` 已从枚举删除（热限出局，
  PIT-016）。分辨率变更仍走保存+重启（PIT-019 不变）。AT+CAMRES 值域 10-15。
- **字段改名**（JSON=NVS 语义）：`fps`→`cam_fps`、`timelapse_interval_sec`→
  `timelapse_interval_s`、`motion_idle_interval_sec`→`motion_cooldown_s`、
  `motion_active_interval_sec`→`motion_active_interval_s`、
  `wifi_roam_rssi_threshold`→`wifi_roam_rssi`、`wifi_roam_rssi_gap`→
  `wifi_roam_gap_s`、`upload_base_path`→`webdav_base_path`。GET /api/config
  新增 `schema_version`。
- **timelapse 8 字段家族模型**：timelapse_enabled（总开关，0=连续录像）+
  timelapse_mode（0=静态 1=动态）+ interval/burst/min/max/decay_factor/decay_period。
  旧 2 字段迁移映射：mode 0→en=0/mode=0；mode 1/2→en=1/mode=1（契约 §6.1）。
  动态间隔运行时在 video_recorder.c（min↔max 按 decay 衰减，镜像 ai-thinker
  timelapse.c）；运动信号 = `motion_detector_is_active()`（最小侵入钩子）。
- **motion_enabled**（新增，默认 1）：0 = 抑制 WS motion 事件（触发路径门控）；
  检测任务在动态延时模式下仍运行（它是延时间隔的信号源）——与 ai-thinker
  的"检测照跑不联动"语义一致。
- **RTSP 鉴权独立**：`rtsp_user`/`rtsp_pass`（原用 web_password）；迁移一次性
  种子 rtsp_pass = web_password；rtsp_server.cpp 已切换。GET 掩码 `****`。
  （2026-09-18 契约 v1.9：RTSP 凭据键已随设备级密码一并移除，RTSP 免认证。）
- **onvif_enable**（新增，默认 1）：0 = 不注册 SOAP 处理器 + 不启动
  WS-Discovery；**变更需重启生效**（POST /api/config 响应带提示）。
- **SD provisioning**：wifi.txt 接受家族键名（`wifi_ssid=` 等，旧大写键兼容）+
  契约 §9 红线（NVS 已有凭据时不覆盖）；config/config.txt（契约键名）与
  根目录旧 config.txt 兼容读；one_time 支持首行标记。
- **注意**：`motion_act_int_s`（契约括注键）实为 16 字符超 NVS 上限，四仓实际
  用 `motion_act_s`（与 ai-thinker 一致）；契约文档后续修正。

## 2026-09-06：ESPectre WiFi CSI 运动感知试点（PIT-034，已上板跑通）

**定位**：`components/espectre/`（vendored SDK 3.0.0，GPL-3.0-only——本仓固件
因此整体按 GPLv3 分发，与仓 LICENSE 一致）。集成面：`main/csi_motion.{h,cpp}`
（C 接口，app_main 第 8b 步、wifi_init 之后），`CONFIG_MIBEE_CSI_MOTION`
门控（默认 **n**；`select ESP_WIFI_CSI_ENABLED`）。**门关时 bin 与基线
字节同尺寸（1,670,944B 实测），CI/发布无感**；门开 +76.5KB（OTA 槽余 ~151KB）。

**运行形态**（当前板载配置）：INTERNAL 生成器 ping 网关 @10pps（pps 必须
匹配链路实际 admitted 率，见 PIT-034；ch11 拥塞网 100/20pps 都过不了 70%
槽占用），Lightweight 档，`calibration OK (thr=0.92)`，事件仅打日志
（tag `csi_motion`，1s 心跳含 diag 五级速率），**无 API/契约面**（推广时再动
契约三文档）。SDK 内部日志经 `set_log_sink`（W/E）转发。

**实测账本**：内部堆 52.4→30.4KB（**-22KB**，即 CSI 全开的真实 DRAM 价）；
MJPEG 130s 并存零断连零重启；81.5°C@HD；五轮 Web OTA 迭代零砖。
**vendored 副本相对上游的全部改动**（grep `MiBee` 可见）：CMakeLists 删
mqtt/esp_https_ota/improv REQUIRES + 私有 mbedtls include/宏 + BW 枚举兼容；
`espectre_sdk_version.h` 打版本戳；`device_identity.cpp` sha256 context API；
`csi_frame_identity.cpp` 来源过滤旁路（v6 驱动不填 payload，上游修复后回退）。
**遗留**：motion 状态对真人走动的响应验证（隔夜日志在看）；家族推广需先过
luatos 无 PSRAM 的 -22KB 预算（40-47KB 余量会掉到 ~20KB，贴 15KB 警戒线）；
外部模式 multicast 组 239.255.0.1 未试。



## 2026-09-08：ONVIF Pull-Point 事件服务（契约 v1.5，NVR 运动报警联动）

`main/onvif_events.c/h`：CSI 运动状态转移 → `tns1:VideoSource/MotionAlarm`
通知（Source=CSI、State、Score 0-100），NVR 走 `CreatePullPointSubscription` →
`PullMessages` 轮询（+`Renew`/`Unsubscribe`）。**单订阅模型**（新订阅顶替），
`TerminationTime` 1h、120s 无拉取自动过期；**无长轮询**（handler 立即返回，
esp httpd worker 不阻塞——轮询节奏 NVR 侧定）。事件生成由 config 键
`onvif_events`（默认 0）运行时门控——即商用相机的"运动侦测开关"；订阅服务
本身常注册。CSI 扇出点在 `csi_motion.cpp` 的 `on_motion_state_changed`（与
WS 广播同点）。`GetCapabilities`/`GetServices` 已广告 events_service XAddr。

- **坑（已修）**：新 URI 注册运行时报 `ESP_ERR_HTTPD_HANDLERS_FULL`——
  本板 `max_uri_handlers=32` 早已顶满（27 static + /ws + 2 ONVIF），已提到 40。
  给本板加任何 httpd 端点前先核这个数。
- 探针：`tools/onvif_events_probe.py`（raw SOAP，无三方依赖）；SPA 流媒体页
  新增"ONVIF 运动报警（NVR 联动）"开关（config 无该键的板自动隐藏）。
- 实测（.133）：订阅/轮询 268 次 0 错误；开关经 SPA 与 API 双向读写一致。
  事件实收依赖自然运动（当日 944 次 MOTION），长窗观察交 soak。

## 2026-09-08：CSI 状态 HTTP 回退（契约 v1.6，SPA 胶囊双通道）

`GET /api/status` 增补可选 `csi` 对象（与 `/ws csi_status` 心跳同形同值，
同一快照源 `csi_motion_get_status()`——portMUX 单写者，`on_periodic_update`
~1Hz 写）。动机：n16r8 CSI 常开但无 WS 服务，SPA 胶囊此前无数据通道；本板
WS 为主通道、HTTP 兼作 WS 断连回退，两路并存后到者覆盖。本实现四仓 web_server
源码对齐（ai/luatos stub 恒缺省）。

## 2026-11-09：IR 补光灯（夜视）——/api/led 契约 v1.11 + ir_gpio 可配（v2.2）+ PIT-025 移植

**硬件**：丝印 **D4（=GPIO5**，注意 XIAO 丝印 Dn ≠ GPIOn，D3 才是 GPIO4——
"接 IO4"的直觉会错一针，PITFALLS PIT-061）外接 2×940nm 灯珠，并联各串
220Ω（每路 ~9mA）。940nm 可穿本板 OV5640（实测无有效 IR-cut）。

**实现**（commit feat/ir-led-gpio4 分支）：
- `main/flash_led.c/h`：LEDC PWM（**TIMER_1/CH_1**——TIMER_0/CH_0 被 camera
  XCLK 占用）；brightness 0-100 线性占空比；`flash_led_set_gpio()` 热换脚
  （停 PWM→旧脚 gpio_reset_pin 浮空→新脚接管恢复亮度）。
- `GET/POST /api/led` + capabilities `flash_led:true`（契约 **api v1.11**，
  四仓文档+api_version 同步）。
- day_night mode=2 联动：每采样周期重申（判暗=亮/判亮=灭）；mode 0/1 归
  /api/led 手动（volatile，重启=灭）。**防回授振荡**：IR 点亮把 luma 顶到
  124（暗基准 27-31），常规亮阈值 65/110 都会被顶穿 → IR 激活期间判亮阈值
  `DN_IR_BRIGHT_LUMA=160`。已知边界：极近反光面回授 >160 场景锁黑白
  （day_night_mode=0 手动退出）。
- **ir_gpio 可配**（契约 **config v2.2**，v2.3 扩白名单 **1-6**=XIAO D0-D5）：
  GPIO3（D2）为 strapping（LED 常亮时复位只翻 JTAG 源、不改启动模式，
  owner 2026-11-09 拍板接受注脚入列）；仍排除相机/SD/麦克风/UART0/USB/
  flash/PSRAM 脚（误配撞车甚至砖化）。`POST /api/camera {"ir_gpio":n}` 热生效
  + NVS 持久；SPA 相机页下拉（选项带丝印名；键缺省的板自动隐藏——三姐妹仓
  SPA 已 md5 同步）。
- **ir_brightness 点灯档位**（契约 **v2.3**，1-100 默认 100）：day_night 自动
  模式每周期按此档重申（不再恒 100）；POST 时灯亮着当场调光；SPA 相机页
  滑杆。**两套控制面分工**：共享 LED 页（flash deck，flash_led:true 后本板
  显形）= 运行时 /api/led 手动覆盖（mode 2 下 ≤10s 被引擎按 ir_brightness
  档位改回）；相机页滑杆 = 持久档位。实测 40% 档 luma 124→87（画面仍足量）、
  重启持久、0 值 400。
- **实测（.133，OV5640）**：A/B mean 17.8→115.5（**6.5×**）、JPEG +33%；
  自动模式 hold BW 稳定零振荡；ir_gpio 4↔5 热切换灯灭/复亮实证、重启持久
  实证、白名单外 400 实证。
- **夜间画面偏色（用户观察）**：暗光+IR 彩色模式=粉红（940nm 主要被红通道
  感知，AWB 无法在近单色光下收敛）——mode=2 判暗切 grayscale 即愈；
  偶发全白=灯切换瞬间 AEC 收敛冲击/近距反光饱和（非故障）。
- **PIT-025 移植（exceptions-off 变体）**：vendored `espp__rtsp` 会话创建
  在内部堆紧张时 `std::thread` 抛 system_error → 本仓 CXX 异常关闭，异常桩
  直接 abort 整机（13:45 实捕：RTSP 观看者重连触发 rst:0xc；n16r8 的
  try/catch 在本仓是死代码）。修复=会话创建前内部堆双指标预检（总量 ≥20KB 且最大连续块 ≥10KB 才放行；首版仅总量 12KB 被碎片化击穿后加严）。
  家族教训：vendored 组件的坑修复不会自动传播；exceptions 开/关改变修复形态。

**web_server.c 结构陷阱（本次实踩）**：相机字段在 config 处理器（~451-760，
含 day_night_mode/ir_gpio 等的静默赋值风格）**和**真 camera 处理器
（~2153+，known_keys[] 白名单 + 显式 400 + ignored 回显）**两处都有**——
给 /api/camera 加字段必须改 2153+ 那份，改到 config 份上功能静默不生效
（本次 ir_gpio 首版即中招：POST 被 ignored 吞掉）。

**文档截图工作流（2026-11-09 定型）**：给 UI 文档配图不要直连设备拍——小型
httpd（max_open_sockets=8）扛不住浏览器反复会话（本次实锤：多会话+MJPEG 长连接
把插座池打满 → httpd 自愈探针重启 → 触发一次 recording_task 相机捕获路径的
LoadProhibited 启动循环，最终靠 NVS 擦除+AT+RESTORE 回 AP 模式脱险，根因疑似
相机模组/排线热劣化，待 owner 受控复现）。正道：本地 `python3 -m http.server`
式代理出仓库 SPA 文件 + /api 反代或 mock 演示数据（脱敏从构造上成立：IP/SSID
用演示值），`agent-browser`（headless Chromium）截 `--full` 全页图；live MJPEG
绝不能挂 CSS blur（软渲染合成器会饿死）——视频区换 `/api/capture` 单帧再模糊。
真机实拍帧（夜视对比等）必须全图马赛克后才能入册（PITFALLS PIT-061 截图泄密
教训的延伸）。agent-browser 注入 JS 用 eval 时注意：MutationObserver 回调里改
DOM 必须防重入，否则无限循环卡死页面。

## 2026-11-11：PIT-062 结案——排线接触不良（插拔修复）+ crash_breaker 常驻兜底

**结案**：owner 物理拔插（09:15）后，满压力组合（HD+自动夜视+IR 100%+LAN+
RTSP 客户端）连续 **3h54m 零崩溃**，且是在 **80.5-82.5°C 历史最高温区间**
跑出来的——修复前同负载 11-15 分钟必崩（67-69°C）。芯片温度假设被
1929 采样相关性分析双向否定（更热反而稳定）。IR/档位被 overnight 实证排除
（IR 灭+SVGA 的 LAN-try 照崩）。定性：**相机排线/连接器接触不良，劣化数日，
插拔复位**。**观察哨**：若数周后同签名复发（开机 ~13s 即崩、
`camera_capture → xTimerStart` 同址 backtrace），优先检查连接器氧化/应力，
勿走软件回归排查。

**crash_breaker 三态阶梯保留为常驻兜底**（PR#37）：SAFE（AP-only 生命线，
连续 panic≥3 触发）/ LAN-try（SAFE 干净 60min 后每小时回归）/ RESTORE
（LAN-try 干净 30min 还原用户配置）。部署注意：**serialtap USB 刷写必须
双槽同写（@0x10000 + @0x1e0000）**——otadata 指向哪槽就写哪槽之外的槽 =
新固件静默休眠（2026-11-10 实锤：单槽刷写"成功"但板子跑旧 app，误导排查
一整晚）。USB 刷写时 Web OTA 槽位翻转照常工作，不受影响。

## 2026-12-04：稳定性排查——调度器 assert / 离网 / RTSP 兼容（已烧录验证）

**现场**：设备从 LAN 消失；串口显示 crash_breaker SAFE（panic_cnt=3），配置
SSID=MickeyBeeGT，而现网已改名 MickeyBeeGT3000（-63dBm ch13；MickeyBeeGT 仍
-29dBm ch6）。`allow_ap_fallback=false` → STA 失败即无入口。用 serialtap NVS
离线清 limp 恢复；WiFi 回强信号 MickeyBeeGT。

**根因与修复**：
1. **录制任务退出竞态（真凶，实捕 assert）**：recording_task / sd_writer_task
   先置 `s_task_handle=NULL` 再 `vTaskDelete(NULL)`；`recorder_full_stop` 以
   句柄为空判定退出，窗口内 `vQueueDelete(s_write_q)` 打到仍阻塞在队列上的
   writer → `prvSelectHighestPriorityTaskSMP tasks.c:3642
   (xTaskScheduled==1)` assert（backtrace 全在调度器 + `|<-CORRUPTED`）。
   改为 EventGroup 退出位（任务最后一步置位），两位齐后才释放队列；超时
   宁泄漏队列也不删。
2. **RTSP SDP 非法**：`o=... IN IP4 <host>:<port>` + `c=0.0.0.0` → ffmpeg
   `Invalid data found`。`o=`/`c=` 改用裸 host（端口只留在 control URL）。
3. **MJPEG RTP 非标准**：旧 packetizer 把整段 JPEG 当 scan data、偏移从 0
   起，标准客户端无法重组。改为 RFC 2435：scan 从 SOS 后开始、偏移
   scan-relative、Type=0(4:2:2)、首包 Q=128 后续 Q=96、仅末包 marker。
   ffmpeg TCP 实测解出 1280x720。
4. **RTSP 会话/发送**：`get_num_sessions()` 无锁读 map → 加锁；发送持有全局
   `session_mutex_` → 改 shared_ptr 快照后释放锁再发（一个零窗口客户端不再
   钉死新 SETUP）；移除全局 backpressure 冷却（UDP ENOBUFS 连坐 TCP）；
   移除 per-session 写锁（可能让控制任务卡在 join）。
5. **内部 DRAM 准入**：每路 MJPEG ≈11KB；3 路 + RTSP 会把内部堆压到 ~17KB。
   RTSP 门槛 24KB/7KB；MJPEG 门槛 20KB/8KB，且 RTSP 在场时 MJPEG 上限 2。
   RTSP session/control 栈 8KB→6KB。预算：**3 路 MJPEG 或 2 路 MJPEG+RTSP**。
6. **日志环每行 malloc**（最长 96KB）→ 栈 512B + 截断；用 `s_ring_total`
   修正回绕判定（旧 `s_ring_used<=RING_SIZE` 分支永远成立）。
7. **sdkconfig 可复现性**：`CONFIG_LWIP_TCP_SND_BUF_DEFAULT=49152` /
   `TCP_WND_DEFAULT=32768` 只在生成 sdkconfig 里，clean build 静默退回 5760
   （boot log `tcp tx win: 5760` 实锤）。已落 `sdkconfig.defaults`。
8. **新增 `AT+BRKCLR`**（擦 cam_brk + 重启）：硬件修复后免手工改 NVS，
   避免设备 forever 停在 SAFE 档。

**验证**：AT+BRKCLR 后 panic_cnt=0；MJPEG 连接/断开 ×5 无重启；RTSP TCP
`ffmpeg -t 3` 拿到 4 帧（1280x720），单帧 JPEG 可解码；UDP 可出帧（WiFi 丢包
警告属正常）。

**遗留**：espp TcpSocket 无 SO_SNDTIMEO，零窗口客户端仍可能阻塞 RTSP 发布
线程（新连接 SETUP 已不被全局锁拖死）；3 路 MJPEG 与 RTSP 不可兼得（内部
DRAM 预算）；MickeyBeeGT3000 弱信号（-63dBm）会掉线，优先 MickeyBeeGT
（-29dBm）。

## 2026-12-07：每日 02:00 三连崩 = 日志钩子栈溢出（PIT-065，已烧录验证）

**现场**：12-05/06/07 连续三天 **02:00:1x** 各崩 3 次（每次间隔 13.4s，
第 4 次进 SAFE，03:00 LAN-try、03:31 RESTORE），串口全是
`prvSelectHighestPriorityTaskSMP tasks.c:3642 (xTaskScheduled == 1)`。
02:00 是路由器夜间重启时刻；`4303f2d` 的录制退出竞态修复**没有失效**——
第 2/3 次崩溃时设备连 AP 都没连上，没有 MJPEG/RTSP 客户端，录像任务未启动。

**定位方法**：把 9 次崩溃的前一行日志对齐 → 全部是
`wifi_manager: Retry N (network failures: …, interval 3000 ms)`，且崩溃在
7ms 内。这行日志跑在 **FreeRTOS 软件定时器任务**（`Tmr Svc`，
`CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=2048`）里。回看 12-04 的改动：
日志环钩子为了去掉 per-line malloc，改成了 `char tmp[512]` **栈**缓冲。

**实测证据**（`AT+STKHWM`）：
| 状态 | Tmr Svc 余量 |
|---|---|
| 日志前 | 1260 B |
| 该行日志自身消耗 | 784 B |
| 12-04 版本额外栈缓冲 | +512 B → 合计 1296 B **> 1260 B** |

溢出部分向下踩坏相邻堆块（TCB/链表节点），下一次上下文切换即断言。

**修复**：
1. `log_upload.c` 钩子改 **PSRAM 静态行缓冲 + 0 超时互斥**（抢不到锁就丢
   该行，控制台不受影响）——栈开销归零，顺带消除两核并发写 `s_ring_head`
   的竞态。
2. `CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH` 2048→**3072**，写进
   `sdkconfig.defaults`（clean build 复现性：删 sdkconfig 重建后 diff 仅
   该键变化）。余量 476B → 1420B。
3. 新增板级扩展 **`AT+WIFIDROP`**（主动断 STA，复现 AP 重启路径；不改配置、
   自动重连）与 **`AT+STKHWM`**（`Tmr Svc`/`sys_evt`/`ipc1`/`esp_timer`
   栈高水位，字节）。没有前者就只能等真实 AP 重启才能回归这条路径。

**验证**：`AT+WIFIDROP` ×4（其中一次挂着 2 路 MJPEG + RTSP）零重启零
assert；`Tmr Svc` 余量 1420B；`/api/logs` 日志环内容正常。

**教训**：vprintf 钩子给**全系统每个任务**加栈开销，必须按最小栈任务
（2KB）做预算；改日志格式/钩子后先跑 `AT+STKHWM` 看余量，不要只确认
"控制台能打印"。

## 2026-12-07：第二台 seeed（asus 节点，OV3660）接入管理

**设备**：MAC `74:4d:bd:98:82:18`，挂在 notebook-asus 的 `/dev/ttyACM0`
（serialtap 设备名同为 `esp32s3-jtag`，靠 peer 区分）。`SELFTEST:
board=seeed-esp32s3-cam sensor=0x3660`——同型号板、不同传感器，驱动自动
识别；分辨率被 `CAMERA_RES_BOARD_MAX` 钳到 **UXGA**（旧固件跑的 FHD）。

**入网前的状态**：`v0.3.0-60-g0b4a3fd-dirty`（**2026-07-22**，落后 main
207 个提交），没有 AT 控制台（`at_command.c` 9 月才加）、没有
crash_breaker、TCP 窗口还是 6080。自 12-02 起连续 5 天连不上 WiFi
（`retry 6962`），且无任何远程配置入口 → 只能串口救。
旧 app 备份：`tmp/old-app-asus-board-20260722.bin`（3.8MB，两槽）。

**已做**：停采集 → esptool 备份 → 全量刷 `v0.4.0-62-gad3b264`
（bootloader/分区表/app×2/ota_data/spiffs，**不动 NVS**）→ 恢复采集。
`AT+WIFI=MickeyBeeGT,<从 .129 NVS 取的同一份凭据>` 已落 `mibee_cfg`。
注意：**`AT+WIFI?` 报的是"当前已连接"的 SSID**（见 `at_port_wifi_info`），
离线时显示 `ssid:(unset)` 属正常，不代表配置没存进去。

**遗留（硬件，非固件）**：刷完仍关联不上，`state: auth -> init (0x200)`
每次**恰好 1.003s**（认证请求无响应，非密码错——WPA2 密码在后续四次握手
才校验）。同位置 RSSI 对照（asus 网卡 vs 本板）：

| SSID | asus | 本板 | 差 |
|---|---|---|---|
| MickeyBeeGT | -49 | -76 | 27 dB |
| MickeyBeeGT3000 | -48 | -81 | 33 dB |
| env-station | -69 | -82 | 13 dB |

强信号统一低 24–33 dB、弱信号被 -83 底噪截平。

**决定性测试（2026-12-07 晚）：让它自己当 AP，量它的发射。**
`AT+RESTORE` → 空 SSID → `wifi_start_ap()`（ch6 / BW20 / 20dBm，
SSID=`MiBee Cam-8219`）。20–30cm 外的 asus 网卡扫到 **24 个 BSS**（最强
-48dBm，含 ch13 的 AP），**完全没有 `MiBee Cam-8219`，也没有任何
`74:4d:bd:*` OUI**。一个 20dBm 的 AP 在 20cm 处本该是全场最强（-20~-40dBm），
扫不到 ⇒ **发射链路基本失效**，同时接收低 27dB ⇒ 收发共用的天线/馈线通路
断了，不是距离/遮挡/密码/AP 黑名单。测试后已用 `AT+WIFI` 恢复 STA 配置。

**最可能原因**：u.FL 座子的机械开关卡在"外接"位（用过外接天线后没回弹），
板载 PCB 天线被断开、外接口悬空 → 两头都不通。其次是天线走线/匹配元件
损坏（板子摔过、进过水、ESD）。

**结案（2026-12-09）**：owner 接上外接天线后**立即恢复**：
`MickeyBeeGT -76dBm → -37dBm`（**+39dB**），可见 AP 从 5 个 → 18 个，
设备连上并以 `192.168.63.174` 在线。证实是天线通路（座子开关/悬空）问题，
不是芯片 RF 前端损坏。随后用 Web OTA 把它从 `v0.4.0-62` 升到
`v0.4.0-66-g031d435`（带上 12-08 的画质/RTSP 修复），并配 HD / q11 /
锐度 1 / 自动夜视 / IR 100：实测 MJPEG **8.9fps @ 1280x720**、
RTSP TCP 5s 出 10 帧、芯片 **51°C**（比 .129 的 70°C 凉很多）。
**两台 seeed 现在都在线纳管**：`.129`（rpi400，OV5640）与
`.174`（notebook-asus，OV3660）。

## 2026-12-08：画质优化 + 日志可诊断性（q11 / 锐度转正 / 昼夜探针）

**画质三件事**：
1. **昼夜引擎锁死黑白 21 小时**（12-07 16:02 切 BW 后，到 12-08 13:22 一直是
   黑白 + IR 灯常亮）。根因：IR 点亮后画面 luma 恒 ~110，稳稳落在
   `[DN_DARK_LUMA=40, DN_IR_BRIGHT_LUMA=160]` 死带里 → `confirm_cnt` 永远
   归 0，白天也无从判亮。修：黑白期间每 **10min 关 IR 1.2s** 采一次纯环境光
   （`probe_ambient`），越过 65 就切彩色并释放 IR；首次探针在启动后 30s。
   实测（手动 BW → 切自动）：40s 内回彩色，日志
   `ambient probe (IR off): luma=114 thr=65` → `auto switch -> color`。
   顺带修：`camera_set_day_night(mode=2)` 现在直接返回——旧行为在每次
   `POST /api/camera` 都走"恢复彩色"分支，夜间改任何相机参数画面会闪彩色
   ≤10s。
2. **画质旋钮转正**：`cam_brightness/contrast/saturation/sharpness` 在
   NVS + `POST /api/camera` + SPA 里存在已久，但 **`GET /api/camera` 从不
   回显**（SPA 见不到键就把整行 `hidden`）**而且值从未写进传感器**——
   四根滑杆从来没显示过，更没生效。现在：init 末尾 + POST 改动都调
   `camera_apply_image_settings()` 落 ISP；黑白时跳过饱和度（OV5640 的黑白
   实现就是清零 CMX 色度行，写饱和度会破坏黑白）。实测锐度边缘方差
   （1280x720 同场景）：-1→98.2、0→103.5、**+1→110.2**、+2→113.2，
   默认 +1。
3. **默认 JPEG 质量 18 → 11**（设备侧 13→11；比较值越小越好）。同场景
   单帧：q13 38.5KB / q12 39.2KB / **q11 43.0KB** / q10 44.6KB
   → 比 q13 只 +12% 带宽（@12fps ≈4.1Mbps）。q10 留给 UI 手动。

**日志可诊断性**（96KB 环此前约 5h 被冲掉，故障现场留不住）：
4. `day_night` 的 `luma=N hold X` 从 **10s 一条降到 60s 一条**
   （`DN_HOLD_LOG_EVERY=6`，约 -86% 行数）。
5. SD 重挂载失败退避 **60s → 2min → 5min → 10min**（成功即回落 60s）。
   没插卡时原实现每 60s 硬试一次，`vfs_fat_sdmmc` 每次刷 2 行 ERROR，
   ~3000 行/天；插卡恢复仍在 ≤10min 内被发现。

**02:00 现场验证（12-08）**：路由器夜间重启 → WiFi 断 → retry 1/2/3/4 →
02:01:08 自己连回，**0 assert / 0 重启**。12-04（录制退出竞态）与
12-07（日志钩子栈溢出）两次修复在真实场景收口。

6. **RTSP 准入门槛按实测修正**（`components/espp__rtsp/src/rtsp_server.cpp`）：
   旧 24KB/7KB 是 12-07 在"空闲 30KB"时定的；12-08 实测本板空闲内部堆
   只有 **23559B**（1s×24 采样，瞬态 21.5-22.8KB），门槛比基线还高 →
   **没人看的时候 RTSP 也在随机被拒**（13:40 实测 total=19427/21387B
   < 24576B），NVR 侧就是"偶尔连不上"。而 feed 任务（rtsp_video/audio
   6KB×2）在 server_start 时已常驻，**新连接只需 6KB 控制任务栈**。
   现改为 **20KB / 6656B**：空闲与 1 路 MJPEG 稳定通过；2 路 MJPEG 时
   实测最大连续块恰好 6656B（旧 7168 差 512B 被拒）。分配失败走
   `Task::start()` 返回 false 的既有优雅路径。
7. **组合预算收紧为"RTSP + 1 路 MJPEG"**（`mjpeg_streamer.c`）。内存门槛
   过了不代表链路能过：2 路 MJPEG（q11 ≈4.1Mbps/路）+ RTSP 把空口打满，
   RTSP interleaved 发送进 backpressure → ffmpeg 成功率实测只有 **1/3**
   （3 轮 soak：183/0/183）。改为 RTSP 在场时 MJPEG 上限 2→**1**，第二路
   浏览器拿到确定的 **503**（理由入日志），实测 **1 MJPEG + RTSP 3/3**。
   单独 2-3 路 MJPEG 不受影响。

8. **espp socket 短写修复（PIT-069，已 vendor）**：`TcpSocket::transmit()`
   原来只调一次 `write()` 且判据 `n >= 0`——**短写也算成功**，TCP-interleaved
   的 `$`+channel+len 帧被截断后客户端流永久错位（"偶发 Invalid data /
   长时间拉不出帧，重连才好"的另一半根因）。现把 `espp__socket` vendor 到
   `components/espp__socket`（与 `espp__rtsp` 同套路），`transmit()` 改成
   **write-all**：短写续写剩余字节、`EINTR` 重试、`EAGAIN` 在
   `SO_SNDTIMEO=2s` 下重试、总截止 5s；仍未写完则标记断开返回 false
   （调用方丢会话，客户端重连），绝不把半帧当成功。
   `main/idf_component.yml` 的 `espp/socket` 用 **`override_path`** 指向本地
   副本（注册表版本不再下载）。

**验证口径**：`GET /api/camera` 四键齐全且非 null；`Image settings: ...
applied 4/4` 在 boot 与每次 POST 后出现；`ambient probe` 日志；
RTSP 0 路/1 路 MJPEG 均 3/3；第 2 路 MJPEG 得 503；组合负载零重启零 assert。

## 2026-12-09：远程诊断的分层保留（部署后无 USB 的可观测性）

**背景**：设备最终会拔下 USB 部署到别处，串口/serialtap 都不再可用。
可观测性必须由固件自己把信息送到网络日志系统（VictoriaLogs 的
`/insert/jsonline`，或其他接受 NDJSON POST 的收集器；serialtap 是 USB
采集中间件，部署后不适用）。配置：`POST /api/config`
`{"log_upload_url":"http://host:9428/insert/jsonline"}` 后再
`{"log_upload_en":true}`（同一请求里改 URL + 开启会被强制关掉，需两步）。

**三层保留策略**（`main/log_upload.c`）：

| 层 | 存储 | 内容 | 生存期 | 写频 |
|---|---|---|---|---|
| Hot | 96KB PSRAM 环 | **全部**日志 | 断电即失，约数小时回绕 | 每行日志 |
| Warm | NVS `cam_evt`，16 条×160B | **重要事件**：assert/Guru/Backtrace/看门狗、crash_brk、SELF-HEAL、昼夜切换、WiFi 连上/断开、SD 初始化失败、OTA | 跨重启、跨断网 | 有新事件且 ≥60s 一条 |
| Cold | NVS `cam_brk`，8 条 | 每 5min 的 heap/temp 快照 | 跨重启 | 5min |

**硬件影响（设计红线）**：
- 日志钩子（`ring_tee_vprintf`）跑在**任意任务上下文**（包括 2KB 栈的
  定时器任务、panic 路径）：只做分类 + `memcpy`，**绝不写 flash、绝不阻塞**。
- Warm 落盘只在 health 任务里做：有新事件才写、60s 限频、单条 ≤160B。
  实测一次事件风暴（断链 + 昼夜两次切换）只落 7 条、一次 commit。
- NVS 状态日志由 55s 降到 5min（24x7 的磨损与缓存停顿）。
- 需要丢弃时**只丢 Hot**（钩子拿不到行锁就丢该行）；Warm/Cold 数量有界，
  不会因日志量增长。

**上传**：
- 开机报告（带上次重启的 NVS 日志 + 全部未确认 Warm 条目）。
- 周期上报（10min，失败指数退避到 60min 封顶；WiFi 未连跳过）。
- 增量游标：Hot 只发上次成功之后的新增（`s_uploaded_total`），Warm 用
  NVS `eupl` 游标，**HTTP 2xx 之后才前进** → 断网期间不丢、恢复后不重复。
- 堆门槛：内部堆 ≥12KB 且连续块 ≥5KB 才起上传任务（6KB 栈 + http 缓冲），
  否则本轮跳过。

**/metrics 同步补齐**（此前 `esp_rtsp_clients` 是硬编码 0）：
`esp_internal_heap_min_free_bytes`（启动后历史最低，实测曾到 2795B）、
`esp_internal_heap_largest_block_bytes`、`esp_wifi_disconnect_total`、
`esp_wifi_retry_total`、`esp_mjpeg_clients/reject_total`、
`esp_daynight_{samples,switch,probe,probe_bright}_total`、
`esp_task_stack_hwm_bytes{task=…}`。缓冲改 PSRAM 分配并扩到 16KB
（原 8KB 内部堆已用 7721B）。

## 2026-12-11：三天运行复盘（12-09 ~ 12-11）

| 日期 | .129 (OV5640) | .174 (OV3660) |
|---|---|---|
| 12-09 | 调试日（多次刷写）；两次 abort 均在调试窗口内 | OTA 6 次（我方操作） |
| 12-10 | **全天 0 重启 0 assert** | **全天 0 重启 0 assert** |
| 12-11 | 1 次 assert（采集代重叠，PIT-071，已修） | 1 次 abort（RTSP pthread 创建失败，PIT-025 残余） |

**已修（v0.4.0-72-g844d426）**：PIT-071 采集代生命周期串行化 +
WiFi 重连定时器"连上即停"（此前已连接状态下每 60s 仍 `esp_wifi_connect()`，
数天累计 `Retry 551`，持续搅动 lwIP 缓冲与内部堆）。

**优化结论**：
- 稳定性：02:00 路由器重启连续 3 天不再触发崩溃（12-08 起）；12-10 全天零事件。
- 内部堆：空闲基线 ~23.5KB，历史最低 2.8-4.7KB 出现在启动瞬态；
  `esp_internal_heap_min_free_bytes` 可在 /metrics 跟踪。
- 温度：.129 52-68°C（随推流负载），.174 55-60°C。
- 遗留：RTSP 会话 churn（外部客户端每分钟重建）是堆抖动主源；
  `espp__task` 的 `std::thread` 失败会 abort（建议后续 vendor 改
  `xTaskCreate`）。

## 2026-12-11（续）：espp Task 改 xTaskCreate + 日夜死带补漏

1. **espp__task vendor 并改写 ESP 分支**（PIT-072）：`std::thread` 在
   `-fno-exceptions` 下创建失败即 abort（12-11 asus 板实捕）。改用
   `xTaskCreatePinnedToCoreWithCaps`（失败返回 false）+ 退出信号量 join。
   `main/idf_component.yml` 不需要改（`components/` 本地副本自动优先于
   managed 组件，实测 build.ninja 引用了本地路径）。
2. **日夜死带补漏**（PIT-066 后续）：IR 灭时暗门槛 40 → 65（无回授风险），
   避免 [40,65] 死带里停在"彩色 + IR 灭"。实测 luma=41 的暗房间 20s 内
   切 BW+IR（luma 108），探针 `fresh=1 luma=18` 正确判暗并恢复 IR。
3. RTSP 实测：重启后连续 2 次会话成功，第 3 次因内部堆（min 2267B）被门槛
   拒绝——这是既有的内部 DRAM 预算边界（PIT-068），非本次回归；任务创建
   路径无 abort、无 pthread 错误。

## 2026-12-11（晚）：全任务栈审计 + 内部 DRAM 回收

**做法**：`AT+STKHWM` 扩展为全任务快照（`uxTaskGetSystemState`，需
`CONFIG_FREERTOS_USE_TRACE_FACILITY=y`，已落 defaults），在空闲与
MJPEG+RTSP+全 API 负载下各测一次，按"最坏观测值 + 余量"裁剪：

| 任务 | 原栈 | 负载下余量 | 新栈 |
|---|---|---|---|
| recorder | 10240 | 8652B | **8192** |
| httpd | 16384 | 8560B | **12288** |

结果：内部堆空闲基线 ~23.5KB → **41KB**（重启后实测），全部 11 个 API
端点 200，裁剪后负载余量 recorder 6.6KB / httpd 4.5KB。其余任务
（wifi/tcpip/mjpeg_cli/Tmr Svc/esp_timer…）余量已合理，未动；
sd_writer（余 7.4KB）无 SD 卡无法验证写盘路径，保守保留。

**RTSP 组合压力**：1 路 MJPEG + RTSP 3 次尝试 2 次成功（修前最差 1/3）。
残余失败仍是发送背压（两路并发发送 + 空口拥塞时 5s 截止被击穿），
属已知边界。
