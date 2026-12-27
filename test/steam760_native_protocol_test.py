"""Run the real Steam760 provider against isolated Steam UM and HTTP fixtures."""
from __future__ import annotations

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import io
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import zipfile
from urllib.parse import unquote


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--mode", choices=("provider", "runtime"), default="provider")
    options = parser.parse_args()
    executable, fixture = (value.resolve(strict=True) for value in (options.executable, options.fixture))
    with tempfile.TemporaryDirectory(prefix="CR760 native 中文 ") as temporary, ExitStack() as stack:
        root = Path(temporary).resolve()
        steam, remote, uploads, cache, wire = (
            root / name for name in ("Steam 安装目录", "远端文件", "上传暂存", "本地缓存", "HTTP 载荷")
        )
        for directory in (steam, remote, uploads, cache, wire):
            directory.mkdir()
        shutil.copy2(fixture, steam / "steamclient64.dll")
        (steam / "account.txt").write_text("123", encoding="utf-8")

        def zipped(data: bytes, names: tuple[str, ...] = ("z",), method: int = zipfile.ZIP_DEFLATED) -> bytes:
            output = io.BytesIO()
            with zipfile.ZipFile(output, "w", compression=method) as archive:
                for name in names:
                    archive.writestr(name, data)
            return output.getvalue()

        if options.mode == "provider":
            raw = bytes(range(256)) * 32
            archive = zipped(raw)
            bad_crc = bytearray(zipped(raw, method=zipfile.ZIP_STORED))
            bad_crc[31] ^= 0x80
            encrypted = bytearray(archive)
            encrypted[6] |= 1
            encrypted[encrypted.index(b"PK\x01\x02") + 8] |= 1
            oversized = bytearray(archive)
            oversized[22:26] = (64 * 1024 * 1024 + 1).to_bytes(4, "little")
            central = oversized.index(b"PK\x01\x02")
            oversized[central + 24:central + 28] = (64 * 1024 * 1024 + 1).to_bytes(4, "little")
            cases = {
                "deflated": (raw, archive),
                "stored": (raw, zipped(raw, method=zipfile.ZIP_STORED)),
                "empty": (b"", zipped(b"")),
                "native-zip": (archive, archive),
                "invalid-not-zip": (raw, b"not a zip file"),
                "invalid-truncated": (raw, archive[:-8]),
                "invalid-name": (raw, zipped(raw, ("save.sav",))),
                "invalid-multiple": (raw, zipped(raw, ("z", "extra"))),
                "invalid-size": (raw, zipped(raw + b"extra")),
                "invalid-hash": (raw, zipped(bytes(reversed(raw)))),
                "invalid-crc": (raw, bytes(bad_crc)),
                "invalid-encrypted": (raw, bytes(encrypted)),
                "invalid-oversized": (raw, bytes(oversized)),
            }
            for name, (original, payload) in cases.items():
                for directory, data in ((remote, original), (wire, payload)):
                    destination = directory / "compression" / name
                    destination.parent.mkdir(exist_ok=True)
                    destination.write_bytes(data)

        def trace(value: str) -> None:
            with (steam / "trace.txt").open("a", encoding="utf-8") as output:
                output.write(value + "\n")

        def status(method: str) -> int:
            once = steam / f"http_{method}_status_once.txt"
            if once.exists():
                code = int(once.read_text(encoding="utf-8").strip())
                once.unlink()
                return code
            control = steam / f"http_{method}_status.txt"
            return int(control.read_text(encoding="utf-8").strip()) if control.exists() else 200

        def payload_path(directory: Path, request: str, prefix: str) -> Path | None:
            if not request.startswith(prefix):
                return None
            relative = Path(unquote(request[len(prefix):]))
            destination = (directory / relative).resolve()
            return destination if relative.parts and destination.is_relative_to(directory) else None

        class CloudHandler(BaseHTTPRequestHandler):
            def log_message(self, *_args: object) -> None:
                pass

            def do_PUT(self) -> None:
                data = self.rfile.read(int(self.headers["Content-Length"]))
                trace("HTTP PUT " + unquote(self.path))
                code = status("put")
                if code != 200:
                    self.send_error(code)
                    return
                if self.headers.get("X-Cloud760-Token") != "fixture-upload":
                    self.send_error(403)
                    return
                destination = payload_path(uploads, self.path, "/upload/")
                if destination is None:
                    self.send_error(404)
                    return
                destination.parent.mkdir(parents=True, exist_ok=True)
                offset = int(self.headers.get("X-Cloud760-Offset", "0"))
                with destination.open("r+b" if offset else "wb") as output:
                    output.seek(offset)
                    output.write(data)
                self.send_response(200)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_POST(self) -> None:
                data = self.rfile.read(int(self.headers["Content-Length"]))
                trace("HTTP POST " + unquote(self.path))
                destination = payload_path(uploads, self.path, "/finalize/")
                if (destination is None or not destination.is_file() or
                        self.headers.get("X-Cloud760-Token") != "fixture-upload" or
                        data != b"fixture-complete"):
                    self.send_error(400)
                    return
                destination.with_name(destination.name + ".finalized").write_bytes(data)
                self.send_response(200)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_GET(self) -> None:
                trace("HTTP GET " + unquote(self.path))
                code = status("get")
                if code != 200:
                    self.send_error(code)
                    return
                if self.headers.get("X-Cloud760-Token") != "fixture-download":
                    self.send_error(403)
                    return
                source = payload_path(wire, self.path, "/download/")
                if source is None or not source.is_file():
                    source = payload_path(remote, self.path, "/download/")
                if source is None or not source.is_file():
                    self.send_error(404)
                    return
                data = source.read_bytes()
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                disconnect = steam / "http_get_disconnect_once.txt"
                if disconnect.exists():
                    disconnect.unlink()
                    self.wfile.write(data[:len(data) // 2])
                    self.wfile.flush()
                    self.close_connection = True
                    return
                self.wfile.write(data)

        server = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), CloudHandler))
        stack.callback(server.shutdown)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        environment = dict(
            os.environ,
            FL_CLOUD760_STORAGE_ROOT=str(remote),
            FL_CLOUD760_UPLOAD_ROOT=str(uploads),
            FL_CLOUD760_CACHE_ROOT=str(cache),
            FL_CLOUD760_WIRE_ROOT=str(wire),
            FL_CLOUD760_CONTROL_ROOT=str(steam),
            FL_CLOUD760_HTTP_PORT=str(server.server_port),
            PYTHONUTF8="1",
        )
        process = subprocess.Popen(
            [str(executable), str(fixture), str(steam)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env=environment,
        )
        try:
            output, _ = process.communicate(timeout=90)
        except subprocess.TimeoutExpired:
            subprocess.run(
                ["taskkill", "/PID", str(process.pid), "/T", "/F"],
                capture_output=True,
                timeout=15,
                check=False,
            )
            output, _ = process.communicate(timeout=15)
            print(output.decode("utf-8", errors="replace"), end="")
            raise
        print(output.decode("utf-8", errors="replace"), end="")
        if process.returncode:
            return process.returncode
        methods = (steam / "trace.txt").read_text(encoding="utf-8").splitlines()
        upload_methods = ("Cloud.ClientBeginFileUpload#1", "Cloud.ClientCommitFileUpload#1") if options.mode == "runtime" else (
            "Cloud.BeginHTTPUpload#1", "Cloud.CommitHTTPUpload#1"
        )
        assert upload_methods[0] in methods, "provider did not request a server upload"
        assert upload_methods[1] in methods, "provider did not commit a server upload"
        assert "Cloud.ClientFileDownload#1" in methods, "provider did not read back from the server"
        assert any(line.startswith("HTTP PUT ") for line in methods), "upload skipped HTTP PUT"
        assert any(line.startswith("HTTP GET ") for line in methods), "readback skipped HTTP GET"
        if options.mode == "runtime":
            assert "Cloud.BeginAppUploadBatch#1" in methods, "runtime did not begin its server batch"
            assert "Cloud.CompleteAppUploadBatchBlocking#1" in methods, "runtime did not complete its server batch"
        assert not any(line.startswith("CACHE ") for line in methods), "provider accessed the local Steam cache"
        assert not any(cache.rglob("*")), "provider changed its empty local Steam cache"
        print(json.dumps({"fixture": "SteamClient020 UnifiedMessages + HTTP", "mode": options.mode, "exit": 0,
                          "native_operations": len(methods), "steam_ipc": False,
                          "cache_untouched": True}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
