"""Exercise the DLL's retained CLI export with isolated UTF-8 folder storage."""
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
        arguments = [b"host", b"--cli", b"list-all-stats", b"folder"]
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
        result = subprocess.run([sys.executable, __file__, library, "--child"], capture_output=True, env=environment, timeout=15)
        assert result.returncode == 0, (result.returncode, result.stderr, result.stdout)
        data = json.loads(result.stdout.decode("utf-8"))
        assert data["success"] is True and len(data["apps"]) == 1, data
        app = data["apps"][0]
        assert app["account_id"] == "123" and app["app_id"] == "440", app
        assert json.loads(app["content"]) == content, app
        assert sorted(path.name for path in configuration.iterdir()) == ["config.json"]
    print("PASS: retained DLL CLI export reads folder statistics from isolated config/sync paths with Unicode and spaces.")


if __name__ == "__main__":
    main()
