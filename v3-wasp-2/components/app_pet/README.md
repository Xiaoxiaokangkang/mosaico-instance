# app_pet

桌面宠物主界面控制器：承载 `ui/main.json` 场景，把快捷按钮映射为 LLM 对话并写回气泡。

## 职责

- 持有 GSP 句柄，向 UI 写入气泡文字（`gsp_pet_reply_set_text`）。
- 处理三个快捷按钮事件（讲个笑话 / 拍张照 / 打开灯），各自发一条预设中文
  prompt 给 `app_net_chat()`；本轮还没有工具调用，system prompt 会说明灯光和
  相机尚未装配。
- `app_pet_apply_font()` 把内置动态字体挂到启动前的 GSP 配置；host 构建为空实现。
- 不负责联网、不适配硬件：网络由 `app_net` 提供，LED 与摄像头组件后续接入。

## 依赖

- `esp-gsp`：UI 运行时与 Bundle。
- `app_net`：Wi-Fi + HTTPS 对话（host 构建用 `host/app_net_stub.c` 的本地模拟回复）。
- `ui/main.json`：480×480 场景，四角 R60；立绘 `ui/assets/pet_idle.png`（296×296 带 alpha）。
- `ui/fonts/NotoSansSC-Pet.ttf`：GB2312 子集，TrueType（`glyf`）轮廓——运行时字体
  加载器不接受 CFF/OTF；既按 `font_charset` 编译静态字形，也作为 `DYNAMIC_FONT`
  由 FreeType 兜底任意中文。

## 使用

```c
app_pet_handle_t pet;
ESP_ERROR_CHECK(app_pet_apply_font(&config)); /* ui_bundle_open 之后、start 之前 */
ESP_ERROR_CHECK(app_pet_create(ui, &pet));
```

`app_pet_create` 在 UI 事件循环上下文注册回调；`app_pet_destroy` 需先停止事件派发。
按钮回调本身在渲染任务运行，只负责发起请求；LLM 回复回调在 `app_net` 任务运行，
通过跨任务安全的 `esp_gsp_set_text` 更新气泡。请求未完成时重复点击会被忽略。

## 资源约束

- `ui_apps` 分区 1 MiB：立绘必须按显示尺寸（296×296）提供，否则原图按原始分辨率
  入包（曾 4.6 MiB 超限）。当前 Bundle 约 295 KiB。
- 动态字体以 `.incbin` 形式编进主应用镜像（约 2.2 MB），运行时整体常驻 PSRAM，
  不占 `ui_apps`。

## 待办

- 接入 LED 与摄像头后，把对应按钮改为真实动作，并引入工具调用。
