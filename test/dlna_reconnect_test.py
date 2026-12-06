"""Exercise the firmware DLNA loop with deterministic Wi-Fi and PCM stand-ins."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import xml.etree.ElementTree as ET


def check_descriptions(executable):
    device_ns = {"upnp": "urn:schemas-upnp-org:device-1-0"}
    service_ns = {"upnp": "urn:schemas-upnp-org:service-1-0"}

    def description(path):
        return ET.fromstring(subprocess.check_output([str(executable), path]))

    device = description("/desc.xml").find("upnp:device", device_ns)
    assert device.findtext("upnp:friendlyName", namespaces=device_ns) == 'LanDeck <客厅> & "音响"'
    services = device.findall("upnp:serviceList/upnp:service", device_ns)
    expected_order = ("serviceType", "serviceId", "SCPDURL", "controlURL", "eventSubURL")
    assert len(services) == 3
    for service in services:
        assert [child.tag for child in service] == [f"{{{device_ns['upnp']}}}{name}" for name in expected_order]

    avt = description("/AVTransport/scpd.xml")
    settings = avt.find("upnp:actionList/upnp:action[upnp:name='GetTransportSettings']", service_ns)
    assert settings is not None, "missing required GetTransportSettings action"
    arguments = settings.findall("upnp:argumentList/upnp:argument", service_ns)
    assert [tuple(child.text for child in argument) for argument in arguments] == [
        ("InstanceID", "in", "A_ARG_TYPE_InstanceID"),
        ("PlayMode", "out", "CurrentPlayMode"),
        ("RecQualityMode", "out", "CurrentRecordQualityMode"),
    ]
    record_mode = avt.find("upnp:serviceStateTable/upnp:stateVariable[upnp:name='CurrentRecordQualityMode']", service_ns)
    assert record_mode.findtext("upnp:allowedValueList/upnp:allowedValue", namespaces=service_ns) == "NOT_IMPLEMENTED"

    rendering = description("/RenderingControl/scpd.xml")
    channel = rendering.find("upnp:serviceStateTable/upnp:stateVariable[upnp:name='A_ARG_TYPE_Channel']", service_ns)
    assert channel.findtext("upnp:allowedValueList/upnp:allowedValue", namespaces=service_ns) == "Master"
    channel_args = rendering.findall(".//upnp:argument[upnp:name='Channel']", service_ns)
    assert len(channel_args) == 4
    for argument in channel_args:
        assert argument.findtext("upnp:relatedStateVariable", namespaces=service_ns) == "A_ARG_TYPE_Channel"
    print("PASS: UPnP device and service description compatibility")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="cl" if os.name == "nt" else "c++")
    parser.add_argument("--firmware-root", type=Path, help="Extract production methods from a baseline tree")
    parser.add_argument("--scenario", action="append", help="Run a named fixture scenario (repeatable)")
    args = parser.parse_args()
    suite = Path(__file__).resolve().parent
    control = (args.firmware_root or suite.parent).resolve() / "lib" / "control"
    source = (control / "control.cpp").read_text(encoding="utf-8")
    radio = (control / "radio_playback.cpp").read_text(encoding="utf-8")
    direct = (control / "direct_stream.cpp").read_text(encoding="utf-8")
    playlist = (control / "music_playlist.cpp").read_text(encoding="utf-8")
    # Use the production control loop, track transitions, and discovery/event formatting.
    sections = (
        ("static uint32_t s_ssdpResp", "static String xmlEscape"),
        ("const char g_descTmpl[]", "void ControlPanel::attachDeviceRole("),
        ("void ControlPanel::queueSsdpBurst()", "// ============ 统一"),
        ("bool ControlPanel::startTrack(", "bool ControlPanel::panelToggle()"),
        ("bool ControlPanel::panelNext()", "const char* ControlPanel::panelStateLabel()"),
        ("const char* ControlPanel::panelStateLabel()", "bool ControlPanel::idleForUpdate()"),
        ("bool ControlPanel::panelPlaybackRecovering()", "// ============ 媒体控制共用入口"),
        ("void ControlPanel::resumePlayback()", "// ============ 音量 / 静音"),
        ("static String genaLastChangeBody(", "// ============ 向所有从机"),
        ("static int subIdxFromUri(", "void ControlPanel::notifyTask("),
        ("void ControlPanel::collectNotifyResults()", "void ControlPanel::handleRoot("),
        ("void ControlPanel::handleDesc()", "static String soapAction("),
        ("static String soapAction(", "// ============ ConnectionManager SOAP"),
        ("void ControlPanel::handleCM()", "// ============ GENA 事件订阅"),
        ("void ControlPanel::handleEvent()", "// ============ UPnP/SSDP"),
        ("// ============ UPnP/SSDP", "// ============================================================"),
    )
    methods = [source[source.index(start):source.index(end, source.index(start))]
               for start, end in sections]
    methods.extend((radio[radio.index("namespace {"):radio.index("void ControlPanel::attachRadio(")],
                    radio[radio.index("bool ControlPanel::panelRadioAvailable()"):
                          radio.index("RadioCatalog::Result ControlPanel::removeRadioStations(")],
                    radio[radio.index("bool ControlPanel::stepRadioStation("):]))
    if "void ControlPanel::tickLiveRadioCast(" in direct:
        methods.extend((direct[direct.index("namespace {"):direct.index("bool ControlPanel::beginDirectUrl(")],
                        direct[direct.index("RadioCatalog::Result ControlPanel::storePlayingStation("):
                               direct.index("bool ControlPanel::saveDirectStation(")],
                        direct[direct.index("void ControlPanel::tickLiveRadioCast("):]))

    with tempfile.TemporaryDirectory(prefix="landeck-dlna-") as directory:
        work = Path(directory)
        (work / "dlna_methods.inc").write_text("\n".join(methods), encoding="utf-8")
        # Keep URI resolution and parsing real while replacing playlist HTTP and task scheduling.
        parse_methods = (playlist[playlist.index("namespace {"):playlist.index("constexpr uint32_t FetchTimeoutMs")]
                         + "}  // namespace\n"
                         + playlist[playlist.index("bool isM3uUri("):playlist.index("Result fetch(")])
        (work / "music_playlist_parse.inc").write_text(parse_methods, encoding="utf-8")
        executable = work / ("dlna_reconnect.exe" if os.name == "nt" else "dlna_reconnect")
        if Path(args.cxx).stem.lower() in {"cl", "clang-cl"}:
            flags = ["/nologo", "/std:c++17", "/EHsc", "/utf-8", f"/Fe{executable}",
                     f"/I{control}", f"/I{work}"]
        else:
            flags = ["-std=c++17", "-o", str(executable), f"-I{control}", f"-I{work}"]
        subprocess.run([args.cxx, *flags, str(suite / "dlna_reconnect_fixture.cpp")], cwd=work, check=True)
        if args.scenario:
            failures = []
            for scenario in args.scenario:
                result = subprocess.run([str(executable), scenario], cwd=work, check=False)
                print(f"{'PASS' if result.returncode == 0 else 'FAIL'}: {scenario}", flush=True)
                if result.returncode:
                    failures.append(scenario)
            if failures:
                raise SystemExit(1)
        else:
            subprocess.run([str(executable)], cwd=work, check=True)
            check_descriptions(executable)


if __name__ == "__main__":
    main()
