"""Verify worker JSON output while an in-process Steam client writes diagnostics."""
from __future__ import annotations

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
from urllib.parse import unquote


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("worker", type=Path)
    parser.add_argument("plugin", type=Path)
    parser.add_argument("fixture", type=Path)
    options = parser.parse_args()
    worker, plugin, fixture = (
        path.resolve(strict=True) for path in (options.worker, options.plugin, options.fixture)
    )
    with tempfile.TemporaryDirectory(prefix="CR760 CLI 中文 ") as temporary, ExitStack() as stack:
        root = Path(temporary).resolve()
        steam, remote, cache, uploads = (root / name for name in ("Steam", "remote", "cache", "uploads"))
        for directory in (steam, remote, cache, uploads):
            directory.mkdir()
        shutil.copy2(fixture, steam / "steamclient64.dll")
        (steam / "account.txt").write_text("123", encoding="utf-8")
        game = remote / "st/12/存档 空格/slot.sav"
        game.parent.mkdir(parents=True)
        game.write_bytes(b"remote game save\0\xff")
        stats = {"440": {"stats": [{"id": 7, "value": 2}], "achievements": [],
                         "playtime": {"minutes_forever": 88}}}
        metadata = remote / "cr/123/0/stats.json"
        metadata.parent.mkdir(parents=True)
        metadata.write_text(json.dumps(stats), encoding="utf-8")
        configuration = steam / "config.json"
        configuration.write_text(
            json.dumps({"provider": "steam760", "steam_path": str(steam)}), encoding="utf-8"
        )
        request = root / "request.json"
        request.write_text(json.dumps({"operation": "list", "path": ""}), encoding="utf-8")

        class CloudHandler(BaseHTTPRequestHandler):
            def log_message(self, *_args: object) -> None:
                pass

            def do_GET(self) -> None:
                if not self.path.startswith("/download/"):
                    self.send_error(404)
                    return
                if self.headers.get("X-Cloud760-Token") != "fixture-download":
                    self.send_error(403)
                    return
                source = (remote / unquote(self.path[len("/download/"):])).resolve()
                if not source.is_relative_to(remote) or not source.is_file():
                    self.send_error(404)
                    return
                content = source.read_bytes()
                self.send_response(200)
                self.send_header("Content-Length", str(len(content)))
                self.end_headers()
                self.wfile.write(content)

        server = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), CloudHandler))
        stack.callback(server.shutdown)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        environment = dict(
            os.environ,
            CLOUDREDIRECT_CONFIG_DIR=str(steam),
            FL_CLOUD760_STORAGE_ROOT=str(remote),
            FL_CLOUD760_UPLOAD_ROOT=str(uploads),
            FL_CLOUD760_CACHE_ROOT=str(cache),
            FL_CLOUD760_CONTROL_ROOT=str(steam),
            FL_CLOUD760_HTTP_PORT=str(server.server_port),
        )
        responses: dict[str, dict] = {}
        for command in (
            ["provider-files", "steam760", str(configuration), str(request)],
            ["provider-quota", "steam760", str(configuration)],
            ["list-all-stats", "steam760"],
        ):
            result = root / f"{command[0]}.json"
            child = subprocess.run(
                [str(worker), "--cli", str(plugin), str(result), *command],
                capture_output=True, env=environment, timeout=30,
            )
            text = result.read_text(encoding="utf-8") if result.exists() else ""
            try:
                response = json.loads(text)
            except json.JSONDecodeError as error:
                raise AssertionError(
                    f"{command[0]} result must contain one complete JSON value, got {text[:300]!r}"
                ) from error
            assert child.returncode == 0 and response.get("success") is True, (
                command[0], child.returncode, response, child.stderr.decode("utf-8", errors="replace")
            )
            assert b"Steam fixture diagnostics" in child.stderr, (
                command[0], "Steam diagnostic output was not preserved on stderr"
            )
            responses[command[0]] = response
        files = responses["provider-files"]
        assert files["identity"] == "123" and files["complete"] is True
        assert [entry["path"] for entry in files["entries"]] == ["123/12/存档 空格/slot.sav"]
        quota = responses["provider-quota"]
        assert quota["identity"] == "123" and quota["used_files"] == 2 and quota["max_files"] == 10000
        assert quota["used_bytes"] > 0 and quota["max_bytes"] == 20_000_000_000, quota
        apps = responses["list-all-stats"]["apps"]
        assert len(apps) == 1 and apps[0]["account_id"] == "123" and apps[0]["app_id"] == "440"
        assert json.loads(apps[0]["content"]) == stats["440"]
        assert not any(cache.rglob("*")), "CLI accessed the local Steam cache"
        print("PASS: actual worker provider-files, provider-quota and list-all-stats return strict JSON with Steam diagnostics on stderr")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
