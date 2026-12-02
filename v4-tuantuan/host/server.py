#!/usr/bin/env python3
"""DeskPet host service.

The ESP-Mosaico desk pet is a thin client: it records audio, shows text and
executes hardware actions.  This service owns the smart half:

    device --WAV--> POST /v1/listen --ASR--> POST /v1/chat --DeepSeek--> reply + actions

Everything is plain HTTP on the LAN, so the device needs no cloud credentials
and no TLS.  Only this process talks to DeepSeek.

Endpoints
    GET  /v1/ping                liveness + configuration summary
    POST /v1/listen              audio/wav body -> {"text": "..."}
    POST /v1/chat                {"text": "...", "session": "..."} -> reply + actions
    POST /v1/tts                 {"text": "..."} -> raw 24 kHz s16le mono PCM
    POST /v1/photo               image/jpeg body -> {"ok": true} (saved locally)

Run:  python server.py --config config.json
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PHOTO_DIR = ROOT / "photos"

DEFAULT_CONFIG = {
    # DeepSeek is OpenAI-compatible; override base_url for proxies.
    "llm": {
        "base_url": "https://api.deepseek.com",
        "api_key": "",
        "model": "deepseek-chat",
        "temperature": 0.8,
        "max_tokens": 400,
        "timeout_s": 60,
    },
    "asr": {
        "engine": "faster-whisper",
        "model": "small",
        "language": "zh",
        "device": "auto",
        "compute_type": "int8",
    },
    "tts": {
        "enabled": True,
        "voice": "Tingting",
        "sample_rate": 24000,
    },
    "server": {"host": "0.0.0.0", "port": 8787},
    "pet": {"name": "团团"},
}

SYSTEM_PROMPT = """你是「{name}」，一只住在 ESP-Mosaico 桌面小屏里的黄色圆团子桌宠。
性格：呆萌、话少、有点小得意，偶尔撒娇。你非常喜欢被摸头。

说话要求：
- 中文口语，每次回复控制在 40 字以内，最多两句话。
- 不要用 Markdown、不要列表、不要 emoji 之外的符号（emoji 最多一个）。
- 用户问你是谁，就说自己是住在屏幕里的黄色团子。

你的能力（需要时调用工具，不要凭空声称已经做了）：
- 控制桌宠旁边模块上的 6 颗 RGB 灯：改颜色、亮度、呼吸/彩虹/关闭。
- 用左边的摄像头拍一张照片，存到主人电脑上。

判断规则：
- 用户让你开灯、换颜色、变亮变暗 → 调用 led_fill 或 led_effect。
- 用户说关灯、灭灯、别亮了 → 调用 led_off（不要用 led_fill 传 off）。
- 用户让你拍照、看看周围、看看他 → **必须调用 take_photo 工具**，绝不能只口头说"拍好了"。
- 只有工具真的被调用后，照片才会出现在屏幕上；没调用就等于没拍。
- 用户只是聊天 → 直接回话，不要调用工具。
- 拍完照后，用一句话描述你会怎么说，不要编造照片内容。
"""

# Tool schema mirrors esp-claw's "skill = tools + usage doc" idea: the SKILL.md
# files next to this script are the human/agent-facing documentation, these are
# the machine-facing signatures.
TOOLS = [
    {
        "type": "function",
        "function": {
            "name": "led_fill",
            "description": "设置交互模块上 6 颗 WS2812 的颜色和亮度。",
            "parameters": {
                "type": "object",
                "properties": {
                    "color": {
                        "type": "string",
                        "description": "十六进制颜色，如 #FF8800；off 表示关灯",
                    },
                    "brightness": {
                        "type": "integer",
                        "minimum": 0,
                        "maximum": 100,
                        "description": "亮度百分比，默认 60",
                    },
                },
                "required": ["color"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "led_effect",
            "description": "让 6 颗灯播放动态效果：呼吸、彩虹、闪烁或关闭。",
            "parameters": {
                "type": "object",
                "properties": {
                    "name": {
                        "type": "string",
                        "enum": ["breathe", "rainbow", "blink", "off"],
                    },
                    "brightness": {"type": "integer", "minimum": 0, "maximum": 100},
                },
                "required": ["name"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "led_off",
            "description": "关闭交互模块上全部 6 颗灯。用户说关灯、灭掉、别亮了时使用。",
            "parameters": {"type": "object", "properties": {}},
        },
    },
    {
        "type": "function",
        "function": {
            "name": "take_photo",
            "description": "用左侧摄像头拍一张照片并保存到主人的电脑。",
            "parameters": {
                "type": "object",
                "properties": {
                    "flash": {
                        "type": "boolean",
                        "description": "是否打开补光灯，默认 false",
                    }
                },
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "set_expression",
            "description": "改变团子脸上的表情，让它更像在回应。",
            "parameters": {
                "type": "object",
                "properties": {
                    "name": {
                        "type": "string",
                        "enum": ["idle", "happy", "thinking", "surprised", "sleepy"],
                    }
                },
                "required": ["name"],
            },
        },
    },
]


def load_config(path: str | None) -> dict:
    cfg = json.loads(json.dumps(DEFAULT_CONFIG))
    if path:
        with open(path, "r", encoding="utf-8") as handle:
            user = json.load(handle)
        for section, values in user.items():
            if isinstance(values, dict) and isinstance(cfg.get(section), dict):
                cfg[section].update(values)
            else:
                cfg[section] = values
    # Environment overrides keep secrets out of config files when desired.
    key = os.environ.get("DEEPSEEK_API_KEY")
    if key:
        cfg["llm"]["api_key"] = key
    base = os.environ.get("DEEPSEEK_BASE_URL")
    if base:
        cfg["llm"]["base_url"] = base
    return cfg


# --------------------------------------------------------------------------
# ASR
# --------------------------------------------------------------------------

_asr_lock = threading.Lock()
_asr_model = None


def _get_asr_model(cfg: dict):
    global _asr_model
    with _asr_lock:
        if _asr_model is None:
            from faster_whisper import WhisperModel  # imported lazily

            device = cfg["asr"].get("device", "auto")
            if device == "auto":
                device = "cpu"
            _asr_model = WhisperModel(
                cfg["asr"].get("model", "small"),
                device=device,
                compute_type=cfg["asr"].get("compute_type", "int8"),
            )
        return _asr_model


def wav_to_mono16k(wav_bytes: bytes) -> "np.ndarray":
    """Decode a PCM WAV into float32 mono @16 kHz.

    faster-whisper would otherwise use PyAV to decode, but recent PyAV dropped
    the ``metadata_errors`` argument that faster-whisper still passes. Feeding
    a numpy array sidesteps the decoder entirely, which is fine here because the
    device always sends 16-bit PCM WAV.
    """
    import numpy as np

    with wave.open(_BytesReader(wav_bytes), "rb") as handle:
        channels = handle.getnchannels()
        width = handle.getsampwidth()
        rate = handle.getframerate()
        frames = handle.readframes(handle.getnframes())

    if width == 1:
        samples = (np.frombuffer(frames, dtype=np.uint8).astype(np.float32) - 128.0) / 128.0
    elif width == 2:
        samples = np.frombuffer(frames, dtype="<i2").astype(np.float32) / 32768.0
    elif width == 4:
        samples = np.frombuffer(frames, dtype="<i4").astype(np.float32) / 2147483648.0
    else:
        raise RuntimeError(f"unsupported sample width {width * 8} bit")

    if channels > 1:
        samples = samples.reshape(-1, channels).mean(axis=1)

    target = 16000
    if rate != target and samples.size:
        # Linear resample: plenty for speech recognition, no extra dependency.
        duration = samples.size / float(rate)
        count = int(round(duration * target))
        source_index = np.arange(count, dtype=np.float64) * (rate / float(target))
        samples = np.interp(source_index, np.arange(samples.size), samples).astype(np.float32)

    return np.ascontiguousarray(samples, dtype=np.float32)


def transcribe(wav_bytes: bytes, cfg: dict) -> str:
    model = _get_asr_model(cfg)
    audio = wav_to_mono16k(wav_bytes)
    if audio.size == 0:
        return ""
    segments, _info = model.transcribe(
        audio,
        language=cfg["asr"].get("language") or None,
        vad_filter=True,
        beam_size=5,
    )
    text = "".join(segment.text for segment in segments).strip()
    if text:
        return text
    # Silence detection can drop a quiet but real clip; retry without VAD.
    segments, _info = model.transcribe(
        audio,
        language=cfg["asr"].get("language") or None,
        vad_filter=False,
        beam_size=5,
        condition_on_previous_text=False,
    )
    return "".join(segment.text for segment in segments).strip()


def wav_duration_seconds(wav_bytes: bytes) -> float:
    try:
        with wave.open(_BytesReader(wav_bytes), "rb") as handle:
            frames = handle.getnframes()
            rate = handle.getframerate() or 1
            return frames / float(rate)
    except Exception:
        return 0.0


class _BytesReader:
    """Minimal seekable file object so the wave module can read from memory."""

    def __init__(self, data: bytes):
        self._data = data
        self._pos = 0

    def read(self, size=-1):
        if size is None or size < 0:
            chunk = self._data[self._pos:]
            self._pos = len(self._data)
            return chunk
        chunk = self._data[self._pos:self._pos + size]
        self._pos += len(chunk)
        return chunk

    def seek(self, offset, whence=0):
        if whence == 0:
            self._pos = offset
        elif whence == 1:
            self._pos += offset
        else:
            self._pos = len(self._data) + offset
        return self._pos

    def tell(self):
        return self._pos


# --------------------------------------------------------------------------
# LLM (DeepSeek, OpenAI-compatible chat completions with tool calling)
# --------------------------------------------------------------------------


def _post_json(url: str, payload: dict, headers: dict, timeout: float) -> dict:
    data = json.dumps(payload).encode("utf-8")
    request = urllib.request.Request(url, data=data, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")
        raise RuntimeError(f"LLM HTTP {error.code}: {body[:400]}") from error


# Deterministic local commands. ASR returns both simplified and traditional
# forms and often garbles the phrase, so match on character sets rather than
# exact words; a missed match means the model answers without calling a tool.
PHOTO_MARKERS = ("拍照", "拍照", "拍張", "拍张", "拍一", "照相", "照片", "攝影",
                 "摄影", "自拍", "抓拍", "摄像", "攝像", "拍個", "拍个", "镜头",
                 "鏡頭")
PHOTO_VERBS = ("拍", "照")
OFF_MARKERS = ("关灯", "關燈", "关掉灯", "關掉燈", "灭灯", "滅燈", "别亮",
               "別亮", "把灯关", "把燈關")


def local_command(text: str) -> dict | None:
    if any(word in text for word in OFF_MARKERS):
        return {"type": "led_off"}
    if any(word in text for word in PHOTO_MARKERS):
        return {"type": "take_photo"}
    # Last resort: "拍/照" together with a picture word, e.g. "帮我照一张".
    if any(v in text for v in PHOTO_VERBS) and ("片" in text or "相" in text or "张" in text or "張" in text):
        return {"type": "take_photo"}
    return None


def chat(messages: list[dict], cfg: dict) -> dict:
    llm = cfg["llm"]
    if not llm.get("api_key"):
        raise RuntimeError("missing DeepSeek api_key (config.json or DEEPSEEK_API_KEY)")
    url = llm["base_url"].rstrip("/") + "/chat/completions"
    headers = {
        "Content-Type": "application/json",
        "Authorization": f"Bearer {llm['api_key']}",
    }

    actions: list[dict] = []
    # Bounded tool loop: the model may call tools, we answer, and it speaks.
    for _round in range(3):
        payload = {
            "model": llm.get("model", "deepseek-chat"),
            "messages": messages,
            "tools": TOOLS,
            "tool_choice": "auto",
            "temperature": llm.get("temperature", 0.8),
            "max_tokens": llm.get("max_tokens", 400),
        }
        result = _post_json(url, payload, headers, llm.get("timeout_s", 60))
        choice = (result.get("choices") or [{}])[0]
        message = choice.get("message") or {}
        tool_calls = message.get("tool_calls") or []
        if not tool_calls:
            return {"reply": (message.get("content") or "").strip(), "actions": actions}

        messages.append(message)
        for call in tool_calls:
            function = call.get("function") or {}
            name = function.get("name", "")
            try:
                args = json.loads(function.get("arguments") or "{}")
            except json.JSONDecodeError:
                args = {}
            action = {"type": name, **args}
            actions.append(action)
            messages.append(
                {
                    "role": "tool",
                    "tool_call_id": call.get("id", ""),
                    "content": json.dumps({"queued": True, "action": name}, ensure_ascii=False),
                }
            )

    # Tool loop did not converge; keep whatever the model said last.
    return {"reply": "我这就去办～", "actions": actions}


# --------------------------------------------------------------------------
# TTS (macOS `say` -> raw PCM so the device can stream it without a decoder)
# --------------------------------------------------------------------------


def synthesize(text: str, cfg: dict) -> bytes:
    tts = cfg.get("tts") or {}
    rate = int(tts.get("sample_rate", 24000))
    voice = tts.get("voice", "Tingting")
    with tempfile.TemporaryDirectory() as tmp:
        aiff = Path(tmp) / "speech.aiff"
        wav = Path(tmp) / "speech.wav"
        subprocess.run(
            ["say", "-v", voice, "-o", str(aiff), text],
            check=True,
            capture_output=True,
        )
        # 24 kHz, mono, signed 16-bit little endian: exactly what the codec
        # expects, so the firmware only has to write bytes to I2S.
        subprocess.run(
            ["afconvert", str(aiff), str(wav), "-f", "WAVE", "-d", f"LEI16@{rate}"],
            check=True,
            capture_output=True,
        )
        return wav_payload(wav.read_bytes())


def wav_payload(wav_bytes: bytes) -> bytes:
    """Return the raw PCM frames of a RIFF/WAVE file (drop the container)."""
    if wav_bytes[:4] != b"RIFF" or wav_bytes[8:12] != b"WAVE":
        return wav_bytes
    offset = 12
    while offset + 8 <= len(wav_bytes):
        chunk_id = wav_bytes[offset:offset + 4]
        chunk_size = struct.unpack("<I", wav_bytes[offset + 4:offset + 8])[0]
        body = offset + 8
        if chunk_id == b"data":
            return wav_bytes[body:body + chunk_size]
        offset = body + chunk_size + (chunk_size & 1)
    return wav_bytes


# --------------------------------------------------------------------------
# HTTP
# --------------------------------------------------------------------------


class Handler(BaseHTTPRequestHandler):
    server_version = "DeskPetHost/0.1"
    config: dict = DEFAULT_CONFIG
    sessions: dict[str, list[dict]] = {}
    sessions_lock = threading.Lock()

    def log_message(self, fmt, *args):  # quieter default logging
        sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % args))

    # -- helpers ---------------------------------------------------------
    def _send(self, status: int, payload: bytes, content_type: str):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def _json(self, status: int, obj: dict):
        self._send(status, json.dumps(obj, ensure_ascii=False).encode("utf-8"), "application/json")

    def _body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else b""

    def _json_body(self) -> dict:
        raw = self._body()
        if not raw:
            return {}
        return json.loads(raw.decode("utf-8"))

    def _history(self, session: str) -> list[dict]:
        with self.sessions_lock:
            return list(self.sessions.get(session, []))

    def _remember(self, session: str, role: str, content: str):
        with self.sessions_lock:
            history = self.sessions.setdefault(session, [])
            history.append({"role": role, "content": content})
            del history[:-12]  # keep the last few turns only

    # -- routing ---------------------------------------------------------
    def do_GET(self):
        if self.path.rstrip("/") in ("/v1/ping", "/ping"):
            llm = self.config["llm"]
            self._json(
                200,
                {
                    "ok": True,
                    "model": llm.get("model"),
                    "llm_key_present": bool(llm.get("api_key")),
                    "asr_model": self.config["asr"].get("model"),
                    "tts_enabled": bool(self.config.get("tts", {}).get("enabled")),
                },
            )
            return
        self._json(404, {"error": "not found"})

    def do_POST(self):
        path = self.path.rstrip("/")
        try:
            if path == "/v1/listen":
                body = self._body()
                if len(body) < 1000:
                    self._json(400, {"error": "audio too short"})
                    return
                seconds = wav_duration_seconds(body)
                # Keep the last clip so capture problems are diagnosable.
                try:
                    (ROOT / "last-clip.wav").write_bytes(body)
                except OSError:
                    pass
                try:
                    import numpy as np

                    pcm = wav_to_mono16k(body)
                    peak = float(np.max(np.abs(pcm))) if pcm.size else 0.0
                    rms = float(np.sqrt(np.mean(pcm ** 2))) if pcm.size else 0.0
                    print(f"[listen] {seconds:.2f}s peak={peak:.3f} rms={rms:.4f}")
                except Exception as error:
                    print(f"[listen] stats failed: {error}")
                text = transcribe(body, self.config)
                print(f"[listen] text={text!r}")
                self._json(200, {"text": text, "seconds": round(seconds, 2)})
                return

            if path == "/v1/chat":
                payload = self._json_body()
                text = (payload.get("text") or "").strip()
                session = payload.get("session") or "default"
                if not text:
                    self._json(400, {"error": "empty text"})
                    return
                messages = [{"role": "system", "content": SYSTEM_PROMPT.format(
                    name=self.config.get("pet", {}).get("name", "团团"))}]
                messages += self._history(session)
                messages.append({"role": "user", "content": text})
                forced = local_command(text)
                if forced is not None:
                    print(f"[local] {forced['type']} for {text!r}")
                    result = {"reply": "", "actions": [forced]}
                    if forced["type"] == "led_off":
                        result["reply"] = "灯关掉啦～"
                    elif forced["type"] == "take_photo":
                        result["reply"] = "咔嚓！"
                else:
                    result = chat(messages, self.config)
                self._remember(session, "user", text)
                if result.get("reply"):
                    self._remember(session, "assistant", result["reply"])
                self._json(200, result)
                return

            if path == "/v1/tts":
                payload = self._json_body()
                text = (payload.get("text") or "").strip()
                if not text:
                    self._json(400, {"error": "empty text"})
                    return
                pcm = synthesize(text, self.config)
                self._send(
                    200,
                    pcm,
                    f"audio/L16;rate={self.config['tts'].get('sample_rate', 24000)};channels=1",
                )
                return

            if path == "/v1/photo":
                body = self._body()
                PHOTO_DIR.mkdir(parents=True, exist_ok=True)
                name = time.strftime("%Y%m%d-%H%M%S") + ".jpg"
                target = PHOTO_DIR / name
                target.write_bytes(body)
                print(f"[photo] saved {target} ({len(body)} bytes)")
                self._json(200, {"ok": True, "file": str(target)})
                return
        except Exception as error:  # keep the device loop alive on failures
            print(f"[error] {path}: {error}", file=sys.stderr)
            self._json(500, {"error": str(error)})
            return

        self._json(404, {"error": "not found"})


def main(argv=None):
    parser = argparse.ArgumentParser(description="DeskPet host service")
    parser.add_argument("--config", default=str(ROOT / "config.json"))
    parser.add_argument("--host", default=None)
    parser.add_argument("--port", type=int, default=None)
    args = parser.parse_args(argv)

    cfg_path = args.config if Path(args.config).exists() else None
    if cfg_path is None:
        print(f"[warn] {args.config} not found, using defaults", file=sys.stderr)
    config = load_config(cfg_path)
    if args.host:
        config["server"]["host"] = args.host
    if args.port:
        config["server"]["port"] = args.port

    Handler.config = config
    host, port = config["server"]["host"], int(config["server"]["port"])
    # Load the ASR model before the first device request: shrinking the first
    # response matters because the device waits with a fixed timeout.
    def warm_asr():
        try:
            print("[asr] warming up model…", flush=True)
            _get_asr_model(config)
            print("[asr] model ready", flush=True)
        except Exception as error:  # keep serving; ASR retries lazily
            print(f"[asr] warmup failed: {error}", file=sys.stderr, flush=True)

    threading.Thread(target=warm_asr, daemon=True).start()

    server = ThreadingHTTPServer((host, port), Handler)
    print(f"DeskPet host listening on http://{host}:{port}")
    print(f"  LLM: {config['llm'].get('model')} @ {config['llm'].get('base_url')}")
    print(f"  ASR: {config['asr'].get('model')} ({config['asr'].get('language')})")
    print(f"  key present: {bool(config['llm'].get('api_key'))}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nbye")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
