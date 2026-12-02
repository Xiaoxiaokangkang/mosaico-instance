# V4 · 团团（Tuántuan）

> ESP32-S31 上的语音桌宠：会听、会说、会控灯、会拍照，并把大模型的回答显示在自己的小屏幕上。

`团团` 是一只住在 ESP-Mosaico 480×480 圆角屏里的黄色团子。你对着它说话，它把录音发给同一局域网内的电脑，电脑上的主机服务负责语音识别和大模型对话，再把回答文字送回来显示；如果这句话是"把灯调成蓝色"或"拍张照"，它还会真的去点灯、开相机。

本目录是完整的可编译工程，与 `v3-wasp-2` 同级，依赖以下方 `submodule/` 中的固定版本组件。

---

## 目录

- [1. 它长什么样](#1-它长什么样)
- [2. 硬件清单](#2-硬件清单)
- [3. 系统架构](#3-系统架构)
- [4. 完整技术路径：从一句话到屏幕上的文字](#4-完整技术路径从一句话到屏幕上的文字)
- [5. 功能实现一：开关灯](#5-功能实现一开关灯)
- [6. 功能实现二：拍照并显示](#6-功能实现二拍照并显示)
- [7. 内存与稳定性：踩过的坑](#7-内存与稳定性踩过的坑)
- [8. 目录结构](#8-目录结构)
- [9. 从零跑起来](#9-从零跑起来)
- [10. 已知限制](#10-已知限制)
- [11. 许可](#11-许可)

---

## 1. 它长什么样

| 状态 | 屏幕表现 |
| --- | --- |
| 待机 | 黄色圆团子 + 豆豆眼 + 腮红，气泡「你好呀，我是团团～」 |
| 录音中 | 状态栏「我在听…」，表情变思考 |
| 思考中 | 状态栏「让我想想…」 |
| 回答 | 气泡显示大模型返回的文字（任意中文，运行时字形） |
| 拍照 | 照片铺满屏幕，点任意位置回到团子首页 |
| 灯 | 右槽交互模块上 6 颗 WS2812，支持颜色/亮度/呼吸/彩虹/闪烁/关闭 |

界面由 GSP 场景描述（`components/app_pet/ui/main.json`），C 控制器只做属性切换，动画和表情都是预绘制变体的可见性切换。

---

## 2. 硬件清单

| 部件 | 说明 |
| --- | --- |
| ESP-Mosaico 主板（CoreBoard） | ESP32-S31，16MB PSRAM、16MB Flash、480×480 CO5300 AMOLED + CST9217 触摸、ES8311 音频编解码 |
| 摄像头模块 | **左槽 H2**（EEPROM 0x50），本机为 V1.4（SC101IOT，1280×720 UYVY） |
| 多功能交互模块 | **右槽 H1**（EEPROM 0x51），6 颗 WS2812（GPIO38） |

> 插槽是硬约束：摄像头模块**只能插左槽**，且它和交互模块在左侧共用了大量 GPIO；把交互模块放右槽，两者才互不冲突。

---

## 3. 系统架构

```
┌─────────────────────────────┐            ┌──────────────────────────────┐
│  ESP-Mosaico (ESP32-S31)    │            │  主机服务 deskpet-host (Mac)  │
│                             │            │                              │
│  GSP UI ── 团子/气泡/照片    │            │  /v1/listen  faster-whisper  │
│  app_pet     (纯 UI 控制器)  │  HTTP/JSON │  /v1/chat    DeepSeek + 工具  │
│  app_assistant  业务编排     │ ◄────────► │  /v1/tts     macOS say(可选) │
│  app_net    WiFi/mDNS/HTTP  │   局域网    │  /v1/photo   预留            │
│  app_display 面板/触摸       │            │                              │
│  app_config  Vibe 共享配置   │            │  本地命令层（确定性动作）      │
└─────────────────────────────┘            └──────────────────────────────┘
```

分工原则：

- **设备端不放任何云服务密钥**。设备只会连接局域网里的主机服务；DeepSeek 的 key 只存在主机上。
- **主机负责"聪明"**：ASR、大模型、工具调用编排。
- **设备负责"在场"**：录音、显示、控灯、拍照。

---

## 4. 完整技术路径：从一句话到屏幕上的文字

这是整个项目的主干，分 8 步。

### 步骤 1：触发

屏幕上是一个 GSP `button`「按住说话」。点击后 `app_pet` 在 GSP 事件里回调 `app_assistant_talk()`，只是给信号量放行，**不在 UI 线程做任何耗时操作**。

### 步骤 2：录音（设备）

`app_assistant` 的工作任务唤醒后：

```
ESP_CODEC(ES8311) 麦克风 → 16 kHz / 16-bit / 单声道 PCM
→ 录 4 秒（固定时长，无 VAD）
→ 在 PSRAM 拼出 44 字节 RIFF/WAVE 头
```

### 步骤 3：上传（设备 → 主机）

```
POST http://<host>:8787/v1/listen
Content-Type: audio/wav
Body: 原始 WAV 字节（不是 multipart）
```

> 用原始字节而不是表单，是因为主机侧直接把请求体当 WAV 解析；这也是踩过的坑之一。

### 步骤 4：ASR（主机）

`faster-whisper`（`small`，中文）：

```
WAV → numpy 解码 + 重采样到 16 kHz（绕开 PyAV 版本冲突）
    → WhisperModel.transcribe(vad_filter=True)
    → 若结果为空，再关掉 VAD 重试一次
→ {"text": "把灯调成蓝色", "seconds": 2.18}
```

### 步骤 5：对话（主机 → 大模型）

```
POST https://api.deepseek.com/chat/completions
model: deepseek-chat
tools: led_fill / led_effect / led_off / take_photo / set_expression
```

模型要么直接回一句话，要么发起工具调用；主机把工具调用翻译成设备能执行的动作，再回一轮让模型说出最终回复：

```json
{"reply": "好啦，六颗灯都变蓝了～", "actions": [{"type":"led_fill","color":"#0066FF","brightness":60}]}
```

**本地命令层**：命中「关灯 / 拍照」等关键词时，直接下发动作，不再问模型。因为模型偶尔会"只回话不调工具"，表现为"它说拍好了但其实没拍"。

### 步骤 6：回传（主机 → 设备）

设备用 `esp_http_client` 发 `POST /v1/chat`，把响应体完整读回（`open → write → fetch_headers → read`；`perform()` 会丢弃响应体，这是个坑）。

### 步骤 7：显示（设备）

- 助手任务只解析 JSON，把「要显示什么」写进一个带互斥锁的状态结构；
- GSP 定时器线程（100 ms）读取状态，调用控件 setter；
- **所有 setter 都只在 GSP 线程执行**——跨线程直接调 setter 会破坏渲染。

中文显示用的是 FreeType 运行时字形：场景只烘焙了 ASCII 与标点，其余字形由 6 MB 的 `PetSans.ttf`（GB2312 子集）现场光栅化，所以大模型返回任意中文都不会缺字。

### 步骤 8：执行动作

`actions` 数组逐条执行：

- `led_fill` / `led_effect` / `led_off` → 写 WS2812
- `take_photo` → 走[第 6 节](#6-功能实现二拍照并显示)的拍照链路

---

## 5. 功能实现一：开关灯

### 硬件路径

```
交互模块（右槽 H1） → WS2812 ×6，数据线 GPIO38，RMT 驱动
```

### 关键实现

| 要点 | 原因 |
| --- | --- |
| 句柄**常开** | `mosaico_interact_open()` + `close()` 会重新反初始化灯带，表现就是"灯闪一下就灭" |
| `led_brightness = 255` | 模块默认亮度只有 32/255（约 12%），再乘自己的亮度百分比就几乎看不见 |
| 独立 effect 任务（50 ms） | 呼吸/彩虹/闪烁需要在后台持续刷 |
| 本地命令优先 | "关灯" 这类指令不依赖模型是否调用工具 |

### 支持的动作

| 动作 | 效果 |
| --- | --- |
| `led_fill(color, brightness)` | 6 颗灯同色常亮，`color="off"` 熄灭 |
| `led_off` | 全部熄灭 |
| `led_effect(name)` | `breathe` 呼吸 / `rainbow` 彩虹 / `blink` 闪烁 / `off` 关闭 |

---

## 6. 功能实现二：拍照并显示

### 硬件路径

```
摄像头模块（左槽 H2） → DVP 8-bit → esp_video → /dev/video*
```

### 处理链路

```
1) 开机：mosaico_camera_new() → open() → set_power_down(false)
        （句柄只创建一次，见第 7 节）
2) 拍照：DQBUF 取一帧 1280×720 UYVY
3) 缓存失效：esp_cache_msync(frame, M2C|INVALIDATE)
4) 转换：中心裁 720×720 → 缩放到 480×480 → YUV422 转 RGB565
5) 回写：esp_cache_msync(canvas, C2M)
6) 推屏：esp_gsp_canvas_push(bind=photo, canvas, stride=960)
7) 显示：gsp_pet_photo_set_visible(true)
8) 返回：任意触摸 → 隐藏照片，恢复团子首页
```

### 触摸返回怎么做的

GSP 的 `image` 和 `container` **都不参与命中测试**，在它们上面挂 `callback` 是收不到点击的。这里用 `esp_gsp_set_pointer_observer()` 直接拿原始触摸样本：

```c
if (!pressed && photo_visible) dismiss_requested = true;   // 渲染任务里只置标志
```

真正的 UI 更新由 GSP 定时器线程消费标志后执行——渲染任务里不能拿锁、不能调 setter。

---

## 7. 内存与稳定性：踩过的坑

这一节是项目最有价值的部分，每一个都对应一次"白屏/重启/黑图"。

### 7.1 摄像头帧在 PSRAM 后面有缓存

```c
esp_cache_msync(frame.data, frame.size, M2C | INVALIDATE);
```

不做失效，CPU 读到的是陈旧缓存行，典型值是 `0xFFFF` → 转成 RGB565 就是**纯白屏**。

### 7.2 画布缓冲要 DMA 能力 + 对齐 + 写回

```c
heap_caps_aligned_calloc(64, 1, 480*480*2, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
esp_cache_msync(canvas, size, C2M);
```

显示引擎通过 DMA/PPA 读这块内存：不对齐会触发总线错误，不写回会读到旧内容。

### 7.3 摄像头只能注册一次

`mosaico_camera_close()` **不会**注销 V4L2 设备，只有 `del()` 才注销。如果在失败路径里 `del()` 之后又 `new()`，就是同一槽位重复注册，驱动内部状态冲突 → **断言 → panic → 重启**。

现在的做法：句柄创建一次、永不销毁；失败只重试 `open` / `start_stream`。

### 7.4 内部 RAM 是稀缺资源

| 内存池 | 拍照时余量 |
| --- | --- |
| PSRAM | ~6.7 MB |
| **内部 RAM** | **~98 KB（最大连续块 31 KB）** |

摄像头驱动的 DMA 描述符、队列必须从内部 RAM 分配。把大任务栈（助手 12 KB、灯效 4 KB、GSP 解码 16 KB）搬到 PSRAM 后，内部 RAM 才够用：

```ini
CONFIG_ESP_GSP_DECODE_TASK_STACK_PSRAM=y
CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y
```

### 7.5 `set_image()` 会累积解码帧，改用 Canvas

`esp_gsp_set_image()` 每次都会在图片缓存里新建一帧 480×480（460 KB），旧帧因为"仍在显示"而无法回收，连拍几张就会耗尽（日志表现为 `Image allocation failed: bytes=460800`）。

现在改用 `esp_gsp_canvas_push()`：**自己分配一块缓冲、反复覆写**，天然只有最新一张，不存在累积。这也正好符合"永远只显示刚拍的那张"的产品需求。

### 7.6 JPEG 编码器不要在业务任务栈上跑

编码器的 Huffman 阶段需要更深的栈，`task_enable = false` 会让它挤在 12 KB 的业务栈里 → 栈溢出 → 重启。改为 `task_enable = true` 由库自己建任务。

### 7.7 日志会吃掉崩溃信息

默认保留日志环只有 4 KB，被显示组件的 TE 告警瞬间刷满，panic 打印不进去，故障看起来像"静默重启"。本项目把环调到 16 KB 并关闭 TE 同步，同时打印 `esp_reset_reason()`：

```c
ESP_LOGW(TAG, "reset reason: %s", reset_reason_name(esp_reset_reason()));
```

`panic` / `task-watchdog` / `BROWNOUT` 对应完全不同的修法，这一行能省掉大量猜测。

---

## 8. 目录结构

```
v4-tuantuan/
├── CMakeLists.txt              # 工程入口，submodule 路径在此声明
├── partitions.csv              # 保持 Vibe Mode 保留分区前缀
├── sdkconfig.defaults          # 目标芯片、显示、日志环、栈配置
├── sdkconfig.application.defaults
├── main/
│   ├── main.c                  # 组合根：初始化顺序、依赖装配
│   ├── Kconfig.projbuild       # 主机 mDNS 名 / 回落 IP / 自检开关
│   └── idf_component.yml
├── components/
│   ├── app_pet/                # 纯 UI 控制器 + GSP 场景 + 中文字体
│   │   ├── ui/main.json        # 团子、气泡、照片画布
│   │   ├── ui/fonts/PetSans.ttf
│   │   └── app_pet.c
│   ├── app_assistant/          # 录音 / 对话 / 动作 / 拍照
│   ├── app_net/                # WiFi + mDNS + HTTP
│   ├── app_display/            # 面板与触摸初始化
│   └── app_config/             # 读取 Vibe Mode 共享配置
├── host/                       # 主机服务（Python）
│   ├── server.py
│   ├── requirements.txt
│   ├── config.example.json
│   ├── selftest.py
│   └── skills/                 # LED / 摄像头 / 桌宠技能说明
└── submodule/                  # 固定版本的 utils 与 BSP
```

---

## 9. 从零跑起来

### 9.1 前置

| 依赖 | 版本 |
| --- | --- |
| Python | 3.10+ |
| Git | 2.28+ |
| ESP-IDF | 固定为 `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`（esp32s31 目标需要 `--preview`） |

### 9.2 取代码与子模块

```bash
git clone https://github.com/Xiaoxiaokangkang/mosaico-instance.git
cd mosaico-instance
git submodule update --init --recursive
```

### 9.3 启动主机服务

```bash
cd v4-tuantuan/host
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt

cp config.example.json config.json
# 编辑 config.json，填入 DeepSeek API key（或使用环境变量）
export DEEPSEEK_API_KEY="sk-..."

python server.py          # 默认 0.0.0.0:8787
```

确认：

```bash
curl http://127.0.0.1:8787/v1/ping
# {"ok":true,"model":"deepseek-chat","llm_key_present":true,...}
```

主机服务的 mDNS 名字就是 Mac 的 Bonjour 名（`scutil --get LocalHostName` + `.local`）。

### 9.4 配置并编译固件

```bash
cd v4-tuantuan
. <你的 ESP-IDF>/export.sh

# 主机名（默认 deskpet-host.local），如路由器阻断组播则填回落 IP
idf.py --preview menuconfig      # DeskPet → Host service mDNS name / fallback IP

idf.py --preview set-target esp32s31
idf.py --preview app
```

> 注意是 `app` 而不是 `build`：Vibe Mode 的保留分区自带 bootloader，整机
> `build` 会因为 bootloader 超出 24 KiB 窗口而失败。首次构建需要联网，
> 组件管理器会下载 `managed_components/`（不随仓库提交）。

### 9.5 烧录

Mosaico 工作区约定设备安装走 `mosaico.py`（保留 Vibe Mode 分区不被破坏）：

```bash
# 在 esp-mosaico-vibe 工作区中，把本项目作为应用安装
python mosaico.py iris system-update --project <path>/v4-tuantuan
```

首次使用空白板子时先恢复基础固件：

```bash
python mosaico.py recover
```

Wi-Fi 凭据不写进固件，而是在 Vibe Mode 里配好，应用通过 `app_config` 读取共享配置。

### 9.6 试一下

| 你说 | 预期 |
| --- | --- |
| 你好呀 | 气泡出现一句回答 |
| 把灯调成蓝色 | 右槽 6 颗灯变蓝并保持 |
| 关灯 | 灯全灭 |
| 拍张照 | 屏幕铺满刚拍的照片 |
| （点屏幕任意位置） | 回到团子首页 |

---

## 10. 已知限制

- **必须与主机服务在同一局域网**。很多路由器默认阻断无线客户端之间的组播（mDNS）甚至单播，表现为设备连不上主机；此时在 `menuconfig` 里改填主机固定 IP。
- **拍照是固定 4 秒录音 + 单帧拍照**，没有唤醒词、没有回声消除、没有 VAD。
- **TTS 未接入设备端**：主机已提供 `/v1/tts`（macOS `say` → 24 kHz PCM），但设备当前只显示文字，不播放语音。
- **照片仅本地显示**，未上传主机（主机已预留 `POST /v1/photo`）。
- **摄像头取帧存在硬件边缘性**：模块排针接触不良时会出现 `STREAMON` 超时或 `DQBUF` 超时，软件只能重试与电源复位，不能根治。

---

## 11. 许可

本目录代码遵循仓库根目录的 `LICENSE`。第三方组件（ESP-Mosaico utils / BSP、Raylib Lite Engine、esp-gsp、esp_new_jpeg、faster-whisper 等）遵循各自许可证，见 `LICENSES/`。

中文字体 `PetSans.ttf` 由系统字体子集化生成（GB2312 字符集 + ASCII + 标点），仅用于本示例的中文显示。
