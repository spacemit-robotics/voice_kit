# Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
# SPDX-License-Identifier: Apache-2.0
"""Private adapter to the same C++ engines used by voicekit-cli."""

import asyncio
import ctypes as ct
import json
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from starlette.formparsers import MultiPartException, MultiPartParser


async def upload(content_type, body):
    if content_type.partition(";")[0].strip().lower() != "multipart/form-data":
        raise ValueError("expected multipart audio")

    async def chunks():
        yield body

    try:
        form = await MultiPartParser(
            {"Content-Type": content_type}, chunks(), max_files=1, max_fields=0
        ).parse()
    except (MultiPartException, KeyError) as exc:
        raise ValueError("invalid multipart audio") from exc
    try:
        if "file" not in form:
            raise ValueError("missing audio")
        return await form["file"].read()
    finally:
        await form.close()


class Native:
    def __init__(self, profiles):
        self.lib = ct.CDLL(str(Path(__file__).with_name("voicekit_native.so")))
        self.lib.vk_open.argtypes = [ct.c_char_p]
        self.lib.vk_open.restype = ct.c_void_p
        self.lib.vk_close.argtypes = [ct.c_void_p]
        self.lib.vk_close.restype = None
        self.lib.vk_run.argtypes = [ct.c_void_p, ct.c_char_p, ct.c_int]
        self.lib.vk_run.restype = ct.c_char_p
        self.models = self.lib.vk_open(json.dumps(profiles).encode())
        if not self.models:
            raise RuntimeError("cannot configure native inference")
        # Engines have mutable state. A timed-out call can still be running.
        self.worker = ThreadPoolExecutor(max_workers=1, thread_name_prefix="voicekit")

    def close(self):
        self.worker.shutdown(wait=True, cancel_futures=True)
        self.lib.vk_close(self.models)

    async def run(self, module, args, audio, limit):
        loop = asyncio.get_running_loop()
        return await loop.run_in_executor(self.worker, self._run, module, args, audio, limit)

    def _run(self, module, args, audio, limit):
        request = json.dumps({"module": module, **args}).encode()
        # The worker owns the file even if the client disconnects. Neither
        # filenames nor filesystem paths cross the inference API.
        with tempfile.TemporaryFile() as f:
            if audio is not None:
                if not audio:
                    raise ValueError("empty audio")
                f.write(audio)
                f.seek(0)
            fd = f.fileno() if audio is not None or module == "tts" else -1
            reply = self.lib.vk_run(self.models, request, fd)
            if reply is None:
                raise RuntimeError("native inference failed")
            if not reply:
                raise ValueError("invalid input")
            if module != "tts":
                return json.loads(reply)
            f.seek(0)
            wav = f.read(limit + 1)
            if len(wav) > limit:
                raise RuntimeError("audio too large")
            return wav
