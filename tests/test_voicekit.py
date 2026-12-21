# Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
# SPDX-License-Identifier: Apache-2.0
"""Hardware-independent tests, including a native service with a test audio device."""

import asyncio
import grp
import json
import os
import pwd
import signal
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


def command(name, cid=1, **args):
    return dict(v=1, type="cmd", name=name, id=cid, args=args)


class Profiles(unittest.TestCase):
    def test_robot_profile(self):
        configs = Path(__file__).resolve().parents[1] / "configs"
        robot = json.loads((configs / "robot.json").read_text())
        self.assertEqual(robot["runtime"], "/run/voicekit")
        self.assertEqual(robot["group"], "voicekit")
        self.assertEqual(robot["users"], {"omni-agent": "controller"})
        self.assertEqual(robot["audio"]["wake"], "kws")
        self.assertFalse(robot["api"]["share_group"])
        self.assertNotIn("audio", json.loads((configs / "local.json").read_text()))

    def test_preparation_requires_a_device_profile(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "profile.json"
            path.write_text(json.dumps({"runtime": d, "api": {"gateway": "http://127.0.0.1:1"}}))
            for flags, expected in (
                (["--prepare-audio"], "--prepare-audio requires an audio profile"),
                (["--prepare-audio", "--check"], "--check and --prepare-audio are mutually exclusive"),
            ):
                proc = subprocess.run([os.environ["VOICEKITD"], "--config", str(path), *flags],
                                      capture_output=True, text=True, timeout=10)
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn(expected, proc.stderr)
                self.assertFalse((Path(d) / "voice.sock").exists())
                self.assertFalse((Path(d) / "api.sock").exists())

    def test_api_profiles(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "config.json"

            def check(api, expected):
                path.write_text(json.dumps({"api": api}))
                proc = subprocess.run(
                    [os.environ["VOICEKITD"], "--check", "--config", str(path)],
                    capture_output=True,
                    timeout=5,
                )
                self.assertEqual(proc.returncode == 0, expected, proc.stderr)

            native = json.loads(
                subprocess.check_output([os.environ["VOICEKIT_CLI"], "asr", "info", "--schema"], timeout=5)
            )["x-native"]
            check({"local": {"asr": {}}}, native)
            for module in ("asr", "tts"):
                cli = os.environ["VOICEKIT_CLI"]
                schema = json.loads(subprocess.check_output([cli, module, "info", "--schema"], timeout=5))
                supported = "a100_cores" in schema["properties"]
                check({"local": {module: {"a100_cores": [3, 0]}}}, supported)
                for invalid in ("0-3", None, -1, [1, 1], [8], [True], [1.5], [2**64 - 1]):
                    check({"local": {module: {"a100_cores": invalid}}}, False)
                check({"local": {module: {"a100_cores": [1], "threads": 2}}}, False)
                check({"local": {module: {"a100_cores": [1], "provider": "cpu"}}}, False)
            check({"gateway": "http://localhost:1", "local": {"tts": {"speed": 1.1}}}, native)
            check({"local": {"kws": {}}, "kws_model_dir": "/tmp/models"}, False)
            if native:
                cli = os.environ["VOICEKIT_CLI"]
                for model in json.loads(subprocess.check_output([cli, "kws", "models"], timeout=5)):
                    schema = json.loads(
                        subprocess.check_output([cli, "kws", "info", "--model", model, "--schema"], timeout=5)
                    )
                    check({"local": {"kws": {"model": model}}}, schema["x-input-channels"] == 1)
            check({"local": {"voiceprint": {"database": "relative.db"}}}, False)
            check({"local": {"tts": {"speed": 0.1}}}, False)
            check({"local": {"llm": {}}}, False)
            check({"local": {"asr": {}}, "voiceprint_write": True}, False)
            check({"local": {}}, False)

    def test_model_discovery(self):
        cli = os.environ["VOICEKIT_CLI"]
        with tempfile.TemporaryDirectory() as d:

            def run(*args, success=True):
                proc = subprocess.run(
                    [cli, *args],
                    env={**os.environ, "XDG_CONFIG_HOME": d},
                    capture_output=True,
                    timeout=10,
                )
                self.assertEqual(proc.returncode == 0, success, proc.stderr)
                if success:
                    return json.loads(proc.stdout)

            for module in ("asr", "tts", "vad", "kws", "voiceprint"):
                names = run(module, "models")
                info = run(module, "info", "--schema")
                self.assertEqual(names, info["x-models"])
                if info["x-native"]:
                    self.assertIn(info["properties"]["model"]["default"], names)
                    run(module, "info", "--model", "__unknown__", success=False)
                else:
                    self.assertEqual(names, [])
            self.assertFalse((Path(d) / "voicekit" / "config.json").exists())

            if "qwen3-asr" in run("asr", "models"):
                run("asr", "set", "--language", "zh")
                result = run(
                    "asr",
                    "set",
                    "--model",
                    "qwen3-asr",
                    "--timeout",
                    "23",
                    "--endpoint",
                    "http://localhost:18064/v1/chat/completions",
                )
                self.assertNotIn("language", result)
                self.assertNotIn("provider", result)
                self.assertNotIn("a100_cores", result)
                run("asr", "set", "--a100-cores", "0", success=False)
                self.assertEqual(run("asr", "get")["timeout"], 23)
                run("asr", "set", "--threads", "2", success=False)
                run("asr", "set", "--endpoint", "file:///tmp/file", success=False)
                run("asr", "set", "--model", "__unknown__", success=False)
                self.assertEqual(run("asr", "get"), result)
                # A failed request must not look like a successful empty transcript.
                import socket
                import wave

                wav = Path(d) / "silence.wav"
                with wave.open(str(wav), "wb") as audio:
                    audio.setnchannels(1)
                    audio.setsampwidth(2)
                    audio.setframerate(16000)
                    audio.writeframes(bytes(32000))
                with socket.socket() as sock:
                    sock.bind(("127.0.0.1", 0))
                    url = f"http://127.0.0.1:{sock.getsockname()[1]}/v1/chat/completions"
                    run("asr", str(wav), "--endpoint", url, "--timeout", "1", success=False)
                local = run("asr", "set", "--model", "sensevoice")
                self.assertNotIn("endpoint", local)
                self.assertNotIn("timeout", local)

    def test_a100_cores(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "config.json"
            path.write_text("{}")

            def invoke(*args, success=True):
                proc = subprocess.run(
                    [os.environ["VOICEKIT_CLI"], "--config", path, *args], capture_output=True, timeout=5
                )
                self.assertEqual(proc.returncode == 0, success, proc.stderr)
                if success:
                    return json.loads(proc.stdout)

            for module, model in [
                ("asr", "sensevoice"),
                ("tts", "matcha_zh_en"),
                ("tts", "kokoro_zh"),
                ("tts", "vits_vctk"),
            ]:
                schema = invoke(module, "info", "--schema")
                if schema["x-native"] and model not in schema["x-models"]:
                    continue
                props = invoke(module, "info", "--model", model, "--schema")["properties"]
                if "a100_cores" not in props:
                    invoke(module, "set", "--model", model, "--a100-cores", "1", success=False)
                    continue
                self.assertTrue(props["a100_cores"]["uniqueItems"])
                invoke(module, "set", "--model", model, "--threads", "2")
                result = invoke(module, "set", "--a100-cores", "5,0-2,7")
                self.assertEqual(result["a100_cores"], [5, 0, 1, 2, 7])
                self.assertEqual(result["threads"], 5)
                self.assertEqual(result["provider"], "spacemit")
                self.assertEqual(invoke(module, "get"), result)
                saved = path.read_bytes()
                for invalid in ("", "0,", "3-1", "1-2,2", "8", "-1", "10", "0-4-6", "0;1", ",2"):
                    invoke(module, "set", "--a100-cores", invalid, success=False)
                invoke(module, "set", "--provider", "cpu", success=False)
                invoke(module, "set", "--a100-cores", "0-3", "--threads", "3", success=False)
                self.assertEqual(path.read_bytes(), saved)
                cleared = invoke(module, "set", "--a100-cores", "auto")
                self.assertEqual(cleared["a100_cores"], [])
                self.assertEqual(cleared["threads"], props["threads"]["default"])
            for module in ("kws", "vad", "voiceprint"):
                invoke(module, "set", "--a100-cores", "0", success=False)

    def test_schema_and_overrides(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "config.json"
            cmd = [os.environ["VOICEKIT_CLI"], "--config", str(path)]

            def invoke(*args, success=True):
                proc = subprocess.run([*cmd, *args], capture_output=True, timeout=5)
                self.assertEqual(proc.returncode == 0, success, proc.stderr)
                if success:
                    return json.loads(proc.stdout)

            invoke("tts", "set", "--model", "kokoro_zh", "--voice", "zf_001", "--threads", "3")
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            old = path.read_bytes()
            desc = invoke("tts", "info", "--schema")
            if desc["x-native"]:
                self.assertIn("matcha_zh_en", desc["x-models"])
            else:
                self.assertEqual(desc["x-models"], [])
            self.assertIn("voice", desc["properties"])
            invoke("tts", "set", "--threads", "0", success=False)
            invoke("tts", "set", "--model", "matcha_zh_en", "--voice", "wrong", success=False)
            invoke("kws", "set", "--threads", "3", success=False)
            invoke("vad", "set", "--stop-threshold", "0.9", success=False)
            self.assertEqual(path.read_bytes(), old)
            invoke("asr", "set", "--language", "zh")
            self.assertEqual(invoke("tts", "get")["threads"], 3)
            self.assertNotIn("voice", invoke("tts", "set", "--model", "matcha_zh_en"))
            self.assertEqual(invoke("asr", "reset")["language"], "auto")


@unittest.skipUnless(os.getenv("VOICEKIT_TEST_API"), "requires optional API dependencies")
class LocalRouting(unittest.IsolatedAsyncioTestCase):
    async def test_local_failure_stays_local(self):
        from unittest.mock import AsyncMock, patch

        import httpx

        with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "src/server"), *sys.path]):
            import api

        app = api.app_for({"local": {"asr": {}, "voiceprint": {}}, "gateway": "http://127.0.0.1:1"})
        with patch.object(api, "Native") as native:
            native.return_value.run = AsyncMock(side_effect=RuntimeError("model unavailable"))
            async with app.router.lifespan_context(app):
                transport = httpx.ASGITransport(app=app)
                async with httpx.AsyncClient(transport=transport, base_url="http://localhost") as c:
                    with patch.object(app.state.client, "stream", side_effect=AssertionError("unexpected relay")):
                        files = {"file": b"speech"}
                        self.assertEqual((await c.post("/v1/asr/recognize", files=files)).status_code, 502)
                        self.assertEqual(
                            (await c.post("/v1/voiceprint/enroll?name=guest", files=files)).status_code, 403
                        )
                        self.assertEqual(
                            (await c.post("/v1/asr/recognize", files={"wrong": b"audio"})).status_code, 400
                        )
                        native.return_value.run.assert_awaited_once_with("asr", {}, b"speech", api.MAX_RESPONSE)


class Service(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        tmp = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.path = self.root / "voice.sock"
        self.cfg = {
            "runtime": str(self.root),
            "audio": {},
            "users": {pwd.getpwuid(os.getuid()).pw_name: "controller"},
        }
        if self._testMethodName == "test_cross_uid":
            self.gid = pwd.getpwnam("nobody").pw_gid
            self.cfg["group"] = grp.getgrgid(self.gid).gr_name
            self.cfg["users"].update(daemon="observer", nobody="notification")
        if os.getenv("VOICEKIT_TEST_API"):
            self.gateway = await asyncio.start_server(self.fake_gateway, "127.0.0.1", 0)
            self.addCleanup(self.gateway.close)
            port = self.gateway.sockets[0].getsockname()[1]
            self.cfg["api"] = {"gateway": f"http://127.0.0.1:{port}", "python": sys.executable}
        api_only = self._testMethodName == "test_api_only"
        if api_only:
            del self.cfg["audio"], self.cfg["users"]
        cfg = self.root / "config.json"
        cfg.write_text(json.dumps(self.cfg))
        self.proc = await asyncio.create_subprocess_exec(os.environ["VOICEKITD"], "--config", str(cfg))
        self.addAsyncCleanup(self.stop)
        for _ in range(300):
            self.assertIsNone(self.proc.returncode)
            if api_only and (self.root / "api.sock").is_socket():
                break
            if self.path.exists():
                break
            await asyncio.sleep(0.03)
        self.assertEqual(self.path.is_socket(), not api_only)

    async def stop(self):
        if self.proc.returncode is None:
            self.proc.terminate()
            await asyncio.wait_for(self.proc.wait(), 8)
        self.assertFalse(self.path.exists())
        self.assertFalse((self.root / "api.sock").exists())

    async def connect(self):
        r, w = await asyncio.open_unix_connection(self.path)
        self.addCleanup(w.close)
        return r, w

    async def read(self, r):
        return json.loads(await asyncio.wait_for(r.readline(), 4))

    async def test_bus(self):
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o600)
        r, w = await self.connect()
        hello_msg = await self.read(r)
        self.assertEqual(hello_msg["type"], "hello")
        if not hello_msg["data"]["state"]["ready"]:
            while (await self.read(r))["name"] != "ready":
                pass
        other, _ = await self.connect()
        self.assertEqual((await self.read(other))["code"], "busy")
        w.write(b"[]\n" + json.dumps(command("say", text="hello")).encode() + b"\n")
        self.assertEqual((await self.read(r))["code"], "bad_request")
        self.assertEqual((await self.read(r))["data"]["turn_id"], 1)
        self.assertEqual((await self.read(r))["name"], "turn.start")
        self.assertEqual((await self.read(r))["data"]["status"], "completed")
        w.write(json.dumps(command("wake")).encode() + b"\n")
        self.assertTrue((await self.read(r))["ok"])
        self.assertEqual((await self.read(r))["data"]["source"], "bus")

    async def test_service_shutdown(self):
        r, _ = await self.connect()
        await self.read(r)
        pid = self.proc.pid
        os.kill(pid, signal.SIGTERM)
        self.assertEqual(await asyncio.wait_for(self.proc.wait(), 7), 0)
        await asyncio.wait_for(r.read(), 1)
        self.assertTrue(r.at_eof())

    async def test_singleton(self):
        inode = self.path.stat().st_ino
        second = await asyncio.create_subprocess_exec(
            os.environ["VOICEKITD"],
            "--config",
            str(self.root / "config.json"),
            stderr=asyncio.subprocess.PIPE,
        )
        await asyncio.wait_for(second.communicate(), 5)
        self.assertNotEqual(second.returncode, 0)
        self.assertEqual(self.path.stat().st_ino, inode)
        r, _ = await self.connect()
        self.assertEqual((await self.read(r))["type"], "hello")

    @unittest.skipUnless(sys.platform == "linux" and os.geteuid() == 0, "requires Linux setuid")
    async def test_cross_uid(self):
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o660)
        self.assertEqual(self.path.stat().st_gid, self.gid)
        r, w = await self.connect()
        if not (await self.read(r))["data"]["state"]["ready"]:
            while (await self.read(r))["name"] != "ready":
                pass
        script = """
import sys,json,socket
s = socket.socket(socket.AF_UNIX)
s.settimeout(4)
s.connect(sys.argv[1])
f = s.makefile("rb")
role = json.loads(f.readline())["data"]["state"]["role"]
def say(priority):
    s.sendall((json.dumps(dict(v=1,type="cmd",name="say",id=1,args=dict(
        text="navigation",priority=priority,role="controller")))+"\\n").encode())
    return json.loads(f.readline())
assert say("alert")["code"] == "unsupported"
result = say("notification")
if role == "notification":
    assert result["data"]["queued"]
else:
    assert result["code"] == "unsupported"
    print("observing", flush=True)
start = json.loads(f.readline())
assert start["name"] == "turn.start" and start["data"]["text"] == "navigation"
assert json.loads(f.readline())["data"]["status"] == "completed"
print(role)
"""
        listeners = []
        for user, role in (("daemon", "observer"), ("nobody", "notification")):
            account = pwd.getpwnam(user)
            proc = await asyncio.create_subprocess_exec(
                "/usr/bin/python3",
                "-I",
                "-B",
                "-c",
                script,
                str(self.path),
                user=account.pw_uid,
                group=account.pw_gid,
                extra_groups=[self.gid],
                stdout=asyncio.subprocess.PIPE,
            )
            listeners.append((proc, role))
            if role == "observer":
                self.assertEqual(await asyncio.wait_for(proc.stdout.readline(), 3), b"observing\n")
        for proc, role in listeners:
            out, _ = await asyncio.wait_for(proc.communicate(), 7)
            self.assertEqual(proc.returncode, 0)
            self.assertEqual(out.decode().strip(), role)
        w.write(json.dumps(command("status")).encode() + b"\n")
        status = await self.read(r)
        self.assertEqual(status["type"], "reply")
        self.assertEqual(status["data"]["role"], "controller")
        self.assertEqual(status["data"]["turn_id"], 0)

    @unittest.skipUnless(os.getenv("VOICEKIT_TEST_API") and sys.platform == "linux", "Linux API supervision")
    async def test_api_restart(self):
        import httpx

        path = self.root / "api.sock"
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        async with httpx.AsyncClient(
            transport=httpx.AsyncHTTPTransport(uds=str(path)), base_url="http://localhost"
        ) as c:
            self.assertEqual((await c.get("/v1/voice/capabilities")).status_code, 200)
        r, w = await self.connect()
        hello_msg = await self.read(r)
        session = hello_msg["data"]["state"]["session_id"]
        if not hello_msg["data"]["state"]["ready"]:
            while (await self.read(r))["name"] != "ready":
                pass
        pid = self.proc.pid

        def api_pid():
            for item in Path(f"/proc/{pid}/task/{pid}/children").read_text().split():
                try:
                    if b"/api.py\0" in Path(f"/proc/{item}/cmdline").read_bytes():
                        return int(item)
                except FileNotFoundError:
                    continue

        old = api_pid()
        self.assertIsNotNone(old)
        os.kill(old, signal.SIGKILL)
        async with asyncio.timeout(8):
            while api_pid() in (None, old):
                await asyncio.sleep(0.05)
        async with httpx.AsyncClient(
            transport=httpx.AsyncHTTPTransport(uds=str(path)), base_url="http://localhost"
        ) as c:
            self.assertEqual((await c.get("/v1/voice/capabilities")).status_code, 200)
        w.write(json.dumps(command("status")).encode() + b"\n")
        self.assertEqual((await self.read(r))["data"]["session_id"], session)

    @unittest.skipUnless(os.getenv("VOICEKIT_CLI"), "set VOICEKIT_CLI to test installed C++ client")
    async def test_cli(self):
        await asyncio.sleep(0.3)
        proc = await asyncio.create_subprocess_exec(
            os.environ["VOICEKIT_CLI"],
            "--socket",
            str(self.path),
            "say",
            "你好",
            stdout=asyncio.subprocess.PIPE,
        )
        out, _ = await asyncio.wait_for(proc.communicate(), 5)
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(json.loads(out.splitlines()[-1])["data"]["status"], "completed")

    @unittest.skipUnless(os.getenv("ROBOT_BRAIN_SRC"), "set ROBOT_BRAIN_SRC to test the existing robot brain")
    async def test_robot(self):
        sys.path.insert(0, os.environ["ROBOT_BRAIN_SRC"])
        from robot_brain.senses import Senses
        from robot_brain.senses.voice import VoiceConfig, VoicePort

        class Inbox:
            def put(self, *args, **kwargs):
                pass

        senses = Senses(Inbox())
        port = senses.voice = VoicePort(senses, VoiceConfig(socket=str(self.path)))
        await port.start()
        try:
            async with asyncio.timeout(5):
                while not port.can_hear:
                    await asyncio.sleep(0.02)
                port.say("你好")
                while not port.turns or port.speaking:
                    await asyncio.sleep(0.02)
                self.assertFalse(senses.blockers())
                self.assertFalse(port.queue)
                self.assertIsNotNone(port.turns[-1].end_ns)
                self.proc.terminate()
                while port.can_hear:
                    await asyncio.sleep(0.02)
                self.assertTrue(senses.blockers())
                self.assertFalse(port.turns)
            self.assertEqual(await asyncio.wait_for(self.proc.wait(), 7), 0)
        finally:
            await port.stop()

    async def fake_gateway(self, reader, writer):
        headers = (await reader.readuntil(b"\r\n\r\n")).decode()
        path = headers.split()[1]
        size = int(headers.lower().split("content-length: ")[1].splitlines()[0])
        body = await reader.readexactly(size)
        if path == "/v1/asr/recognize":
            self.assertIn(b"RIFF", body)
        result = b'{"text":"test"}'
        writer.write(
            b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
            + f"Content-Length: {len(result)}\r\n\r\n".encode()
            + result
        )
        await writer.drain()
        writer.close()

    @unittest.skipUnless(os.getenv("VOICEKIT_TEST_API"), "requires optional API dependencies")
    async def test_api_only(self):
        import httpx

        path = str(self.root / "api.sock")
        async with httpx.AsyncClient(
            transport=httpx.AsyncHTTPTransport(uds=path), base_url="http://localhost"
        ) as c:
            response = await c.post("/v1/llm/chat/completions", json={"messages": []})
            self.assertEqual(response.json(), {"text": "test"})
            self.assertEqual(
                (await c.post("/v1/llm/chat/completions", json={"stream": True})).status_code, 501
            )
            self.assertEqual((await c.post("/v1/tts/synthesize", json={"text": "Hello"})).status_code, 200)
            self.assertFalse(self.path.exists())
            self.assertFalse(list(self.root.glob(".audio-*")))

    @unittest.skipUnless(os.getenv("VOICEKIT_TEST_API"), "requires optional API dependencies")
    async def test_media(self):
        import httpx
        from websockets.asyncio.client import unix_connect

        path = str(self.root / "api.sock")
        async with httpx.AsyncClient(
            transport=httpx.AsyncHTTPTransport(uds=path), base_url="http://localhost"
        ) as c:
            info = await c.get("/v1/voice/capabilities")
            self.assertFalse(info.json()["device_control"])
            self.assertEqual(info.json()["backends"]["transcribe"], "gateway")
            self.assertEqual((await c.post("/v1/voiceprint/list")).status_code, 501)
            self.assertEqual((await c.post("/v1/voice/wake")).status_code, 404)
            self.assertEqual((await c.post("/v1/kws/detect")).status_code, 501)
            async with unix_connect(path, uri="ws://localhost/v1/voice/stream") as ws:
                await ws.send(
                    json.dumps(
                        dict(type="start", mode="transcribe", format="pcm_s16le", rate=16000, channels=1)
                    )
                )
                self.assertFalse(json.loads(await ws.recv())["partial"])
                self.assertEqual((await c.post("/v1/vad/analyze")).status_code, 429)
                await ws.send(bytes(640))
                await ws.send('{"type":"finish_input"}')
                self.assertEqual(json.loads(await ws.recv()), {"type": "asr.final", "text": "test"})
                self.assertEqual(json.loads(await ws.recv())["type"], "done")
            self.assertEqual((await c.post("/v1/vad/analyze", content=b"mock")).status_code, 200)
            if os.getenv("VOICEKIT_CLI"):
                wav = self.root / "clip.wav"
                wav.write_bytes(b"RIFF")
                proc = await asyncio.create_subprocess_exec(
                    os.environ["VOICEKIT_CLI"],
                    "--socket",
                    path,
                    "asr",
                    str(wav),
                    stdout=asyncio.subprocess.PIPE,
                )
                out, _ = await asyncio.wait_for(proc.communicate(), 5)
                self.assertEqual(proc.returncode, 0)
                self.assertEqual(json.loads(out)["text"], "test")


if __name__ == "__main__":
    unittest.main()
