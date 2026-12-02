"""Exercise the firmware DLNA loop with deterministic Wi-Fi and PCM stand-ins."""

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
    control = suite.parent / "lib" / "control"
    source = (control / "control.cpp").read_text(encoding="utf-8")
    radio = (control / "radio_playback.cpp").read_text(encoding="utf-8")
    # Use the production control loop, track transitions, and discovery/event formatting.
    sections = (
        ("static uint32_t s_ssdpResp", "static String xmlEscape"),
        ("void ControlPanel::queueSsdpBurst()", "// ============ 统一"),
        ("bool ControlPanel::startTrack(", "bool ControlPanel::panelToggle()"),
        ("const char* ControlPanel::panelStateLabel()", "bool ControlPanel::idleForUpdate()"),
        ("bool ControlPanel::panelPlaybackRecovering()", "// ============ 媒体控制共用入口"),
        ("void ControlPanel::resumePlayback()", "// ============ 音量 / 静音"),
        ("static String genaLastChangeBody(", "// ============ 向所有从机"),
        ("static int subIdxFromUri(", "void ControlPanel::notifyTask("),
        ("void ControlPanel::collectNotifyResults()", "void ControlPanel::handleRoot("),
        ("static String upnpTime(uint32_t sec) {", "void ControlPanel::handleSCPD()"),
        ("static String soapAction(", "// ============ ConnectionManager SOAP"),
        ("void ControlPanel::handleCM()", "// ============ GENA 事件订阅"),
        ("void ControlPanel::handleEvent()", "// ============ UPnP/SSDP"),
        ("// ============ UPnP/SSDP", "// ============================================================"),
    )
    methods = [source[source.index(start):source.index(end, source.index(start))]
               for start, end in sections]
    methods.extend((radio[radio.index("namespace {"):radio.index("void ControlPanel::attachRadio(")],
                    radio[radio.index("bool ControlPanel::panelRadioAvailable()"):
                          radio.index("bool ControlPanel::panelSelectRadio(")],
                    radio[radio.index("void ControlPanel::requestRadioPlayback()"):]))

    with tempfile.TemporaryDirectory(prefix="landeck-dlna-") as directory:
        work = Path(directory)
        (work / "dlna_methods.inc").write_text("\n".join(methods), encoding="utf-8")
        executable = work / ("dlna_reconnect.exe" if os.name == "nt" else "dlna_reconnect")
        if Path(args.cxx).stem.lower() in {"cl", "clang-cl"}:
            flags = ["/nologo", "/std:c++17", "/EHsc", "/utf-8", f"/Fe{executable}",
                     f"/I{control}", f"/I{work}"]
        else:
            flags = ["-std=c++17", "-o", str(executable), f"-I{control}", f"-I{work}"]
        subprocess.run([args.cxx, *flags, str(suite / "dlna_reconnect_fixture.cpp")], cwd=work, check=True)
        subprocess.run([str(executable)], cwd=work, check=True)


if __name__ == "__main__":
    main()
