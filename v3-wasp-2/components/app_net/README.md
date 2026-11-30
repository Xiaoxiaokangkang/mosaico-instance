# app_net

Device networking for the pet: Wi-Fi station, HTTPS chat completions and reply
parsing. Desktop builds use `components/app_pet/host/app_net_stub.c` instead.

## Responsibilities

- `app_net_start()` reads `wifi_ssid` / `wifi_password` through
  `app_config_load_wifi()`, starts station mode with `WIFI_STORAGE_RAM`, and
  reconnects in the background. It never blocks and never logs credentials.
- `app_net_chat()` sends one OpenAI-compatible `POST {base}/chat/completions`
  on its own task and delivers the reply through a callback.

## Configuration

Vibe Mode > Settings > Shared information, consumed by `app_config_load_llm()`:

| Key | Required | Meaning |
| --- | --- | --- |
| `llm_api_key` | yes | Bearer token for the endpoint |
| `llm_api_base` | no | Defaults to `https://api.deepseek.com` |
| `llm_model` | no | Defaults to `deepseek-chat` |

Missing or invalid configuration is reported as `APP_NET_ERR_NOT_CONFIGURED`; it
never triggers an NVS erase or a fallback store.

## Threading and lifecycle

- One request is in flight at a time (`ESP_ERR_INVALID_STATE` when busy).
- The callback runs on the `pet_llm` task (8 KiB stack) and must not block.
  GSP text setters are safe from any task, so the UI is updated directly.
- TLS uses the ESP-IDF certificate bundle; a request waits up to 15 s for an IP
  and 30 s for HTTP.
- The API key is copied per request and zeroized when the request finishes.
  Logs contain only HTTP status and error categories.
