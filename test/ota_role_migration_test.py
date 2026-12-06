"""Exercise production Settings, OTA staging and install gates, and release HTTP limits."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


PROJECT = Path(__file__).resolve().parent.parent
FIXTURE = PROJECT / "test" / "ota_role_migration"
OTA_SOURCE = PROJECT / "src" / "firmware_update.cpp"


def build_fixture(compiler, work, fixture, default_role):
    settings = PROJECT / "lib" / "settings"
    exe = work / f"{fixture}-{default_role}{'.exe' if os.name == 'nt' else ''}"
    sources = [str(settings / "settings.cpp"), str(FIXTURE / f"{fixture}.cpp")]
    includes = (FIXTURE, work, settings, PROJECT / "lib" / "logx", PROJECT / "src")
    if Path(compiler).stem.lower() in {"cl", "clang-cl"}:
        flags = ["/nologo", "/std:c++17", "/EHsc", "/utf-8", "/D_CRT_SECURE_NO_WARNINGS",
                 f"/DLANDECK_DEFAULT_ROLE={default_role}", f"/Fe{exe}",
                 *(f"/I{path}" for path in includes)]
    else:
        flags = ["-std=c++17", f"-DLANDECK_DEFAULT_ROLE={default_role}", "-o", str(exe),
                 *(f"-I{path}" for path in includes)]
    subprocess.run([compiler, *flags, *sources], cwd=work, check=True)
    return exe


def check_roles(work, images):
    def boot(build_default, device, action, expected_role, *args):
        device.mkdir(exist_ok=True)
        subprocess.run([str(images[build_default]), action, str(expected_role), *map(str, args)],
                       cwd=device, check=True)

    for legacy_role in (1, 2):
        device = work / f"default-{legacy_role}"
        boot(legacy_role, device, "read", legacy_role)
        assert not (device / "role").exists()
        # The missing-role precondition of a legacy update never writes NVS.
        boot(0, device, "read", 0)
        boot(legacy_role, device, "read", legacy_role)
        boot(legacy_role, device, "reject-prepare", legacy_role)
        assert not (device / "role").exists()

        # The USB bridge still runs with its matching default and saves it on
        # install preparation. Both the target and the rollback image inherit it.
        boot(legacy_role, device, "prepare", legacy_role)
        assert (device / "role").read_bytes() == bytes([legacy_role])
        boot(0, device, "read", legacy_role)
        boot(legacy_role, device, "read", legacy_role)

        selected = work / f"selected-{legacy_role}"
        boot(0, selected, "select", 0, legacy_role)
        boot(3 - legacy_role, selected, "read", legacy_role)
        boot(0, selected, "read", legacy_role)
        boot(0, selected, "reject-prepare", legacy_role)
        assert (selected / "role").read_bytes() == bytes([legacy_role])

    boot(0, work / "cast-delay", "cast-delay", 0)


def check_install_gate(compiler, work):
    # Compile the actual manifest parsing, upload staging and scheduling without
    # the ESP TLS client, flash I/O or cryptographic library.
    source = OTA_SOURCE.read_text(encoding="utf-8")
    gate = source[source.index("bool FirmwareUpdate::installAllowed()"):
                  source.index("void FirmwareUpdate::workerEntry(")]
    due = source[source.index("bool due("):source.index("bool parseVersion(")]
    versions = source[source.index("bool parseVersion("):source.index("String httpsOrigin(")]
    manifest = source[source.index("bool readField("):source.index("bool usableSlot(")]
    status = source[source.index("void FirmwareUpdate::publish("):
                    source.index("bool FirmwareUpdate::setEnabled(")]
    immediate = source[source.index("bool FirmwareUpdate::requestInstallNow("):
                       source.index("bool FirmwareUpdate::localUploadAvailable(")]
    upload = source[source.index("bool FirmwareUpdate::localUploadAvailable()"):
                    source.index("void FirmwareUpdate::begin(")]
    install = source[source.index("void FirmwareUpdate::installRelease() {"):]
    constants = re.findall(r"^constexpr (?:uint32_t|time_t) \w+ = [^;]+;", source, re.M)
    methods = [*constants, due, versions, manifest, status, immediate, upload, gate, install]
    (work / "install_gate_methods.inc").write_text("\n".join(methods), encoding="utf-8")
    (work / "esp_ota_ops.h").touch()
    (work / "esp_timer.h").write_text("using esp_timer_handle_t = void*;\n", encoding="ascii")
    for default_role in (1, 2):
        exe = build_fixture(compiler, work, "install_gate_fixture", default_role)
        device = work / f"gate-nvs-{default_role}"
        device.mkdir()
        subprocess.run([str(exe)], cwd=device, check=True)


def check_release_http_buffers():
    source = OTA_SOURCE.read_text(encoding="utf-8")

    def constant(name):
        match = re.search(rf"\b{re.escape(name)}\s*=\s*(\d+)\s*;", source)
        assert match, f"Missing numeric OTA constant {name}"
        return int(match.group(1))

    def buffer_size(field):
        match = re.search(rf"\bconfig\.{field}\s*=\s*(\w+)\s*;", source)
        assert match, f"OTA must override the ESP-IDF default for {field}"
        value = match.group(1)
        return int(value) if value.isdecimal() else constant(value)

    # GitHub's signed redirect Location began 256 bytes into the response and
    # exceeded the ESP-IDF 4.4 default of 512 bytes. Exercise the full URL cap.
    origin = "https://release-assets.githubusercontent.com"
    target = "/github-production-release-asset/asset?sig="
    target += "x" * (constant("kMaxReleaseUrlLength") - len(origin + target))
    assert buffer_size("buffer_size") >= 256 + len(f"Location: {origin}{target}\r\n")
    assert buffer_size("buffer_size_tx") > len(f"GET {target} HTTP/1.1\r\n")
    print("PASS: HTTP receive and transmit buffers fit signed release redirects", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="cl" if os.name == "nt" else "c++")
    args = parser.parse_args()
    check_release_http_buffers()
    with tempfile.TemporaryDirectory(prefix="landeck-role-") as temp:
        work = Path(temp)
        images = {role: build_fixture(args.cxx, work, "role_fixture", role) for role in (0, 1, 2)}
        check_roles(work, images)
        print("PASS: missing and saved roles, upgrade and rollback reads, role-write failure", flush=True)
        print("PASS: cast-to-radio delay defaults, saved values, failed writes, range and reset", flush=True)
        check_install_gate(args.cxx, work)


if __name__ == "__main__":
    main()
