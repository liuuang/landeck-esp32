"""Build and run LanDeck's native playback, GENA and OTA regressions."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "cl" if os.name == "nt" else "c++"))
    args = parser.parse_args()
    suite = Path(__file__).resolve().parent
    msvc = Path(args.cxx).stem.lower() in {"cl", "clang-cl"}
    with tempfile.TemporaryDirectory(prefix="landeck-regressions-") as temp:
        work = Path(temp)
        for name in ("pcm_packet_test", "playback_regression_test", "gena_subscription_test"):
            source = suite / f"{name}.cpp"
            executable = work / (f"{name}.exe" if os.name == "nt" else name)
            if msvc:
                flags = ["/nologo", "/std:c++17", "/EHsc", "/utf-8", f"/Fe{executable}"]
            else:
                flags = ["-std=c++17", "-o", str(executable)]
            subprocess.run([args.cxx, *flags, str(source)], cwd=work, check=True)
            subprocess.run([str(executable)], cwd=work, check=True)

    for filename, flag in (("wav_http_regression_test.py", "--compiler"),
                           ("dlna_reconnect_test.py", "--cxx"),
                           ("radio_output_test.py", "--cxx"),
                           ("front_panel_regression_test.py", "--cxx"),
                           ("ota_role_migration_test.py", "--cxx")):
        subprocess.run([sys.executable, str(suite / filename), flag, args.cxx], check=True)


if __name__ == "__main__":
    main()
