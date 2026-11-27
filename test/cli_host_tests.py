"""Exercise the DLL CLI against offline, isolated UTF-8 folder storage."""
from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main() -> None:
    if len(sys.argv) > 2 and sys.argv[2] == "--child":
        library = ctypes.CDLL(sys.argv[1])
        entry = library.CloudRedirect_CliMain
        entry.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)]
        entry.restype = ctypes.c_int
        arguments = [b"host", b"--cli", *(argument.encode("utf-8") for argument in sys.argv[3:])]
        raise SystemExit(entry(len(arguments), (ctypes.c_char_p * len(arguments))(*arguments)))
    library = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="CloudRedirect CLI 中文 ") as temporary:
        root = Path(temporary)
        configuration = root / "独立配置"
        storage = root / "存档 storage"
        configuration.mkdir()
        stats = storage / "123" / "0" / "stats.json"
        stats.parent.mkdir(parents=True)
        content = {"playtime": {"minutes_forever": 123}, "stats": []}
        stats.write_text(json.dumps({"440": content}), encoding="utf-8")
        (configuration / "config.json").write_text(json.dumps({"sync_path": str(storage)}), encoding="utf-8")
        environment = dict(os.environ, CLOUDREDIRECT_CONFIG_DIR=str(configuration))

        def invoke(*arguments: str, success: bool = True) -> dict:
            result = subprocess.run(
                [sys.executable, __file__, library, "--child", *arguments],
                capture_output=True, env=environment, timeout=15,
            )
            assert (result.returncode == 0) is success, (arguments, result.returncode, result.stderr, result.stdout)
            data = json.loads(result.stdout.decode("utf-8"))
            assert data["success"] is success, (arguments, data)
            if not success:
                assert isinstance(data["error"], str) and data["error"], data
            return data

        def metadata(data: dict, provider: str = "folder", layout: str = "repository",
                     requires_steam: bool = False) -> None:
            assert data["provider"] == provider, data
            assert data["layout"] == layout, data
            assert data["requires_steam_session"] is requires_steam, data

        request_file = root / "文件操作 request.json"

        def request(operation: str = "list", path: str = "", *, payload: Path | str | None = None,
                    raw: bytes | None = None, success: bool = True) -> dict:
            fields = {"operation": operation, "path": path}
            if payload is not None:
                fields["payload_path"] = str(payload)
            request_file.write_bytes(raw if raw is not None else json.dumps(fields, ensure_ascii=False).encode("utf-8"))
            data = invoke("provider-files", "folder", str(storage), str(request_file), success=success)
            metadata(data)
            assert data["identity"] == "", data
            return data

        metadata(invoke("provider-info", "folder"))
        metadata(invoke("provider-info", "steam760"), "steam760", "files", True)
        metadata(invoke("provider-info", "unknown", success=False), "unknown", "")

        binary = bytes(range(256)) * 257 + b"\x00\xff\r\n"
        logical = "123/440/保存 空间/存档🍃.bin"
        source = root / "上传 binary 文件.bin"
        destination = root / "下载 binary 文件.bin"
        source.write_bytes(binary)
        assert request("write", logical, payload=source)["size"] == len(binary)
        assert (storage / logical).read_bytes() == binary
        assert request("check", logical)["exists"] is True
        assert request("read", logical, payload=destination)["size"] == len(binary)
        assert destination.read_bytes() == binary

        empty_logical = "123/440/empty file.bin"
        source.write_bytes(b"")
        assert request("write", empty_logical, payload=source)["size"] == 0
        assert request("read", empty_logical, payload=destination)["size"] == 0
        assert destination.read_bytes() == b""

        listing = request()
        assert listing["complete"] is True, listing
        entries = {entry["path"]: entry for entry in listing["entries"]}
        assert entries[logical]["size"] == len(binary), listing
        assert entries[empty_logical]["size"] == 0, listing
        assert all(isinstance(entry["modified_time"], int) and entry["modified_time"] > 0
                   for entry in entries.values()), listing
        prefix_listing = request("list", "123/440/")
        assert prefix_listing["complete"] is True, prefix_listing
        assert {entry["path"] for entry in prefix_listing["entries"]} == {logical, empty_logical}, prefix_listing
        assert request("list", "does not exist/")["entries"] == []

        # ASCII JSON escapes, including a surrogate pair, address the same UTF-8 file.
        escaped_check = json.dumps({"operation": "check", "path": logical}).encode("ascii")
        assert request(raw=escaped_check)["exists"] is True
        assert request("delete", logical)["accepted"] is True
        assert request("check", logical)["exists"] is False
        assert request("delete", logical)["accepted"] is True
        destination.write_bytes(b"preserve on failed read")
        request("read", logical, payload=destination, success=False)
        assert destination.read_bytes() == b"preserve on failed read"

        malformed = [
            b"", b"[]", b'{"operation":"list","path":""',
            b'{"operation":"list","path":""} trailing',
            b'// comment\n{"operation":"list","path":""}',
            b'{"operation":"list","path":"","path":"123"}',
            b'{"operation":"list","path":"",}',
            b'{"operation":"list","path":0}',
            b'{"operation":"list"}', b'{"path":""}',
            b'{"operation":"list","path":"","unknown":"x"}',
            b'{"operation":"list","path":"\\ud800"}',
            b'{"operation":"list","path":"\\udc00"}',
            b'{"operation":"list","path":"\\uZZZZ"}',
            b'{"operation":"list","path":"\\q"}',
            b'{"operation":"list","path":"\xff"}',
            b'{"operation":"list","path":"\x01"}',
            b'{"operation":"list","path":""}{}',
        ]
        for raw in malformed:
            request(raw=raw, success=False)
        for bad_path in ["../escape", "/absolute", "a/../b", "a/./b", "a//b",
                         "a\\b", "C:/escape", "a:b", "nul\0path", ".", ".."]:
            request("list", bad_path, success=False)
        for operation in ["read", "write", "delete", "check"]:
            request(operation, "", success=False)
        request("check", "123/440/", success=False)
        request("unsupported", logical, success=False)
        request("write", logical, success=False)
        request("read", logical, success=False)
        request("write", logical, payload="relative.bin", success=False)
        request("read", logical, payload="relative.bin", success=False)
        request("write", logical, payload=root / "missing.bin", success=False)
        request("list", payload=source, success=False)
        request("check", empty_logical, payload=source, success=False)

        # Enforce the limits before parsing or sending data to the provider.
        with request_file.open("wb") as output:
            output.seek(4 * 1024 * 1024)
            output.write(b" ")
        oversized = invoke("provider-files", "folder", str(storage), str(request_file), success=False)
        metadata(oversized)
        assert "byte limit" in oversized["error"], oversized
        with source.open("wb") as output:
            output.seek(64 * 1024 * 1024)
            output.write(b"x")
        oversized = request("write", logical, payload=source, success=False)
        assert "byte limit" in oversized["error"], oversized
        assert not (storage / logical).exists()
        oversized_remote = storage / "123/440/oversized.bin"
        with oversized_remote.open("wb") as output:
            output.seek(64 * 1024 * 1024)
            output.write(b"x")
        oversized = request("read", "123/440/oversized.bin", payload=destination, success=False)
        assert "byte limit" in oversized["error"], oversized
        assert destination.read_bytes() == b"preserve on failed read"
        oversized_remote.unlink()

        metadata(invoke("provider-files", "folder", "relative", str(request_file), success=False))
        metadata(invoke("provider-files", "folder", str(storage), "relative.json", success=False))
        metadata(invoke("provider-files", "folder", str(storage), str(root / "missing.json"), success=False))
        metadata(invoke("provider-files", "unknown", str(storage), str(request_file), success=False), "unknown", "")
        metadata(invoke("provider-files", "folder", success=False))
        metadata(invoke("provider-info", "folder", "extra", success=False))
        invoke("unknown-command", success=False)

        # Retain the pre-existing repository/statistics behavior and its isolated configuration.
        data = invoke("list-all-stats", "folder")
        assert data["success"] is True and len(data["apps"]) == 1, data
        app = data["apps"][0]
        assert app["account_id"] == "123" and app["app_id"] == "440", app
        assert json.loads(app["content"]) == content, app
        assert sorted(path.name for path in configuration.iterdir()) == ["config.json"]
    print("PASS: generic provider CLI handles offline binary/empty/Unicode files, listings, deletion, existence, strict requests and limits; retained statistics CLI passes.")


if __name__ == "__main__":
    main()
