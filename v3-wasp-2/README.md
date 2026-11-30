# v3-wasp-2 — 语音桌宠（聊天 + 拍照 + 开关灯）

ESP-Mosaico PET 桌宠的语音交互应用。一个能听会说、能拍照、能控灯的黄色桌宠，插在 ESP-Mosaico PET 主板上就能跑。

## ✨ 功能一览

### 🧠 大模型聊天（需要联网，走共享 LLM 配置）
| 命令词 | 说明 |
|--------|------|
| 讲个笑话 | AI 讲一段短笑话 |
| 聊聊天 | AI 随便聊一句 |
| 今天天气怎么样 | AI 自由发挥（非实时查气象） |
| 讲个故事 | AI 讲 30 字内小故事 |
| 夸夸我 | AI 夸你一句 |
| 你是谁 | AI 自我介绍 |
| 我有点累 | AI 安慰一句 |
| 晚安 | AI 道晚安 |
| 谢谢你 | AI 回应感谢 |

### 🔌 硬件直控（不走网络，零延迟）
| 命令词 | 行为 |
|--------|------|
| 打开灯 / 开灯 / 把灯打开 | 右槽互动板第 1 颗 LED 亮暖白（RGB 255,214,170，亮度 255） |
| 关闭灯 / 关灯 / 把灯关掉 | 第 1 颗 LED 熄灭，其余 5 颗完全不受影响 |

### 📷 本地相机（不走网络）
| 命令词 | 行为 |
|--------|------|
| 拍照 / 拍张照片 | 左槽相机拍照 → 全屏显示 → 点击照片回到桌宠 |

### 🕐 本地时钟（自动联网校准）
| 命令词 | 行为 |
|--------|------|
| 现在几点了 | 显示当前时间。时间源：大模型 HTTPS 响应的 `Date` 头（见下方"关键设计亮点"） |

### 🔊 唤醒
所有命令都先唤醒：**「Hi ESP」** —— 然后 6 秒内说出命令。MultiNet 超时自动回空闲。

## 🧩 硬件接线

```
┌─────────────────────────────────────┐
│          ESP-Mosaico PET            │
│                                     │
│   ┌────────────┐    ┌────────────┐  │
│   │  左槽 LEFT  │    │ 右槽 RIGHT │  │
│   │ CameraBoard │    │Interaction │  │
│   └────────────┘    └────────────┘  │
│                                     │
│   板载 480x480 CO5300 LCD            │
│   USB-C 供电 + 刷机                 │
└─────────────────────────────────────┘
```

- 左槽：CameraBoard（ESP32-S31 DVP，逆时针 90° 旋转）
- 右槽：多功能互动板（6 颗 WS2812、触摸按键、光感、PIR、IR）

## 🛠️ 技术栈

| 类别 | 组件 |
|------|------|
| 框架 | ESP-IDF 6.2 (ESP32-S31) |
| UI | ESP-GSP（自定义声明式 UI，非 LVGL） |
| 离线语音 | ESP-SR → WakeNet9（Hi ESP 唤醒）+ MultiNet7（中文命令识别） |
| 相机 | Mosaico BSP `mosaico_module_camera` |
| 互动板 | Mosaico BSP `mosaico_module_interact` |
| 网络 | ESP-IDF esp_http_client + mbedtls PSRAM buffer |
| Wi-Fi | ESP32-S31 station mode，从 Vibe Mode 共享凭证 |

## 📦 快速体验（不用自己构建）

`releases/` 目录里有预编译固件，直接刷机即可：

```bash
cd v3-wasp-2
python3 submodule/esp-mosaico-utils/mosaico-tools/mosaico.py iris system-update --project .
```

包含的分区：
- `voice_pet2.bin` — 应用主程序（5.5MB → main_app 分区）
- `srmodels.bin` — 离线语音命令模型（2.8MB → model 分区，18 条命令）

## 📁 目录结构

```
v3-wasp-2/
├── main/                    # app_main 组合根，组装所有组件
│   └── main.c
├── components/
│   ├── app_pet/             # 桌宠 UI 控制器 + 语音命令分发
│   ├── app_voice/           # 离线语音（AFE → WakeNet → MultiNet → 回调）
│   ├── app_led/             # 右槽互动板懒打开 + LED 控制
│   ├── app_camera/          # DVP 相机采集 → RGB565 帧
│   ├── app_net/             # Wi-Fi + 大模型 HTTPS + 时钟
│   ├── app_display/         # LCD 初始化
│   └── app_config/          # NVS 凭证读写
├── submodule/               # 📦 mosaico 生态依赖（git submodule 拉取）
│   ├── esp-mosaico-bsp/     # 互动板、相机模块驱动
│   └── esp-mosaico-utils/   # GSP bundle 打包、Iris 刷机工具
├── patches/
│   └── commands_cn.txt      # 👈 改好的 18 条命令词表（备份，因为 managed_components 被 gitignore）
├── scripts/
│   ├── prepare.sh           # 一键：submodule init + copy 命令词
│   └── build.sh             # 一键：删 srmodels 缓存 + 构建 + copy 产物到 releases/
├── releases/
│   ├── voice_pet2.bin       # 预编译主程序 5.5MB
│   └── srmodels.bin         # 预编译命令模型 2.8MB（18 条命令）
├── docs/
│   └── ARCHITECTURE.md      # 技术架构详解
├── CMakeLists.txt           # 根 cmake，注册 srmodels.bin 进 system-update
├── sdkconfig.application.defaults  # mbedtls PSRAM / Wi-Fi buffer / HTTP header 缓存
├── partitions.csv           # 16MB flash：main_app / model / ui_apps / ota_data
└── README.md
```

## 🔨 从源码构建

```bash
# 0. clone + 拉 submodule（必须！否则 CMake 找不到 mosaico 生态依赖）
git clone --recursive https://github.com/Xiaoxiaokangkang/mosaico-instance.git
cd mosaico-instance/v3-wasp-2

# 1. 跑 prepare（自动拉 submodule + copy 命令词表）
bash scripts/prepare.sh

# 2. 一键构建（自动删 srmodels 缓存，确保命令词生效）
bash scripts/build.sh

# 3. 刷机
python3 submodule/esp-mosaico-utils/mosaico-tools/mosaico.py iris system-update --project .
```

**手动方式（等价于 scripts/build.sh 做的事）：**

```bash
cd v3-wasp-2
export PATH="$HOME/.espressif/tools/cmake/3.30.2/CMake.app/Contents/bin:$PATH"
. ~/esp/esp-idf-mosaico/export.sh
rm -rf build/srmodels       # 改了命令词表后必须
idf.py -B build build
python3 submodule/esp-mosaico-utils/mosaico-tools/mosaico.py iris system-update --project .
```

## 💡 关键设计亮点

### 时钟从大模型 HTTP Date 头偷
家庭 Wi-Fi 普遍封 UDP 123（NTP），SNTP 永远不同步。我们换了个思路：**大模型 HTTPS 请求走的 443 端口不会被封**，每个 HTTP 响应头里都有 `Date` 字段（形如 `Thu, 27 Nov 2026 08:13:42 GMT`）。`app_net` 在每次 chat round-trip 后解析这个 Date 头，写入 `settimeofday`。只要说过一次需要联网的命令（讲个笑话、聊聊天），时钟就被校准了——**零额外请求、零额外组件**。

### LED 控制不走 LLM
灯的命令（打开灯 / 开灯 / 把灯打开 / 关闭灯 / 关灯 / 把灯关掉）在 `app_voice` 识别出来后直接进入 `app_led_set_first()`，**不经过大模型、不依赖网络**，反应延迟在毫秒级。

### 互动板懒打开
`app_led_init()` 在开机时尝试一次右槽发现；如果当时板子还没插，下次灯命令进来会重新发现，不会因为重启 PET 才生效。

### PSRAM 内存策略
ESP32-S31 内部堆只有 ~60KB。GSP 渲染、Wi-Fi PHY、ESP-SR buffer、mbedtls TLS session 全在抢。sdkconfig 里强制：
- `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` + `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`：TLS 全部走 PSRAM，handshake 后自动缩 buffer
- AFE working buffer 走 `AFE_MEMORY_ALLOC_MORE_PSRAM`
- feed/detect task 栈 `xTaskCreate...WithCaps(... MALLOC_CAP_SPIRAM)`

### GSP UI 限制的绕行
GSP 容器只支持 `visible` bind——动态 `opacity` 或 `color` 会触发 `Invalid GSB render effects` → UI bundle 加载失败 → 启动回退循环。所以"听你说话"时的闪烁效果用的是**容器显隐切换 + 280ms 定时器**，不是平滑渐变。

## ⚠️ 已知限制

1. **managed_components/ 被 gitignore 忽略**，命令词表改在 `patches/commands_cn.txt`，clone 后先跑 `bash scripts/prepare.sh` 自动 copy，别手动去 managed_components 里改。
2. **没有持久化 RTC**，断电重启后时钟需要再联网一次才能校准（说一句需要大模型的命令就会自动校准）。
3. **灯只控制第 1 颗 LED**，其余 5 颗预留给未来扩展。
4. **大模型配置走 Vibe Mode 共享**，没有硬编码 API Key——换设备需要先跑一遍 Vibe Mode 配网。

## 📖 相关文档

- [技术架构详解](./docs/ARCHITECTURE.md) — 组件依赖、数据流、内存分区
- [Mosaico BSP](https://github.com/esp-mosaico/esp-mosaico-bsp) — 互动板 / 相机模块驱动 API
- [ESP-SR](https://github.com/espressif/esp-sr) — WakeNet / MultiNet 模型与命令词格式

## 📄 License

Apache-2.0

---
*这是 mosaico-instance 仓库的第三个版本（v3-wasp-2），构建依赖两个 git submodule：esp-mosaico-bsp、esp-mosaico-utils。*
