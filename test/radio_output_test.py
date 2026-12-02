"""Run the production SourceURL and PCM output pump against a fault-injected IDF driver."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="cl" if os.name == "nt" else "c++")
    args = parser.parse_args()
    suite = Path(__file__).resolve().parent
    lib = suite.parent / "lib"
    sources = [suite / "radio_output_fixture.cpp", lib / "source/source_url.cpp",
               lib / "player/player.cpp", lib / "i2s_dac/i2s_dac.cpp",
               lib / "pcmbuf/pcmbuf.cpp", lib / "audio_level/audio_level.cpp"]
    includes = [suite / "radio_output_stubs", *(lib / name for name in
                ("source", "player", "i2s_dac", "pcmbuf", "audio_level", "logx", "settings"))]
    with tempfile.TemporaryDirectory(prefix="landeck-radio-") as directory:
        work = Path(directory)
        executable = work / ("radio_output.exe" if os.name == "nt" else "radio_output")
        if Path(args.cxx).stem.lower() in {"cl", "clang-cl"}:
            flags = ["/nologo", "/std:c++20", "/EHsc", "/utf-8", "/DLOG_LEVEL=2", f"/Fe{executable}",
                     *(f"/I{path}" for path in includes)]
        else:
            flags = ["-std=c++20", "-DLOG_LEVEL=2", "-o", str(executable), *(f"-I{path}" for path in includes)]
        subprocess.run([args.cxx, *flags, *map(str, sources)], cwd=work, check=True)
        subprocess.run([str(executable)], cwd=work, check=True)


if __name__ == "__main__":
    main()
