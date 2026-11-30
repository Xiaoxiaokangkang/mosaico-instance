# voice_pet2 技术架构

本文档详解 voice_pet2 的组件职责、运行时数据流、内存布局和关键实现点。

## 1. 总体架构

```
┌─────────────────────────────────────────────────────────────────┐
│                          main.c                                  │
│                     （组合根 / app_main）                         │
└─────────┬──────────────┬──────────────────┬──────────────────────┘
          │              │                  │
          ▼              ▼                  ▼
   ┌─────────────┐  ┌──────────────┐  ┌─────────────┐
   │  app_display │  │   app_net     │  │ app_voice    │
   │  (LCD init)  │  │ (Wi-Fi+LLM)  │  │ (离线语音)  │
   └─────────┬───┘  └──────┬───────┘  └──────┬──────┘
             │             │                  │
             │             │  chat/时钟       │ 回调 (WAKE / PHOTO / LIGHT_ON ...)
             │             │                  │
             ▼             ▼                  ▼
          ┌─────────────────────────────────────────┐
          │              app_pet                    │
          │     （UI 控制器 + 命令分发中心）          │
          └──────┬─────────────────┬───────────────┘
                 │                 │
                 │ 拍照             │ 控灯
                 ▼                 ▼
          ┌───────────┐      ┌───────────┐
          │app_camera │      │  app_led   │
          └───────────┘      └───────────┘

共享依赖：
  ├── esp-mosaico-bsp（mosaico_module_camera / mosaico_module_interact）
  ├── esp-sr（WakeNet9 + MultiNet7，model 分区）
  ├── esp-gsp（UI bundle）
  └── esp_iris（Recovery / Vibe Mode 配网共享凭证）
```

## 2. 启动时序（app_main）

```
app_main()
  │
  ├─ esp_iris_boot_probe()          ← 检测 Recovery 模式
  ├─ nvs_flash_init()
  ├─ iris_ota_support_start()        ← 保持 Recovery RPC 可用
  │
  ├─ app_net_start()                 ← Wi-Fi STA 启动，异步连接
  │   └─ 连上后异步 start_time_sync() → 10 秒超时的 SNTP（主路径）
  │
  ├─ ui_bundle_open()                ← 打开 ui_apps 分区 GSPB
  ├─ app_display_init()              ← CO5300 480x480 LCD
  ├─ iris_screen_mirror_init()
  ├─ esp_gsp_esp_lcd_start()         ← GSP 渲染管线启动
  ├─ app_pet_create()                ← 绑定 GSP handle，初始化 UI 对象
  │
  └─ app_voice_start(on_voice_event) ← AFE + WakeNet + MultiNet
      └─ 创建 2 个 PSRAM 栈任务：feed_task / detect_task
```

## 3. 命令分发流程

```
用户说话
    │
    ▼
app_voice.detect_task
    │  AFE.fetch → WakeNet → MultiNet.detect
    │
    ├─ WAKENET_DETECTED → 回调 APP_VOICE_EVT_WAKE → app_pet.start_listening()
    │                                                    （显示闪烁圆点 + 启动定时器）
    │
    ├─ ESP_MN_STATE_DETECTED → 回调具体事件 → app_pet_handle_voice_command()
    │   ├─ APP_VOICE_EVT_PHOTO     → app_camera 任务 → 显示照片层
    │   ├─ APP_VOICE_EVT_LIGHT_ON  → app_led_set_first(true)  ← 不走网络
    │   ├─ APP_VOICE_EVT_LIGHT_OFF → app_led_set_first(false) ← 不走网络
    │   ├─ APP_VOICE_EVT_TIME      → app_net_time_str()
    │   ├─ APP_VOICE_EVT_TIMEOUT   → 回空闲
    │   └─ 其他（JOKE/CHAT/...）  → app_net_chat()
    │                              └─ HTTPS round-trip → 解析 Date 头 → settimeofday()
    │                              └─ 回调 → show_reply() 多行显示
    │
    └─ ESP_MN_STATE_TIMEOUT → 回空闲
```

## 4. 组件职责详解

### app_pet — UI 控制器 + 分发中心
- **唯一状态持有者**：GSP handle、闪烁圆点定时器、是否正在听、UI 可见层
- **语音事件入口**：所有语音命令的统一派发者。**硬控类（LIGHT_ON/OFF、PHOTO）不进大模型**，直接调硬件层
- **UI 驱动**：`dot_tick()` 用 `esp_timer` 每 280ms 取反 dot visibility（GSP 不支持 opacity 动画）
- **回复显示**：`show_reply()` → GSP bind 到 `reply_text`，label 必须 `text_align: left` + `overflow: clip` 才能正确显示多行

### app_voice — 离线语音管线
- **AFE → WakeNet9 → MultiNet7** 三阶段流水线
- 2 个任务（pin 到不同核 + PSRAM 栈）：feed_task 喂 PCM，detect_task 拉结果
- **命令词表** 在 managed_components 的 `commands_cn.txt`，修改后必须删 `build/srmodels` 强制重打 `srmodels.bin`
- MultiNet 超时 6 秒

### app_net — 网络 + 时钟
- **Wi-Fi 从 Vibe Mode 共享凭证**（NVS），无硬编码 SSID/密码
- **Chat 走 OpenAI 兼容接口**，只发 system + user，不存 history
- **时钟双路径**：
  1. SNTP 尝试 `pool.ntp.org` + `ntp.aliyun.com`，10 秒超时（很多家庭网络 UDP 123 被封）
  2. **主路径**：每次 `app_net_chat` HTTP 响应后解析 `Date` 头 → `settimeofday()`。因为走的是大模型的 HTTPS 443 通路，**100% 可用**
- mbedtls 强制 PSRAM buffer，见下文内存策略

### app_led — 右槽互动板控制
- 懒打开：`mosaico_interact_open(MOSAICO_MODULE_MGR_SLOT_RIGHT)`
- 只控第 1 颗 LED（index 0），其余 5 颗不动
- 暖白 RGB `(255, 214, 170)`，板级亮度 255（最亮）
- 板缺失时返回 ESP_ERR_NOT_FOUND，`app_pet` 显示友好提示

### app_camera — 左槽相机
- Mosaico BSP DVP 采集，`bsp_camera_capture()` → RGB565 帧
- 逆时针 90° 旋转后提交给 GSP 照片层
- 采完释放相机句柄，避免长时间占用 DVP 总线

## 5. 分区表（16MB Flash）

| 分区 | 偏移 | 大小 | 用途 |
|------|------|------|------|
| bootloader | 0x0000 | 24 KB | ROM 升级器 |
| partition_table | 0x8000 | 12 KB | — |
| ota_data_initial | 0x9000 | 8 KB | OTA 状态 |
| vibe_mode | 0x20000 | 1.75 MB | 保留：Recovery/Vibe 模式镜像 |
| main_app | 0x210000 | 7 MB | **voice_pet2 主应用** |
| model | 0x900000 | 6 MB | WakeNet9 + MultiNet7 模型（srmodels.bin） |
| ui_apps | 0xF00000 | 1 MB | 可热更新 UI bundle |
| nvs | — | 24 KB | Wi-Fi / LLM 凭证、时钟同步标志 |

## 6. 内存策略

ESP32-S31 内部堆 ~60KB，是唯一真稀缺资源。

| 区域 | 策略 | sdkconfig |
|------|------|-----------|
| mbedtls TLS session buffer | PSRAM + handshake 后 shrink | `MBEDTLS_EXTERNAL_MEM_ALLOC=y`, `MBEDTLS_DYNAMIC_BUFFER=y` |
| ESP-SR AFE working buffer | PSRAM | `AFE_MEMORY_ALLOC_MORE_PSRAM` |
| voice feed/detect task 栈 | PSRAM | `xTaskCreate...WithCaps(... MALLOC_CAP_SPIRAM)` |
| HTTP 响应 buffer (16KB) | PSRAM | `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)` |
| Wi-Fi RX buffer | 压到 10 个 | `ESP_WIFI_STATIC_RX_BUFFER_NUM=10` |
| 其他静态数据 | 内部堆 | — |

**如果看到 `Malloc failed` 或 `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` < 20KB**，优先看 mbedtls 和 Wi-Fi 相关 sdkconfig。

## 7. GSP UI 限制 & 绕行

ESP-GSP 是声明式 UI 框架（非 LVGL），有几个硬性限制：

| 想做 | 不能做的原因 | 正确做法 |
|------|-------------|---------|
| 容器 opacity 动画 | `gsb_engine` 会 `Invalid GSB render effects` → UI 加载失败 → 启动回退循环 | 用 `bind: "visible"` + 定时器做显隐切换 |
| 动态 label color | 同上 | 切换多个 label 覆盖层 |
| 单行居中显示长回复 | `text_align: center` 不支持自动换行 | `text_align: left` + `overflow: clip` + h≥120 |

当前 [main.json](file:///Users/kangkangzai/Documents/Trae-CN/temp_20261126_01/esp-mosaico-vibe/projects/voice_pet2/components/app_pet/ui/main.json) 里闪烁圆点就是用 280ms 定时器 + visible toggle 实现的。

## 8. 命令词格式（MultiNet7）

```
# commands_cn.txt 格式：id,拼音（小写，空格分隔音节）
1,jiang ge xiao hua      # 讲个笑话
2,pai zhao                # 拍照
3,da kai deng            # 打开灯
15,kai deng               # 开灯
16,ba deng da kai         # 把灯打开
...
18,ba deng guan diao      # 把灯关掉
```

- id 必须从 1 递增（0 保留给超时）
- 拼音用空格，不要连写
- 修改后必须 `rm -rf build/srmodels` 强制重打 `srmodels.bin`

## 9. 设备状态机（简化）

```
  ┌─────────┐ 唤醒    ┌──────────────┐ 命令进来   ┌──────────┐
  │ IDLE    │ ──────► │ LISTENING    │ ────────► │ EXECUTING│
  └────┬────┘         └──────┬───────┘  或超时    └────┬─────┘
       │                     │                          │
       │ ◄──── 定时器超时 ──┘                          │
       │                                                │
       └──────── 命令执行完毕/回复显示完 ───────────────┘
```

`app_pet.state.listening` 用 `atomic_bool` 做跨任务安全访问，因为语音回调跑在 detect_task，UI 操作跑在 GSP 渲染任务。

## 10. 常见坑位

| 现象 | 根因 | 解法 |
|------|------|------|
| UI 一直卡启动界面 | GSP bundle 加载失败（通常因为 JSON 里写了动态 opacity/color） | 检查 main.json 所有 bind_target 只允许 `visible` |
| 构建后模型没更新 | esp-sr 的 `srmodels.bin` 没检测到 commands_cn.txt 时间戳变化 | `rm -rf build/srmodels` 再 build |
| 刷机后 app 分区 overflow | main_app 分区 7MB 够，vibe_mode 保留给 Recovery，不要碰 | 看 partitions.csv 确认 |
| SNTP 永远超时 | 家庭 Wi-Fi 封 UDP 123 | 依赖 HTTP Date 头，SNTP 只是备选 |
| 说"开灯"没反应 | 命令 id 没注册到 app_pet 的 switch case | 检查 VOICE_COMMANDS 表和 commands_cn.txt 一致 |
| 相机黑屏不显示 | DVP 被占用没释放 | 采完必须释放 camera handle |
| 回复只显示一行 | label text_align 是 center 或 overflow 默认 clip | 改 left + h≥120 |
| `Malloc failed` / UI 渲染卡住 | 内部堆 < 20KB | 检查 mbedtls / Wi-Fi / ESP-SR sdkconfig，必要时加 PSRAM buffer |

## 11. 相关文件索引

| 用途 | 文件 |
|------|------|
| 组合根 | [main/main.c](../main/main.c) |
| UI 控制器 + 分发 | [components/app_pet/app_pet.c](../components/app_pet/app_pet.c) |
| 离线语音 | [components/app_voice/app_voice.c](../components/app_voice/app_voice.c) |
| 相机 | [components/app_camera/app_camera.c](../components/app_camera/app_camera.c) |
| LED | [components/app_led/app_led.c](../components/app_led/app_led.c) |
| 网络 + 时钟 | [components/app_net/app_net.c](../components/app_net/app_net.c) |
| GSP UI 声明 | [components/app_pet/ui/main.json](../components/app_pet/ui/main.json) |
| MultiNet 命令词 | [managed_components/.../commands_cn.txt](../managed_components/espressif__esp-sr/model/multinet_model/fst/commands_cn.txt) |
| 应用层 sdkconfig | [sdkconfig.application.defaults](../sdkconfig.application.defaults) |
| 分区表 | [partitions.csv](../partitions.csv) |

## 12. 外部依赖

| 组件 | 仓库 | 说明 |
|------|------|------|
| esp-mosaico-bsp | espressif/esp-mosaico-bsp | 互动板、相机、板级抽象 |
| esp-mosaico-utils | espressif/esp-mosaico-utils | gsp_bundle、gsp_iris、system_update cmake |
| esp-sr | espressif/esp-sr | WakeNet + MultiNet 模型 |
| esp-gsp | espressif/esp-gsp | 声明式 UI 引擎 |
| esp_iris | espressif/esp-iris | Recovery + Vibe Mode 配网共享 |
