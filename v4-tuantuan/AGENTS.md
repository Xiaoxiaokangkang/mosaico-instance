# V4 · 团团 — 开发约定

本目录是 ESP-Mosaico 上的语音桌宠"团团"的完整工程。改代码前先读对应组件的
`README.md` 和 `app_assistant/app_pet` 的头文件，理解职责边界再动手。

## 分层

| 位置 | 职责 | 不允许 |
| --- | --- | --- |
| `main/main.c` | 组合根：初始化顺序、依赖装配 | 写业务逻辑 |
| `components/app_pet` | 纯 UI 控制器，只通过 GSP setter 改界面 | 发网络请求、读传感器 |
| `components/app_assistant` | 业务编排：录音、对话、动作、拍照 | 直接调 GSP setter（必须经状态结构 + `ui_tick`） |
| `components/app_net` | WiFi、mDNS、HTTP | 处理业务语义 |
| `components/app_config` | 读取 Vibe Mode 共享配置 | 写入共享配置 |

## 硬性规则

1. **控件 setter 只在 GSP 线程调用**。业务任务写状态 + 置 `dirty`，由 `ui_tick`
   在 GSP 定时器线程应用。渲染任务里不要拿锁、不要调 setter。
2. **凭据不入库**。Wi-Fi 从 Vibe Mode 共享配置读取（`app_config_load_wifi()`）；
   DeepSeek key 只存在于主机的 `host/config.json`（已被 `.gitignore` 忽略）。
   不要把任何密钥、SSID、设备 ID 写进源码、sdkconfig 默认值或日志。
3. **摄像头句柄只创建一次**。`mosaico_camera_close()` 不注销 V4L2 设备，重复
   `new()` 会重复注册并触发驱动断言。
4. **PSRAM 数据跨核/DMA 前后要做 `esp_cache_msync`**：读摄像头帧前
   `M2C|INVALIDATE`，把本地写好的画布交给显示前 `C2M`。
5. **大任务栈放 PSRAM**，把内部 RAM 留给摄像头驱动的 DMA 描述符。
6. 中间缓冲区能复用就复用（拍照画布是固定一块、反复覆写），避免每次拍照
   分配新解码帧。

## 起疑时先看这些

```c
ESP_LOGW(TAG, "reset reason: %s", reset_reason_name(esp_reset_reason()));
heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);   // 碎片比总量更致命
```

`panic` / `task-watchdog` / `BROWNOUT` 分别对应软件崩溃、任务卡死、供电不足，
处理方式完全不同。

## 构建与安装

设备操作走所在工作区的 `mosaico.py`（保持 Vibe Mode 保留分区不被破坏）。
构建使用固定版本的 ESP-IDF，并始终带 `--preview`（esp32s31 目标需要）。
