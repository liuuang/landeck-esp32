"""Drive the production front panel with fake GPIO, millis and OLED/control adapters."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    suite = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "cl" if os.name == "nt" else "c++"))
    parser.add_argument("--source-root", type=Path, default=suite.parent)
    args = parser.parse_args()
    root = args.source_root.resolve()
    msvc = Path(args.cxx).stem.lower() in {"cl", "clang-cl"}
    includes = [suite / "front_panel_stubs", root / "src", root / "lib/logx",
                root / "lib/settings", root / "lib/oled_saver/src", root / "lib/setup_qr"]
    sources = [suite / "front_panel_regression_test.cpp", root / "src/front_panel.cpp",
               root / "lib/oled_saver/src/oled_life.cpp", root / "lib/setup_qr/setup_qr.cpp",
               root / "lib/setup_qr/qrcodegen.c"]
    with tempfile.TemporaryDirectory(prefix="landeck-front-panel-") as temp:
        work = Path(temp)
        executable = work / ("front_panel_test.exe" if os.name == "nt" else "front_panel_test")
        if msvc:
            flags = ["/nologo", "/std:c++17", "/EHsc", "/utf-8", f"/Fe{executable}"]
            include_flags = [f"/I{path}" for path in includes]
        else:
            flags = ["-std=c++17", "-o", str(executable)]
            include_flags = [f"-I{path}" for path in includes]
        subprocess.run([args.cxx, *flags, *include_flags, *sources], cwd=work, check=True)
        return subprocess.run([str(executable)], cwd=work).returncode


if __name__ == "__main__":
    raise SystemExit(main())
