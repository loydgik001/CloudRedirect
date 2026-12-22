"""Exercise legacy DLL CLI errors and migration output with an isolated Steam fixture."""
from __future__ import annotations

import argparse
import ctypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main() -> None:
    if len(sys.argv) > 2 and sys.argv[2] == "--child":
        library = ctypes.CDLL(sys.argv[1])
        entry = library.CloudRedirect_CliMain
        entry.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)]
        entry.restype = ctypes.c_int
        arguments = [b"host", b"--cli", *(value.encode("utf-8") for value in sys.argv[3:])]
        raise SystemExit(entry(len(arguments), (ctypes.c_char_p * len(arguments))(*arguments)))

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plugin", type=Path)
    parser.add_argument("fixture", type=Path)
    options = parser.parse_args()
    plugin, fixture = (path.resolve(strict=True) for path in (options.plugin, options.fixture))
    with tempfile.TemporaryDirectory(prefix="CR760 CLI failures 中文 ") as temporary:
        root = Path(temporary)
        steam, remote, cache, uploads = (root / name for name in ("Steam", "remote", "cache", "uploads"))
        for directory in (steam, remote, cache, uploads):
            directory.mkdir()
        shutil.copy2(fixture, steam / "steamclient64.dll")
        (steam / "account.txt").write_text("123", encoding="utf-8")
        (steam / "storage/123").mkdir(parents=True)
        (steam / "config.json").write_text(json.dumps({
            "provider": "steam760", "steam_path": str(steam),
        }), encoding="utf-8")
        saved = remote / "cr/123/12/save.sav"
        saved.parent.mkdir(parents=True)
        saved.write_bytes(b"retain on unsuccessful listing")
        environment = dict(
            os.environ, CLOUDREDIRECT_CONFIG_DIR=str(steam),
            FL_CLOUD760_STORAGE_ROOT=str(remote), FL_CLOUD760_UPLOAD_ROOT=str(uploads),
            FL_CLOUD760_CACHE_ROOT=str(cache), FL_CLOUD760_CONTROL_ROOT=str(steam),
        )

        def invoke(command: str, *arguments: str, success: bool) -> dict:
            child = subprocess.run(
                [sys.executable, __file__, str(plugin), "--child", command, "steam760", *arguments],
                capture_output=True, env=environment, timeout=15,
            )
            text = child.stdout.decode("utf-8")
            # Parse the final JSON first so the regression identifies false
            # success even if the old CLI also leaked Steam diagnostics.
            response = json.loads(text.strip().splitlines()[-1])
            assert response.get("success") is success and (child.returncode == 0) is success, (
                command, arguments, child.returncode, response,
            )
            assert json.loads(text) == response, (command, "stdout must contain only its JSON reply", text)
            if not success:
                assert isinstance(response.get("error"), str) and response["error"], response
            return response

        def invoke_migration(source: str = "steam760", destination: str = "steam760",
                             *, success: bool) -> list[dict]:
            child = subprocess.run(
                [sys.executable, __file__, str(plugin), "--child", "migrate", source, destination],
                capture_output=True, env=environment, timeout=15,
            )
            text = child.stdout.decode("utf-8")
            lines = text.splitlines()
            assert lines, ("migration must stream JSON records on stdout", child.returncode, child.stderr)
            records = [json.loads(line) for line in lines]
            assert all(isinstance(record, dict) for record in records), records
            assert (child.returncode == 0) is success, (child.returncode, records)
            assert "Steam fixture diagnostics are not the JSON result channel" in \
                child.stderr.decode("utf-8", errors="replace"), child.stderr
            return records

        commands = (
            ("delete-remote-app", "123", "12"),
            ("list-remote-apps", "123"),
            ("list-remote-app-ids", "123"),
            ("scan-all",),
            ("sync-all-remote-apps", "123", str(root / "sync-data")),
        )
        for control, value in (("fail_method.txt", "Cloud.GetAppFileChangelist#1"),
                               ("account.txt", "124"), ("disabled.txt", "1")):
            (steam / control).write_text(value, encoding="utf-8")
            for command, *arguments in commands:
                response = invoke(command, *arguments, success=False)
                if command == "sync-all-remote-apps":
                    assert response["inventory_complete"] is False and \
                        "complete account inventory" in response["error"], response
                elif control == "fail_method.txt":
                    assert "cloud_request_eresult_2" in response["error"], response
                elif control == "disabled.txt":
                    assert "cloud_disabled" in response["error"], response
                else:
                    assert "account" in response["error"], response
                assert saved.read_bytes() == b"retain on unsuccessful listing"
            if control == "account.txt":
                (steam / control).write_text("123", encoding="utf-8")
            else:
                (steam / control).unlink()

        deleted = invoke("delete-remote-app", "123", "999", success=True)
        assert deleted["deleted"] == 0 and deleted["failed"] == 0, deleted
        apps = invoke("list-remote-apps", "123", success=True)
        assert apps["apps"] == [{"app_id": "12", "file_count": 1, "total_size": saved.stat().st_size}], apps
        assert invoke("list-remote-app-ids", "123", success=True)["app_ids"] == ["12"]
        assert invoke("scan-all", success=True)["apps"] == [{"account_id": "123", "app_id": "12"}]
        local_saved = steam / "tokens_folder.json/123/12/save.sav"
        local_saved.parent.mkdir(parents=True)
        local_saved.write_bytes(saved.read_bytes())
        for source in ("steam760", "folder"):
            migration = invoke_migration(source, success=True)
            assert {"status", "start", "complete"} <= {record.get("type") for record in migration}, migration
            assert [record for record in migration if record.get("type") == "start"] == [
                {"type": "start", "total": 1},
            ], migration
            assert [record for record in migration if record.get("type") == "complete"] == [
                {"type": "complete", "migrated": 0, "skipped": 1, "failed": 0, "total_bytes": 0},
            ], migration
            assert any(record.get("type") == "skip" and record.get("file") == "123/12/save.sav"
                       for record in migration), migration
            assert saved.read_bytes() == local_saved.read_bytes() == b"retain on unsuccessful listing"
        (steam / "fail_method.txt").write_text("Cloud.GetAppFileChangelist#1", encoding="utf-8")
        try:
            failed_migration = invoke_migration(success=False)
            assert any(record.get("type") == "error" and record.get("message")
                       for record in failed_migration), failed_migration
            assert not any(record.get("type") == "complete" for record in failed_migration), failed_migration
            assert saved.read_bytes() == b"retain on unsuccessful listing"
        finally:
            (steam / "fail_method.txt").unlink()
        saved.unlink()
        assert invoke("list-remote-apps", "123", success=True)["apps"] == []
        assert invoke("list-remote-app-ids", "123", success=True)["app_ids"] == []
        assert invoke("scan-all", success=True)["apps"] == []
        assert invoke("provider-quota", "relative.json", success=False)["error"] == \
            "init_path must be an absolute local path"
        missing = invoke("provider-quota", str(root / "missing.json"), success=False)
        assert "read" in missing["error"].lower() or "file" in missing["error"].lower(), missing
        invalid_config = root / "invalid-provider.json"
        invalid_config.write_text("{", encoding="utf-8")
        invalid = invoke("provider-quota", str(invalid_config), success=False)
        assert ("initialize" in invalid["error"].lower() or
                "quota" in invalid["error"].lower()), invalid
        synced = invoke("sync-all-remote-apps", "123", str(root / "sync-data"), success=True)
        assert synced["inventory_complete"] is True and synced["count"] == 0 and \
            synced["synced_apps"] == [], synced
        assert not any(cache.rglob("*")), "CLI accessed the local Steam cache"
    print("PASS: legacy Steam760 CLI failures remain errors; migration keeps JSONL separate from diagnostics")


if __name__ == "__main__":
    main()
