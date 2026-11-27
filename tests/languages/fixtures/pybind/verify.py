import json
import shutil
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Any


def verify(extension: Path, runtime: Path, native_reader: Path, scratch: Path) -> None:
    with TemporaryDirectory(prefix="pybind-fixture-", dir=scratch) as directory:
        root: Path = Path(directory)
        shutil.copyfile(extension, root / extension.name)
        shutil.copyfile(Path(__file__).with_name("caller.py"), root / "caller.py")
        report: Path = root / "runtime.json"
        subprocess.run(
            [
                sys.executable,
                "-I",
                str(runtime),
                "fug_bindings_fixture",
                "--native-host",
                str(native_reader),
                "--trace-import",
                "caller",
                "--output",
                str(report),
            ],
            cwd=root,
            check=True,
        )
        records: dict[str, Any] = json.loads(report.read_text(encoding="utf-8"))
        symbols: dict[str, dict[str, Any]] = {
            symbol["name"]: symbol for symbol in records["symbols"]
        }
        assert "value" in symbols["Counter"]["surface"]["members"]
        assert symbols["adjust"]["wrapper"] == "pybind11"
        targets: set[int] = {
            target["offset"] for target in symbols["adjust"]["native_targets"]
        }
        assert len(targets) == 2
        calls: list[dict[str, Any]] = [
            call for call in records["calls"] if call["member"] == "adjust"
        ]
        assert len(calls) == 2 and {call["path"] for call in calls} == {"caller.py"}
        assert {call["native_targets"][0]["native"]["offset"] for call in calls} == targets


if __name__ == "__main__":
    verify(*(Path(argument) for argument in sys.argv[1:]))
