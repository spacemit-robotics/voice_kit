# Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
# SPDX-License-Identifier: Apache-2.0
"""Optional, separate inference process. The API has no handle to the robot bus."""

from __future__ import annotations

import asyncio
import io
import json
import os
import socket
import sys
import uuid
import wave
from contextlib import asynccontextmanager

import httpx
import uvicorn
from starlette.applications import Starlette
from starlette.requests import ClientDisconnect
from starlette.responses import JSONResponse, Response
from starlette.routing import Route, WebSocketRoute
from starlette.websockets import WebSocketDisconnect

from native import Native, upload

LIMIT = 4 * 1024 * 1024
MAX_RESPONSE = 16 * 1024 * 1024
ROUTES = {
    "transcribe": "/v1/asr/recognize",
    "vad": "/v1/vad/analyze",
    "synthesize": "/v1/tts/synthesize",
    "chat": "/v1/llm/chat/completions",
    "kws": "/v1/kws/detect",
}
MODULES = {"transcribe": "asr", "vad": "vad", "synthesize": "tts", "kws": "kws", "voiceprint": "voiceprint"}
SPEAKER_ACTIONS = ("identify", "verify", "list", "enroll", "remove")


def tts_args(obj):
    text = obj.get("text")
    if (
        set(obj) - {"text", "response_format", "stream"}
        or obj.get("response_format", "wav") != "wav"
        or not isinstance(text, str)
        or not text.strip()
        or "\0" in text
        or len(text) > 2048
    ):
        raise ValueError("invalid synthesis request")
    return {"text": text}


def speaker_args(action, name, writable):
    if action not in SPEAKER_ACTIONS:
        raise ValueError("unknown action")
    if action in ("enroll", "remove") and not writable:
        raise PermissionError("voiceprint is read-only")
    named = action not in ("identify", "list")
    if (
        not isinstance(name, str)
        or bool(name) != named
        or "\0" in name
        or len(name.encode()) > 128
        or (named and not name.strip())
    ):
        raise ValueError("invalid name")
    return {"action": action, "name": name}


def wave_file(pcm):
    out = io.BytesIO()
    with wave.open(out, "wb") as audio:
        audio.setparams((1, 2, 16000, 0, "NONE", ""))
        audio.writeframes(pcm)
    return out.getvalue()


async def read_body(response):
    payload = bytearray()
    async for part in response.aiter_bytes():
        if len(payload) + len(part) > MAX_RESPONSE:
            raise RuntimeError("response too large")
        payload.extend(part)
    return bytes(payload)


def detect(pcm, model_dir):
    import numpy as np
    import spacemit_kws

    audio = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0
    result = spacemit_kws.detect(audio, model_dir=model_dir, sample_rate=16000)
    if not result.success:
        raise RuntimeError("KWS failed")
    return {
        "keyword": result.keyword,
        "score": result.score,
        "detected": result.is_wake_word,
        "timestamp_ms": result.timestamp_ms,
    }


def app_for(cfg):
    gateway = cfg.get("gateway")
    kws = cfg.get("kws_model_dir")
    local = cfg.get("local", {})
    writable = cfg.get("voiceprint_write", False)
    backends = {m: "gateway" for m in ROUTES if gateway and m != "kws"}
    if kws:
        backends["kws"] = "python"
    backends.update({mode: "local" for mode, module in MODULES.items() if module in local})
    modes = list(backends)
    slots = asyncio.Semaphore(cfg.get("max_inflight", 1))

    @asynccontextmanager
    async def lifespan(app):
        headers = {}
        if key := os.environ.get("VOICEKIT_GATEWAY_KEY"):
            headers["X-API-Key"] = key
        async with httpx.AsyncClient(
            base_url=gateway or "", timeout=45, headers=headers, trust_env=False
        ) as client:
            app.state.client = client
            app.state.native = Native(local) if local else None
            try:
                yield
            finally:
                if app.state.native:
                    app.state.native.close()

    async def capabilities(request):
        return JSONResponse(
            {
                "modes": modes,
                "backends": backends,
                "voiceprint_actions": (
                    [a for a in SPEAKER_ACTIONS if writable or a not in ("enroll", "remove")]
                    if "voiceprint" in local
                    else []
                ),
                "stream_input": True,
                "partial_results": False,
                "endpoint": "manual",
                "device_control": False,
                "max_bytes": LIMIT,
            }
        )

    async def invoke(request):
        path = request.scope["path"]
        mode = next((m for m, url in ROUTES.items() if url == path), "voiceprint")
        if mode not in modes:
            return JSONResponse({"error": "unsupported"}, status_code=501)
        if slots.locked():
            return JSONResponse({"error": "busy"}, status_code=429)
        async with slots:
            try:
                async with asyncio.timeout(60):
                    body = bytearray()
                    async for chunk in request.stream():
                        if len(body) + len(chunk) > LIMIT:
                            return JSONResponse({"error": "too_large"}, status_code=413)
                        body.extend(chunk)
                    if backends[mode] == "local":
                        query = request.query_params
                        if query and (
                            mode != "voiceprint" or list(query) != ["name"] or len(query.getlist("name")) != 1
                        ):
                            raise ValueError
                        args, audio = {}, None
                        content_type = request.headers.get("content-type", "")
                        if mode == "synthesize":
                            obj = json.loads(body)
                            if not isinstance(obj, dict) or obj.get("stream"):
                                raise ValueError
                            args = tts_args(obj)
                        elif mode == "kws":
                            if not body or len(body) % 2 or content_type != "audio/pcm":
                                raise ValueError
                            audio = wave_file(body)
                        else:
                            if mode == "voiceprint":
                                args = speaker_args(
                                    request.path_params["action"], query.get("name", ""), writable
                                )
                            if args.get("action") not in ("list", "remove"):
                                audio = await upload(content_type, bytes(body))
                            elif body:
                                raise ValueError
                        result = await request.app.state.native.run(MODULES[mode], args, audio, MAX_RESPONSE)
                        if mode == "synthesize":
                            return Response(result, media_type="audio/wav")
                        return JSONResponse(result)
                    if mode == "kws":
                        if not body or len(body) % 2 or request.headers.get("content-type") != "audio/pcm":
                            return JSONResponse({"error": "expected_pcm_s16le_16000_mono"}, status_code=400)
                        return JSONResponse(await asyncio.to_thread(detect, body, kws))
                    if mode in ("chat", "synthesize"):
                        obj = json.loads(body)
                        if not isinstance(obj, dict):
                            raise ValueError
                        if obj.get("stream"):
                            return JSONResponse({"error": "stream_unsupported"}, status_code=501)
                    # Fixed routes only. Never forward arbitrary methods, credentials or model admin paths.
                    headers = {
                        "content-type": request.headers.get("content-type", "application/octet-stream")
                    }
                    async with request.app.state.client.stream(
                        "POST", path, params=request.query_params, headers=headers, content=bytes(body)
                    ) as r:
                        payload = await read_body(r)
                        keep = {"content-type", "x-sample-rate", "x-duration-ms", "x-processing-ms", "x-rtf"}
                        return Response(
                            payload,
                            status_code=r.status_code,
                            headers={k: v for k, v in r.headers.items() if k in keep},
                        )
            except PermissionError:
                return JSONResponse({"error": "read_only"}, status_code=403)
            except (ValueError, RecursionError):
                return JSONResponse({"error": "bad_request"}, status_code=400)
            except (TimeoutError, httpx.HTTPError, RuntimeError, ImportError, ClientDisconnect):
                return JSONResponse({"error": "inference_unavailable"}, status_code=502)

    async def media(ws):
        await ws.accept()
        if slots.locked():
            await ws.send_json({"type": "error", "code": "busy"})
            await ws.close(code=1013)
            return
        try:
            async with slots, asyncio.timeout(60):
                start = await ws.receive_json()
                mode = start.get("mode")
                if start.get("type") != "start" or mode not in modes or start.get("partial"):
                    raise ValueError
                args = {}
                if mode == "voiceprint":
                    args = speaker_args(start["action"], start.get("name", ""), writable)
                no_audio = args.get("action") in ("list", "remove")
                if (
                    mode in ("transcribe", "vad", "kws", "voiceprint")
                    and not no_audio
                    and (
                        start.get("format") != "pcm_s16le"
                        or start.get("rate") != 16000
                        or start.get("channels") != 1
                        or start.get("endpoint", "manual") != "manual"
                    )
                ):
                    raise ValueError
                await ws.send_json(
                    {
                        "type": "accepted",
                        "session_id": uuid.uuid4().hex,
                        "partial": False,
                        "aec": False,
                        "endpoint": "manual",
                    }
                )
                if no_audio:
                    result = await ws.app.state.native.run("voiceprint", args, None, MAX_RESPONSE)
                    await ws.send_json({**result, "type": "voiceprint.final"})
                elif mode in ("synthesize", "chat"):
                    body = start["input"]
                    if not isinstance(body, dict) or body.get("stream"):
                        raise ValueError
                    if backends[mode] == "local":
                        payload = await ws.app.state.native.run("tts", tts_args(body), None, MAX_RESPONSE)
                    else:
                        if mode == "synthesize":
                            body["response_format"] = "wav"
                        async with ws.app.state.client.stream("POST", ROUTES[mode], json=body) as r:
                            r.raise_for_status()
                            payload = await read_body(r)
                    if mode == "synthesize":
                        await ws.send_json({"type": "audio", "format": "wav"})
                        await ws.send_bytes(payload)
                    else:
                        await ws.send_json({"type": "chat.final", "result": json.loads(payload)})
                else:
                    pcm = bytearray()
                    while True:
                        msg = await ws.receive()
                        if msg["type"] == "websocket.disconnect":
                            return
                        if msg.get("bytes") is not None:
                            part = msg["bytes"]
                            if len(part) % 2 or len(pcm) + len(part) > LIMIT:
                                raise ValueError
                            pcm.extend(part)
                            continue
                        event = json.loads(msg["text"])["type"]
                        if event == "cancel":
                            await ws.send_json({"type": "cancelled"})
                            return
                        if event != "finish_input" or not pcm:
                            raise ValueError
                        break
                    if backends[mode] == "local":
                        result = await ws.app.state.native.run(
                            MODULES[mode], args, wave_file(pcm), MAX_RESPONSE
                        )
                    elif mode == "kws":
                        result = await asyncio.to_thread(detect, pcm, kws)
                    else:
                        files = {"file": ("speech.wav", wave_file(pcm), "audio/wav")}
                        async with ws.app.state.client.stream("POST", ROUTES[mode], files=files) as r:
                            r.raise_for_status()
                            result = json.loads(await read_body(r))
                    name = "asr" if mode == "transcribe" else mode
                    await ws.send_json({**result, "type": f"{name}.final"})
                await ws.send_json({"type": "done"})
        except WebSocketDisconnect:
            return
        except PermissionError:
            await ws.send_json({"type": "error", "code": "read_only"})
        except (KeyError, TypeError, AttributeError, ValueError, RecursionError):
            await ws.send_json({"type": "error", "code": "bad_request"})
        except (TimeoutError, httpx.HTTPError, RuntimeError, ImportError):
            await ws.send_json({"type": "error", "code": "inference_unavailable"})
        finally:
            if ws.client_state.name == "CONNECTED":
                await ws.close()

    routes = [Route(url, invoke, methods=["POST"]) for url in ROUTES.values()]
    routes.append(Route("/v1/voiceprint/{action}", invoke, methods=["POST"]))
    routes += [Route("/v1/voice/capabilities", capabilities), WebSocketRoute("/v1/voice/stream", media)]
    return Starlette(routes=routes, lifespan=lifespan)


if __name__ == "__main__":
    config = json.loads(sys.argv[1])
    server = uvicorn.Server(
        uvicorn.Config(
            app_for(config),
            access_log=False,
            proxy_headers=False,
            ws_max_size=LIMIT,
            limit_concurrency=32,
            timeout_graceful_shutdown=2,
        )
    )
    server.run(sockets=[socket.socket(fileno=int(sys.argv[2]))])
