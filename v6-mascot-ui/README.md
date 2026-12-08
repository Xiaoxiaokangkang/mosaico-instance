# v6-mascot-ui · 小智改造版 + Mascot 大眼萌系 UI（ESP-Mosaico / ESP32-S31）

> **第 6 版固件**：基于 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 开源小智固件改造（同 V5 基座），接入官方 [xiaozhi.me](https://xiaozhi.me) 云端。相比 V5 的核心区别：**小智桌面 UI 从默认 robot emoji（GIF 表情）换成自绘 Mascot 大眼萌系**——圆脸 + 白圆眼 + 黑瞳孔 + 粉嘴 + 腮红，表情随 emotion 字符串切换，并带 **周期性眨眼动画**。

---

## V6 vs V5 区别速查

| 维度 | V5（小智改造版） | **V6（Mascot UI 版）** |
| --- | --- | --- |
| 基座 | 78/xiaozhi-esp32 | 78/xiaozhi-esp32（同 V5） |
| 云端 | xiaozhi.me 官方云端 | xiaozhi.me 官方云端（同 V5） |
| **桌面 UI** | 默认 robot emoji（带 GIF 动画） | **自绘 Mascot 大眼萌系**（LVGL 几何图形） |
| 表情系统 | 小智自带 emoji 图（robot_2 / neutral / happy...） | 自绘圆脸 + 白圆眼 + 黑瞳孔 + 粉嘴 + 腮红，根据 emotion 字符串实时缩放/偏移 |
| **眨眼动画** | 无 | **每 3 秒一次单眼/双眼眨**（透明度渐变，150 ms 出 + 150 ms 回） |
| 说话嘴型 | 无 | 嘴部高度 20→40 无限循环缩放（200 ms 出 + 200 ms 回） |
| 灯控 | 开/关/8 色/彩虹 | 同 V5 |
| 拍照 | 全屏 + 逆时针 90° + AI 键返回 | 同 V5 |
| 闪光灯 | 开/关 | 同 V5 |
| MCP 工具数 | 5 个（light.set_power / light.set_color / light.get_power / camera.take_photo / camera.set_flash） | 同 V5 |

> V5、V6 **只在 `MosaicoDisplay` 内部 UI 渲染层不同**，其他（板子初始化、I2C、电池、按键、灯带、摄像头、MCP 工具注册）完全一致。两者共用同一套硬件接线和编译流程。

---

## Mascot UI 设计细节

### 视觉元素（全部用 LVGL 几何图形，不带位图）

| 部位 | LVGL 实现 | 尺寸 | 颜色 |
| --- | --- | --- | --- |
| 圆脸 | `lv_obj` + `LV_RADIUS_CIRCLE` | 300 × 300 | `#FFE4B5`（奶油色） |
| 白眼睛 × 2 | `lv_obj` + `LV_RADIUS_CIRCLE` | 60 × 60（偏移 ±70, -40） | `#FFFFFF` |
| 黑瞳孔 × 2 | `lv_obj` + `LV_RADIUS_CIRCLE` | 28 × 28 | `#000000` |
| 粉嘴 | `lv_obj` + `LV_RADIUS_CIRCLE` | 50 × 20（居中偏下 +60） | `#FF6B81` |
| 腮红 × 2 | `lv_obj` + `LV_RADIUS_CIRCLE` | 30 × 18（偏移 ±100, +30） | `#FFB6C1`（70% 不透明） |

### 表情映射（`SetMascotExpression()`）

xiaozhi.me 云端会通过 `SetEmotion(emotion)` 推送 emotion 字符串，我们映射成 UI 变化：

| 收到 emotion | 表现 |
| --- | --- |
| `null` / `neutral` / `robot_2` | **idle**：眼睛 60×60 正常、嘴 20 高 |
| `sleepy` | 眼睛缩小到 36×36（半闭）、嘴缩到 10 |
| `warning` | 眼睛放大到 84×84（瞪大）、嘴撑到 35（惊讶） |
| `happy` / `laughing` / `smile` | 眼睛放大到 72×72、嘴撑到 35 |
| `sad` / `crying` | 眼睛缩到 48×48（下垂）、嘴缩到 10 |
| `thinking` / `confused` | 瞳孔向左偏移 8px、嘴 15 |
| 其他 | 回落到 idle |

### 眨眼动画（V6 新增）

- 每 **3000 ms** 触发一次 `DoSingleBlink()`
- 双眼同时做透明度渐变：`LV_OPA_COVER → LV_OPA_TRANSP`（150 ms）→ 回放（150 ms）
- **关键设计**：动的是 `bg_opa`（透明度），**不是** `height`。之前用 `lv_obj_set_size` 压扁 height 会留下"幽灵眼"残影（LVGL invalidate rect 只覆盖原 60×60 框），换成 opacity 后每次渲染 invalidate 的 rect 都一样，无残留。
- 用 `lv_timer_get_user_data(timer)` 拿回调 context，**不要**直接 `timer->user_data`（`lv_timer_t` 在 `lv_types.h` 是前向声明，直接访问字段编译不过）。

### 说话嘴动画

- 收到 `speaking` 状态时调 `StartSpeakingMouthAnimation()`，嘴高度 20 ↔ 40 无限循环
- 切回其他状态时调 `StopSpeakingMouthAnimation()` 复位到 20

### 跟父类 `SpiLcdDisplay` 的关键博弈

父类 [lcd_display.cc:387-406](https://github.com/78/xiaozhi-esp32/blob/main/main/display/lcd_display.cc) 的 `ShowEmotion()` **不是 virtual**，但会在聊天气泡删除时直接被父类调用：
- 它会看 `emotion_uses_image_` 标志：`true` → 把 `emoji_image_` un-hide 并启动 GIF 控制器；`false` → 保持隐藏。
- 父类的 `SetEmotion()` 在检测到 GIF 表情时会把这个标志翻成 `true`。
- 启动顺序里，父类的 `SetEmotion("robot_2")` 在我们 `SetupUI()` 完成前就被调过一次，会把标志翻成 `true`。

**V6 的修复策略**（在 `SetEmotion()` override 和 `CreateMascotFace()` 里都做）：
1. 永久强制 `emotion_uses_image_ = false`
2. 每次 `SetEmotion()` 都强制 `emoji_box_` / `emoji_image_` / `emoji_label_` 加 `LV_OBJ_FLAG_HIDDEN`
3. 如果 `gif_controller_` 已存在 → `Stop()` + `reset()`
4. **不 delete** 任何父类对象（delete 会导致启动 panic，因为父类布局根被破坏）

这样无论父类何时直接调 `ShowEmotion()`，都永远走"隐藏 robot emoji"分支，**两双眼睛重影 bug 根除**。

---

## 功能清单（同 V5）

通过 `McpServer::AddTool()` 注册了 5 个设备端 MCP 工具，接入 xiaozhi.me 云端后由大模型在对话中自动调用：

| 工具 | 触发话术示例 | 行为 |
| --- | --- | --- |
| `self.light.set_power(on)` | "打开灯" / "关灯" | 驱动多功能互动模块（右槽 H1）的 6 颗 WS2812（GPIO38），开灯恢复上次选的颜色（默认柔和白 `0x404040`），关灯全灭 |
| `self.light.set_color(color)` | "把灯调成红色" / "把灯调成彩虹" | 支持 8 种纯色（`red` / `green` / `blue` / `yellow` / `cyan` / `magenta` / `white` / `orange`）+ 静态彩虹模式（`rainbow`，6 颗灯排红橙黄绿蓝紫） |
| `self.light.get_power()` | "灯现在是亮的还是灭的" | 返回当前灯带开关状态 |
| `self.camera.take_photo()` | "拍张照" / "看看现在什么样" | 拍一帧 OV3640/SC101IOT，逆时针旋转 90° 后全屏显示到板载 480×480 屏幕（不上传云端）；按 AI 键返回对话界面 |
| `self.camera.set_flash(on)` | "打开闪光灯" / "关闭闪光灯" | 控制摄像头模块的 GPIO34 闪光灯 |

### 灯色映射表

| 小智说 | 工具参数 (color) | 6 颗灯的颜色 |
| --- | --- | --- |
| 红色 | `red` | 全红 (0x60, 0x00, 0x00) |
| 绿色 | `green` | 全绿 (0x00, 0x60, 0x00) |
| 蓝色 | `blue` | 全蓝 (0x00, 0x00, 0x60) |
| 黄色 | `yellow` | 全黄 (0x60, 0x60, 0x00) |
| 青色 | `cyan` | 全青 (0x00, 0x60, 0x60) |
| 紫色 | `magenta` | 全紫 (0x60, 0x00, 0x60) |
| 白色 | `white` | 全白 (0x40, 0x40, 0x40) |
| 橙色 | `orange` | 全橙 (0x60, 0x2A, 0x00) |
| 彩虹 / 彩色 | `rainbow` | 6 颗灯依次：红/橙/黄/绿/蓝/紫 |

> 亮度统一压在 0x60 以内（约 38%），避免直射刺眼。

---

## 硬件接线（同 V5）

| 模块 | 插槽 | 引脚 | 备注 |
| --- | --- | --- | --- |
| **多功能互动模块（WS2812 灯带）** | 右槽 H1 | GPIO38 | 6 颗 WS2812；想插到左槽需把 `config.h` 改成 `GPIO_NUM_15`（但与摄像头共享 GPIO15，二选一） |
| **摄像头模块（OV3640/SC101IOT）** | 左槽 H2 | DVP + I2C(SDA=GPIO0, SCL=GPIO1) | 启动前插好，不支持热插拔 |
| **闪光灯** | 摄像头模块板载 | GPIO34 | 由 `self.camera.set_flash` 单独控制 |

---

## 如何把这 2 个文件合并回小智主仓库

本仓库只放了**改动后的板级文件**（不是完整固件），需要放回小智主仓库对应位置才能编译。

### 第 1 步：拉小智主仓库

```sh
git clone --recursive https://github.com/78/xiaozhi-esp32.git
cd xiaozhi-esp32
```

### 第 2 步：覆盖本版的两个文件

把本目录的 `config.h` 和 `esp_mosaico.cc` 覆盖到主仓库：

```sh
# 假设你把 v6-mascot-ui/ 下载到了 ~/Downloads/v6-mascot-ui/
cp ~/Downloads/v6-mascot-ui/config.h     main/boards/espressif/esp-mosaico/config.h
cp ~/Downloads/v6-mascot-ui/esp_mosaico.cc main/boards/espressif/esp-mosaico/esp_mosaico.cc
```

> 上游 `main/boards/espressif/esp-mosaico/README_CN.md` 是官方自带的，**不要覆盖**。

### 第 3 步：编译（ESP-IDF v6.1）

ESP-Mosaico 的 ESP32-S31 是新 target，**需要 ESP-IDF v6.1 或更新**（v5.x 不支持）。

```sh
# 拉 ESP-IDF v6.1
git clone --branch release/v6.1 --depth 1 https://github.com/espressif/esp-idf.git
cd esp-idf
./install.sh esp32s31
. ./export.sh

# 编译小智固件
cd ../xiaozhi-esp32
python3 scripts/build.py espressif/esp-mosaico
```

### 第 4 步：烧录

板载 Type-C 口（USB Serial/JTAG CDC），出厂固件已支持自动下载模式：

```sh
cd build
python3 -m esptool --chip esp32s31 -p /dev/cu.usbmodem101 -b 460800 \
  --before default-reset --after hard-reset --no-stub \
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
  @flash_args
```

> 若 `esptool` 卡在 `Connecting....`：关机 → 按住 BOOT 不放 → 按 POWER 开机 → 松开 POWER → 再按住 BOOT 两秒松开 → 重新执行上面的命令。

---

## 🎙️ 唤醒词（Wake Word）配置

**当前 ESP-Mosaico 板子默认用的是 `Hi,ESP`**（sdkconfig 里 `CONFIG_SR_WN_WN9_HIESP=y`），不是"你好小智"。这是因为 build.py 的默认规则：语言选 `zh-CN`/`zh-TW` 时默认 `nihaoxiaozhi`，否则默认 `hiesp`；当前板子走的是英文分支。

### 方案 A：直接选官方预置的 65 个唤醒词（最简单）

小智主仓库把所有 ESP-SR WakeNet 模型都做成了 Kconfig 选项，命令行一键切换：

```sh
# 列出所有可用唤醒词
python3 scripts/build.py --list-wake-words

# 用某一个唤醒词编译
python3 scripts/build.py espressif/esp-mosaico --wake-word wn9_nihaoxiaozhi_tts
```

以下是 ESP32-S31 支持的**全部 65 个预置唤醒词**（来自 `espressif__esp-sr/Kconfig.projbuild`）：

#### WakeNet 9s（最轻量，跨芯片支持）

| 模型 ID | 中文唤醒词 |
| --- | --- |
| `wn9s_hilexin` | Hi,乐鑫 |
| `wn9s_hiesp` | Hi,ESP（**当前默认**） |
| `wn9s_nihaoxiaozhi` | 你好小智 |
| `wn9s_hijason` | Hi,Jason |

#### WakeNet 9（中文 / 英文 / 多语，ESP32-S3/P4/S31 专用）

| 模型 ID | 唤醒词 |
| --- | --- |
| `wn9_hilexin` | Hi,乐鑫 |
| `wn9_hiesp` | Hi,ESP |
| `wn9l_ja_konnichihaesp_tts3` | こんにちは ESP |
| `wn9l_fr_bonjouresp_tts3` | Bonjour ESP |
| `wn9_nihaomiaoban_tts2` | 你好喵伴 |
| `wn9_xiaoaitongxue` | 小爱同学 |
| `wn9l_xiaoaitongxue` | 小爱同学（增强版） |
| `wn9_nihaoxiaozhi_tts` | 你好小智 |
| `wn9l_nihaoxiaozhi_tts3` | 你好小智（增强版） |
| `wn9_alexa` | Alexa |
| `wn9_jarvis_tts` | Jarvis |
| `wn9_computer_tts` | computer |
| `wn9_heywillow_tts` | Hey,Willow |
| `wn9_himfive` | Hi,M Five |
| `wn9_sophia_tts` | Sophia |
| `wn9_heywanda_tts` | Hey,Wanda |
| `wn9_hijolly_tts2` | Hi,Jolly |
| `wn9_hifairy_tts2` | Hi,Fairy |
| `wn9_heyprinter_tts` | Hey,Printer |
| `wn9_mycroft_tts` | Mycroft |
| `wn9_hijoy_tts` | Hi,Joy |
| `wn9_hijason_tts2` | Hi,Jason |
| `wn9_astrolabe_tts` | Astrolabe |
| `wn9_heyily_tts2` | Hey,Ily |
| `wn9_bluechip_tts2` | Blue Chip |
| `wn9_hiandy_tts2` | Hi,Andy |
| `wn9_heyivy_tts2` | Hey,Ivy |
| `wn9l_histackchan_tts3` | Hi,Stack Chan |
| `wn9_heykira_tts3` | Hey,Kira |
| `wn9l_heygigi_tts3` | Hey,GiGi |
| `wn9_xiaolongxiaolong_tts` | 小龙小龙 |
| `wn9_himiaomiao_tts` | Hi,喵喵 |
| `wn9_miaomiaotongxue_tts` | 喵喵同学 |
| `wn9_nihaoxiaoxin_tts` | 你好小鑫 |
| `wn9_xiaomeitongxue_tts` | 小美同学 |
| `wn9_hilili_tts` | Hi,Lily / Hi,莉莉 |
| `wn9_hitelly_tts` | Hi,Telly / Hi,泰力 |
| `wn9_xiaobinxiaobin_tts` | 小滨小滨 / 小冰小冰 |
| `wn9_haixiaowu_tts` | Hi,小巫 |
| `wn9_xiaoyaxiaoya_tts2` | 小鸭小鸭 |
| `wn9_linaiban_tts2` | 璃奈板 |
| `wn9_xiaosurou_tts2` | 小酥肉 |
| `wn9_xiaoyutongxue_tts2` | 小宇同学 |
| `wn9_xiaomingtongxue_tts2` | 小明同学 |
| `wn9_xiaokangtongxue_tts2` | 小康同学 |
| `wn9_xiaojianxiaojian_tts2` | 小箭小箭 |
| `wn9_xiaotexiaote_tts2` | 小特小特 |
| `wn9_nihaoxiaoyi_tts2` | 你好小益 |
| `wn9_nihaobaiying_tts2` | 你好百应 |
| `wn9_nihaodongdong_tts2` | 你好东东 |
| `wn9_hiwalle_tts2` | Hi Wall E / Hi 瓦力 |
| `wn9_xiaoluxiaolu_tts2` | 小鹿小鹿 |
| `wn9_nihaoxiaoan_tts2` | 你好小安 |
| `wn9_ni3hao3xiao3mai4_tts2` | 你好小脉 |
| `wn9_ni3hao3xiao3rui4_tts3` | 你好小瑞 |
| `wn9_hai1xiao3ou1_tts3` | 嗨小欧 |
| `wn9_xiao3jia1xiao3jia1_tts3` | 小珈小珈 |
| `wn9_xiao3feng1xiao3feng1_tts3` | 小峰小峰 |
| `wn9_hai1xiao3xiang4_tts3` | 嗨小象 |
| `wn9l_ni3hao3xing1bao3_tts3` | 你好星宝 |

> **特殊值**：`nihaoxiaozhi`、`hiesp`、`disabled` 是 `--wake-word` 的便捷别名。

### 方案 B：自定义任意唤醒词（基于 MultiNet，无需自己训练模型）

小智主项目**内置了 `USE_CUSTOM_WAKE_WORD` 选项**（[main/Kconfig.projbuild:1015-1043](https://github.com/78/xiaozhi-esp32/blob/main/main/Kconfig.projbuild)），用 ESP-SR 的 **MultiNet（命令词识别）** 模型直接识别你自定义的拼音字符串，**不需要你自己训练 WakeNet 模型**。

**配置方式**（`idf.py menuconfig`）：

```
XiaoZhi assistant  --->
  Wake Word Implementation Type  --->
    (X) Multinet model (Custom Wake Word)
```

然后设置三个参数：

| Kconfig 项 | 含义 | 默认 | 示例 |
| --- | --- | --- | --- |
| `CONFIG_CUSTOM_WAKE_WORD` | 唤醒词拼音（空格分隔） | `xiao tu dou` | `ni hao wo de xiao mosaico` |
| `CONFIG_CUSTOM_WAKE_WORD_DISPLAY` | 触发后送给云端的问候语 | `小土豆` | `你好，我的小Mosaico` |
| `CONFIG_CUSTOM_WAKE_WORD_THRESHOLD` | 检测阈值（1-99，越小越灵敏） | `20` | `15` |

**原理**（[main/audio/wake_words/custom_wake_word.cc](https://github.com/78/xiaozhi-esp32/blob/main/main/audio/wake_words/custom_wake_word.cc)）：
- 加载 MultiNet 命令词识别模型（不是 WakeNet 通用唤醒模型）
- 用 `esp_mn_commands_add()` 把你的拼音字符串注册成命令词
- 用 `esp_mn_commands_update()` 下发给模型
- 阈值 `set_det_threshold()` 控制灵敏度

**限制**：
- 需要 ESP32-S3 / ESP32-P4 / ESP32-S31 + PSRAM（**我们 ESP-Mosaico 完全满足**）
- 中文拼音，**每个音节空格分隔**（如 `ni hao xiao mosaico`）
- 唤醒词长度建议 2-5 个音节，太长识别率下降
- 阈值太灵敏会误触发，太迟钝会难唤醒，需实测调参

### 方案 C：自己训练 WakeNet 模型（高级）

如果你想要"任意词都能离线高精度识别"，需要用乐鑫官方的 [ESP-SR WakeNet 训练工具链](https://docs.espressif.com/projects/esp-sr/zh_CN/latest/esp32s3/model_customization.html) 自己训练：

1. 准备 200-500 条你的唤醒词语料（不同人、不同环境、不同距离）
2. 用乐鑫提供的 [wakenet-training](https://github.com/espressif/esp-sr/tree/wakenet-model/wake_word) 脚本训练
3. 输出 `.wn9` 模型文件，替换固件 `model/` 目录下的对应模型
4. 在 Kconfig 里新增一项 `SR_WN_WN9_<YOUR_WORD>` 指向你的模型

> **对本项目的建议**：先用**方案 B**（MultiNet 自定义拼音），99% 的场景都够用；只有在需要远场/高噪声环境时才考虑方案 C。

---

## 语音测试（烧录后）

烧录完成后，**上电后双击 AI 按键（GPIO7）进入配网模式**，用「小智」App（xiaozhi.me）扫码绑定。绑定成功后：

| 测试话术 | 预期反应 |
| --- | --- |
| "Hi,ESP"（默认）/ 你设置的唤醒词 | 屏幕 mascot 进入 listening 状态，嘴动 |
| "打开灯" | 6 颗 WS2812 点亮为柔和白色 |
| "把灯调成红色" | 6 颗灯全红 |
| "把灯调成彩虹" | 6 颗灯依次显示红/橙/黄/绿/蓝/紫 |
| "关灯" | 全灭 |
| "拍张照" | 屏幕立即全屏显示摄像头画面（逆时针旋转 90°） |
| 按 AI 键 | 照片关闭，回到对话界面 |
| "打开闪光灯" | 摄像头板载 GPIO34 灯亮 |
| "关闭闪光灯" | 灯灭 |
| 观察屏幕 | mascot 每 3 秒眨眼一次；说话时嘴部 20↔40 跳动 |

---

## 故障排查

| 现象 | 可能原因 / 处理 |
| --- | --- |
| `esptool` 打不开串口 | 板子 USB 线松了 / 不是数据线 / 板子没开机。换个 USB 口或换根数据线 |
| 小智说"没有打开灯的功能" | 灯带没初始化。检查多功能互动模块是否插在右槽 H1；如果插到左槽，改 `config.h` 中 `INTERACT_WS2812_DATA_GPIO` 为 `GPIO_NUM_15` |
| 拍照后点屏幕重启 | 已知问题（LVGL indev 内 `lv_obj_delete` 崩溃）。本版本已禁用"点屏幕返回"，请用 AI 键返回 |
| 出现"两双眼睛"重影 | V6 已修复：强制 `emotion_uses_image_=false` + 隐藏 emoji 对象。如果还有问题，检查 `SetEmotion()` override 是否被意外跳过 |
| 眨眼留残影 / "幽灵眼" | V6 用的是 opacity 动画，不是 height。如果你改成了 `lv_obj_set_size` 压扁 height，会重现残影——请保持 opacity 动画 |
| 眨眼不触发 | 检查 `mascot_blink_timer_` 是否为 `null`；`CreateMascotFace()` 末尾会调 `StartBlinkTimer()`，确认它被执行 |
| 小智说"没有温湿度传感器" | 本版本已删除温湿度工具（硬件上互动模块没有温湿度芯片），属正常行为 |
| 唤醒词叫了没反应 | 默认是 `Hi,ESP`，不是"你好小智"。想用"你好小智"请用 `--wake-word wn9_nihaoxiaozhi_tts` 重新编译 |

---

## 引用与许可

- **基座仓库**：[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（Apache-2.0）
- **云端**：[xiaozhi.me](https://xiaozhi.me) 小智官方云端服务
- **语音识别**：[espressif/esp-sr](https://github.com/espressif/esp-sr)（ESP-SR，Apache-2.0）
- **本目录的定制改动**：基于小智主仓库的 `main/boards/espressif/esp-mosaico/` 板级文件二次修改，同样以 **Apache-2.0** 发布
- **硬件文档**：[ESP-Mosaico 多功能互动模块](https://docs.espressif.com/projects/esp-dev-kits/zh_CN/latest/esp32s31/esp-mosaico/user_guide_interact.html)
