"""Exercise production Settings and the OTA install gate on the host."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


PROJECT = Path(__file__).resolve().parent.parent
FIXTURE = PROJECT / "test" / "ota_role_migration"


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
    # Compile the actual scheduling methods without the ESP HTTP client, timer
    # and flash I/O. If their signatures or placement change, refresh the slice.
    source = (PROJECT / "src" / "firmware_update.cpp").read_text(encoding="utf-8")
    gate = source[source.index("bool FirmwareUpdate::installAllowed()"):
                  source.index("void FirmwareUpdate::workerEntry(")]
    due = source[source.index("bool due("):source.index("bool parseVersion(")]
    constants = re.findall(r"^constexpr (?:uint32_t|time_t) \w+ = [^;]+;", source, re.M)
    (work / "install_gate_methods.inc").write_text("\n".join([*constants, due, gate]), encoding="utf-8")
    (work / "esp_ota_ops.h").touch()
    (work / "esp_timer.h").write_text("using esp_timer_handle_t = void*;\n", encoding="ascii")
    for default_role in (1, 2):
        exe = build_fixture(compiler, work, "install_gate_fixture", default_role)
        device = work / f"gate-nvs-{default_role}"
        device.mkdir()
        subprocess.run([str(exe)], cwd=device, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="cl" if os.name == "nt" else "c++")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="landeck-role-") as temp:
        work = Path(temp)
        images = {role: build_fixture(args.cxx, work, "role_fixture", role) for role in (0, 1, 2)}
        check_roles(work, images)
        print("PASS: missing and saved roles, upgrade and rollback reads, role-write failure", flush=True)
        print("PASS: cast-to-radio delay defaults, saved values, failed writes, range and reset", flush=True)
        check_install_gate(args.cxx, work)


if __name__ == "__main__":
    main()
