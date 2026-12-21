# Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
# SPDX-License-Identifier: Apache-2.0
"""Native regression against an isolated socket and speaker database, without a gateway."""

import argparse
import asyncio
import hashlib
import json
import subprocess
import sys
import tempfile
import wave
from contextlib import asynccontextmanager
from pathlib import Path

import httpx
from websockets.asyncio.client import unix_connect


def pcm(path):
    with wave.open(str(path)) as src:
        assert (src.getframerate(), src.getnchannels(), src.getsampwidth()) == (16000, 1, 2)
        return src.readframes(src.getnframes())


@asynccontextmanager
async def serve(binary, root, api):
    config = root / "service.json"
    config.write_text(json.dumps({"runtime": str(root), "api": api}))
    proc = await asyncio.create_subprocess_exec(binary, "--config", str(config))
    try:
        async with asyncio.timeout(15):
            while not (root / "api.sock").is_socket():
                assert proc.returncode is None
                await asyncio.sleep(0.05)
        transport = httpx.AsyncHTTPTransport(uds=str(root / "api.sock"))
        async with httpx.AsyncClient(transport=transport, base_url="http://localhost", timeout=65) as c:
            yield c, proc.pid
    finally:
        if proc.returncode is None:
            proc.terminate()
        assert await asyncio.wait_for(proc.wait(), 10) == 0


def a100_runtime(pid):
    # SPERT keeps idle workers for all A100 cores. Measure their CPU time, not just their presence.
    elapsed = {}
    for task in Path(f"/proc/{pid}/task").iterdir():
        try:
            cpu = int((task / "stat").read_text().rsplit(") ", 1)[1].split()[36])
            if 8 <= cpu <= 15:
                ns = int((task / "schedstat").read_text().split()[0])
                elapsed[(task.name, cpu)] = ns
        except (FileNotFoundError, ProcessLookupError):
            pass
    return elapsed


def check_affinity(daemon_pid, invoke, profiles, sample, text, wav, transcript, audio):
    # Run after both engines are warm. Each call must use the same API process.
    children = Path(f"/proc/{daemon_pid}/task/{daemon_pid}/children")
    (pid,) = children.read_text().split()
    for module in ("asr", "tts", "asr"):
        expected = {8 + core for core in profiles[module]["a100_cores"]}
        before = a100_runtime(pid)
        if module == "asr":
            assert invoke("asr", sample) == transcript
        else:
            invoke("tts", text, "-o", wav)
            assert wav.read_bytes() == audio
        after = a100_runtime(pid)
        assert children.read_text().split() == [pid]
        used = {}
        for key, ns in after.items():
            cpu = key[1]
            used[cpu] = used.get(cpu, 0) + (ns - before.get(key, 0)) / 1e6
        print("API PID", pid, module, "A100 CPU ms", dict(sorted(used.items())), flush=True)
        # Ignore sub-millisecond wakeups of idle workers.
        active = {cpu for cpu, ms in used.items() if ms >= 1}
        assert active == expected, (module, active, expected)


async def check(args, root):
    daemon, cli = args.bin / "voicekitd", args.bin / "voicekit-cli"
    profiles = json.loads(args.config.read_text())["api"]["local"]
    profiles["voiceprint"]["database"] = str(root / "test.db")
    profile = root / "profiles.json"
    profile.write_text(json.dumps(profiles))
    api = {"python": sys.executable, "local": profiles, "voiceprint_write": True, "max_inflight": 2}
    path = str(root / "api.sock")
    name = "test + 甲&乙"

    def invoke(*cmd, direct=False):
        opt = ["--config", profile] if direct else ["--backend", "service", "--socket", path]
        result = subprocess.run([cli, *opt, *cmd], stdout=subprocess.PIPE, timeout=75, check=True)
        return json.loads(result.stdout)

    async def stream(mode, audio=None, **options):
        async with unix_connect(path, uri="ws://localhost/v1/voice/stream", max_size=16 << 20) as ws:
            if audio:
                options.update(format="pcm_s16le", rate=16000, channels=1)
            await ws.send(json.dumps(dict(type="start", mode=mode, **options)))
            assert json.loads(await ws.recv())["type"] == "accepted"
            if audio:
                data = pcm(audio)
                for i in range(0, len(data), 8192):
                    await ws.send(data[i : i + 8192])
                await ws.send('{"type":"finish_input"}')
            event = json.loads(await ws.recv())
            if mode == "synthesize":
                assert event["type"] == "audio", event
                value = await ws.recv()
            else:
                assert event.pop("type") == ("asr" if mode == "transcribe" else mode) + ".final", event
                value = event
            assert json.loads(await ws.recv())["type"] == "done"
            return value

    async with serve(daemon, root, api) as (c, daemon_pid):
        caps = (await c.get("/v1/voice/capabilities")).raise_for_status().json()
        assert caps["backends"] == dict.fromkeys(
            ["transcribe", "vad", "kws", "synthesize", "voiceprint"], "local"
        )
        assert (await c.post("/v1/llm/chat/completions", json={})).status_code == 501
        assert (await c.post("/v1/asr/recognize", files={"file": b"bad"})).status_code == 400
        assert (
            await c.post("/v1/tts/synthesize", json={"text": "x", "model_dir": "/tmp"})
        ).status_code == 400
        for module, mode, wav in [
            ("asr", "transcribe", args.sample),
            ("vad", "vad", args.sample),
            ("kws", "kws", args.wake),
        ]:
            expected = invoke(module, wav, direct=True)
            assert invoke(module, wav) == expected
            assert await stream(mode, wav) == expected
            print(module, expected, flush=True)
            if module == "asr":
                transcript = expected
            if module == "kws":
                assert expected["detected"] and not invoke("kws", args.sample)["detected"]
        wav = root / "result.wav"
        invoke("tts", args.text, "-o", wav, direct=True)
        expected = wav.read_bytes()
        invoke("tts", args.text, "-o", wav)
        assert wav.read_bytes() == expected
        assert await stream("synthesize", input={"text": args.text}) == expected
        print("tts sha256", hashlib.sha256(expected).hexdigest(), flush=True)
        if args.check_a100:
            check_affinity(daemon_pid, invoke, profiles, args.sample, args.text, wav, transcript, expected)
        assert invoke("voiceprint", "enroll", name, args.sample)["speaker"] == name
        assert invoke("voiceprint", "verify", name, args.sample)["matched"]
        assert (await stream("voiceprint", args.sample, action="identify"))["speaker"] == name
        assert invoke("voiceprint", "list")["speakers"] == [name]
        results = await asyncio.gather(*(c.post("/v1/voiceprint/list") for _ in range(2)))
        assert all(r.json()["speakers"] == [name] for r in results)

    api.pop("voiceprint_write")
    async with serve(daemon, root, api) as (c, _):
        assert invoke("voiceprint", "list")["speakers"] == [name]
        assert (await c.post("/v1/voiceprint/remove", params={"name": name})).status_code == 403
        assert (await stream("voiceprint", action="list"))["speakers"] == [name]

    api.update(voiceprint_write=True, gateway="http://127.0.0.1:1")
    async with serve(daemon, root, api) as (c, _):
        backends = (await c.get("/v1/voice/capabilities")).json()["backends"]
        assert backends["chat"] == "gateway" and backends["transcribe"] == "local"
        assert (await stream("voiceprint", action="remove", name=name))["action"] == "remove"
        assert invoke("voiceprint", "list")["speakers"] == []
    print("voiceprint persistence, concurrency, read-only and hybrid routing passed", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("bin", "config", "sample", "wake"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--text", default="Hello.")
    parser.add_argument("--check-a100", action="store_true", help="verify EP CPU time on an idle K3")
    with tempfile.TemporaryDirectory(dir="/tmp") as temp:
        asyncio.run(check(parser.parse_args(), Path(temp)))
