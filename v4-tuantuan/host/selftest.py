#!/usr/bin/env python3
"""Offline self-test for the DeskPet host service.

Runs without a DeepSeek key and without a microphone: it stubs the HTTP call to
the model and checks that tool calls are converted into device actions, that the
WAV helper works, and that macOS TTS is wired correctly.

    python selftest.py
"""

from __future__ import annotations

import io
import json
import struct
import sys
import wave

import server


def make_wav(seconds: float = 1.0, rate: int = 16000) -> bytes:
    frames = int(seconds * rate)
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as handle:
        handle.setnchannels(1)
        handle.setsampwidth(2)
        handle.setframerate(rate)
        handle.writeframes(struct.pack("<h", 0) * frames)
    return buffer.getvalue()


def test_duration():
    wav = make_wav(1.5, 16000)
    assert abs(server.wav_duration_seconds(wav) - 1.5) < 0.05
    print("ok  wav duration")


def test_tool_actions():
    calls = {"n": 0}

    def fake_post(url, payload, headers, timeout):
        calls["n"] += 1
        if calls["n"] == 1:
            return {
                "choices": [
                    {
                        "message": {
                            "role": "assistant",
                            "content": None,
                            "tool_calls": [
                                {
                                    "id": "call_1",
                                    "type": "function",
                                    "function": {
                                        "name": "led_fill",
                                        "arguments": json.dumps(
                                            {"color": "#FFB74D", "brightness": 50}
                                        ),
                                    },
                                },
                                {
                                    "id": "call_2",
                                    "type": "function",
                                    "function": {
                                        "name": "take_photo",
                                        "arguments": json.dumps({"flash": False}),
                                    },
                                },
                            ],
                        }
                    }
                ]
            }
        return {
            "choices": [
                {"message": {"role": "assistant", "content": "灯调暖了，也拍好啦～"}}
            ]
        }

    original = server._post_json
    server._post_json = fake_post
    try:
        cfg = json.loads(json.dumps(server.DEFAULT_CONFIG))
        cfg["llm"]["api_key"] = "test"
        result = server.chat([{"role": "user", "content": "开个暖灯顺便拍张照"}], cfg)
    finally:
        server._post_json = original

    assert result["reply"] == "灯调暖了，也拍好啦～", result
    types = [a["type"] for a in result["actions"]]
    assert types == ["led_fill", "take_photo"], result["actions"]
    assert result["actions"][0]["color"] == "#FFB74D"
    print(f"ok  tool actions {types}")


def test_missing_key():
    cfg = json.loads(json.dumps(server.DEFAULT_CONFIG))
    cfg["llm"]["api_key"] = ""
    try:
        server.chat([{"role": "user", "content": "hi"}], cfg)
    except RuntimeError as error:
        assert "api_key" in str(error)
        print("ok  missing key guarded")
    else:
        raise AssertionError("expected RuntimeError for missing key")


def test_tts():
    cfg = json.loads(json.dumps(server.DEFAULT_CONFIG))
    try:
        pcm = server.synthesize("你好呀，我是团团。", cfg)
    except Exception as error:  # say/afconvert only exist on macOS
        print(f"skip tts ({error})")
        return
    assert len(pcm) > 1000, len(pcm)
    assert len(pcm) % 2 == 0
    print(f"ok  tts {len(pcm)} bytes")


if __name__ == "__main__":
    test_duration()
    test_tool_actions()
    test_missing_key()
    test_tts()
    print("all host self-tests passed")
    sys.exit(0)
