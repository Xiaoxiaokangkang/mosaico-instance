# v5-xiaozhi · 小智改造版（ESP-Mosaico / ESP32-S31）

> **第 5 版固件**：基于 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 开源小智固件改造，接入官方 [xiaozhi.me](https://xiaozhi.me) 云端（**无需自配大模型 API Key**），在 ESP-Mosaico 开发板上实现语音控制灯、拍照上屏、闪光灯三大功能。

---

## 跟前面 4 版的区别

| 版本 | 基座 | 语音方案 | 云端 | 本版独有 |
| --- | --- | --- | --- | --- |
| v1.0.0 星芽小屋 | 自研 LVGL 桌宠 | 无 | 无 | 属性养成 + 接星星游戏 |
| v2.0.0 Desk Pet | 自研 LVGL 桌宠 | 无 | 无 | 泡泡小游戏 |
| v3.0.0 Wasp-2 | ESP-GSP 离线语音 | WakeNet9 + MultiNet7 | 离线 | 离线语音聊天 + 拍照 + 灯 |
| v4.0.0 团团 | ESP-GSP + Python 主机 | faster-whisper + DeepSeek | 自配 API Key | 中文气泡 + 拍照上屏 + 灯 |
| **v5.0.0 小智改造版** | **[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)** | **小智自带云端对话** | **xiaozhi.me 官方云端** | **无需 API Key、MCP 工具自动调用、全屏拍照 + AI 键返回** |

---

## 功能清单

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

## 硬件接线

| 模块 | 插槽 | 引脚 | 备注 |
| --- | --- | --- | --- |
| **多功能互动模块（WS2812 灯带）** | 右槽 H1 | GPIO38 | 6 颗 WS2812；想插到左槽需把 `config.h` 改成 `GPIO_NUM_15`（但与摄像头共享 GPIO15，二选一） |
| **摄像头模块（OV3640/SC101IOT）** | 左槽 H2 | DVP + I2C(SDA=GPIO0, SCL=GPIO1) | 启动前插好，不支持热插拔 |
| **闪光灯** | 摄像头模块板载 | GPIO34 | 由 `self.camera.set_flash` 单独控制 |

---

## 如何把这 3 个文件合并回小智主仓库

本仓库只放了**改动后的板级文件**（不是完整固件），需要放回小智主仓库对应位置才能编译。

### 第 1 步：拉小智主仓库

```sh
git clone --recursive https://github.com/78/xiaozhi-esp32.git
cd xiaozhi-esp32
```

### 第 2 步：覆盖本版的两个文件

把本目录的 `config.h` 和 `esp_mosaico.cc` 覆盖到主仓库：

```sh
# 假设你把 v5-xiaozhi/ 下载到了 ~/Downloads/v5-xiaozhi/
cp ~/Downloads/v5-xiaozhi/config.h     main/boards/espressif/esp-mosaico/config.h
cp ~/Downloads/v5-xiaozhi/esp_mosaico.cc main/boards/espressif/esp-mosaico/esp_mosaico.cc
```

> 上游 `main/boards/espressif/esp-mosaico/README_CN.md` 是官方自带的，**不要覆盖**——本版的 README（即本文件）仅作本目录使用说明。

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

## 语音测试

烧录完成后，**上电后双击 AI 按键（GPIO7）进入配网模式**，用「小智」App（xiaozhi.me）扫码绑定。绑定成功后：

| 测试话术 | 预期反应 |
| --- | --- |
| "打开灯" | 6 颗 WS2812 点亮为柔和白色 |
| "把灯调成红色" | 6 颗灯全红 |
| "把灯调成彩虹" | 6 颗灯依次显示红/橙/黄/绿/蓝/紫 |
| "关灯" | 全灭 |
| "拍张照" | 屏幕立即全屏显示摄像头画面（逆时针旋转 90°） |
| 按 AI 键 | 照片关闭，回到对话界面 |
| "打开闪光灯" | 摄像头板载 GPIO34 灯亮 |
| "关闭闪光灯" | 灯灭 |

---

## 故障排查

| 现象 | 可能原因 / 处理 |
| --- | --- |
| `esptool` 打不开串口 | 板子 USB 线松了 / 不是数据线 / 板子没开机。换个 USB 口或换根数据线 |
| 小智说"没有打开灯的功能" | 灯带没初始化。检查多功能互动模块是否插在右槽 H1；如果插到左槽，改 `config.h` 中 `INTERACT_WS2812_DATA_GPIO` 为 `GPIO_NUM_15` |
| 拍照后点屏幕重启 | 已知问题（LVGL indev 内 `lv_obj_delete` 崩溃）。本版本已禁用"点屏幕返回"，请用 AI 键返回 |
| 拍照显示过小 | 已修复——本版本拍照走 `MosaicoDisplay::SetPreviewImage` override，全屏显示 |
| 小智说"没有温湿度传感器" | 本版本已删除温湿度工具（硬件上互动模块没有温湿度芯片），属正常行为 |

---

## 引用与许可

- **基座仓库**：[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（Apache-2.0）
- **云端**：[xiaozhi.me](https://xiaozhi.me) 小智官方云端服务
- **本目录的定制改动**：基于小智主仓库的 `main/boards/espressif/esp-mosaico/` 板级文件二次修改，同样以 **Apache-2.0** 发布
- **硬件文档**：[ESP-Mosaico 多功能互动模块](https://docs.espressif.com/projects/esp-dev-kits/zh_CN/latest/esp32s31/esp-mosaico/user_guide_interact.html)
