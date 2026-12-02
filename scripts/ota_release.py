"""Prepare a public LanDeck build and sign app-only GitHub release assets."""

import argparse
import ast
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import tempfile

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec


TARGET = "esp32s3-n16r8-mono"
LAYOUT = "dual-ota-3mb-v1"
SLOT_SIZE = 0x300000
PRIVATE_WIFI_HEADERS = (Path("src/config.h"), Path("src/wifi_config.h"))
WIFI_MACRO = re.compile(r"\bWIFI_(?:SSID|PWD)\b")
WIFI_LITERAL = re.compile(r'^[ \t]*#[ \t]*define[ \t]+WIFI_(?:SSID|PWD)[ \t]+("(?:[^"\\\r\n]|\\.)*")', re.M)


def check_public_source(root):
    if not (root / "platformio.ini").is_file() or not (root / "src").is_dir():
        raise ValueError("Expected the PlatformIO project root")
    if any((root / path).exists() for path in PRIVATE_WIFI_HEADERS):
        raise ValueError("Public builds require a clean project without private Wi-Fi headers")
    sources = [root / "platformio.ini"]
    for directory in ("src", "lib/source"):
        sources.extend(path for path in (root / directory).rglob("*") if path.suffix in {".c", ".cpp", ".h", ".hpp"})
    for path in sources:
        if WIFI_MACRO.search(path.read_text(encoding="utf-8-sig")):
            raise ValueError(f"Compile-time Wi-Fi credentials found in {path.relative_to(root)}")


def check_local_wifi(image, root):
    for relative in PRIVATE_WIFI_HEADERS:
        path = root / relative
        if not path.is_file():
            continue
        contents = path.read_text(encoding="utf-8-sig")
        for match in WIFI_LITERAL.finditer(contents):
            try:
                value = ast.literal_eval(match[1]).encode("utf-8")
            except (SyntaxError, ValueError, UnicodeError) as error:
                raise ValueError("Could not audit a local Wi-Fi literal") from error
            if value and value + b"\0" in image:
                raise ValueError("A local Wi-Fi credential is present in the firmware image")


def release_config(tag, repository):
    match = re.fullmatch(r"v((?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*))", tag)
    if not match:
        raise ValueError("Expected a stable release tag vX.Y.Z without leading zeroes")
    version = match[1]
    if len(version) >= 32 or any(int(part) > 0xFFFFFFFF for part in version.split(".")):
        raise ValueError("Version exceeds the device version range")
    if not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+", repository):
        raise ValueError("Expected the GitHub repository in owner/name format")
    public_pem = os.environ.get("DLNA_OTA_PUBLIC_KEY_PEM", "").encode("ascii")
    if not public_pem:
        raise ValueError("Missing DLNA_OTA_PUBLIC_KEY_PEM")
    public_key = serialization.load_pem_public_key(public_pem)
    if not isinstance(public_key, ec.EllipticCurvePublicKey) or not isinstance(public_key.curve, ec.SECP256R1):
        raise ValueError("Expected an ECDSA P-256 public key")
    pem = public_key.public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
    return {
        "DLNA_FW_VERSION": version,
        "DLNA_OTA_BASE_URL": f"https://github.com/{repository}/releases/latest/download",
        "DLNA_OTA_PUBLIC_KEY_PEM": pem.decode("ascii"),
    }, public_key


def check_partitions(table):
    # Validate the actual generated table before claiming this OTA layout in the manifest.
    slots = {}
    for offset in range(0, len(table) - 31, 32):
        magic, kind, subtype, address, size = struct.unpack_from("<HBBII", table, offset)
        if magic != 0x50AA:
            break
        if kind == 0:
            if subtype in slots:
                raise ValueError("Duplicate application partition")
            slots[subtype] = (address, size)
    if slots != {0x10: (0x10000, SLOT_SIZE), 0x11: (0x310000, SLOT_SIZE)}:
        raise ValueError(f"The application partitions do not match {LAYOUT}")


def check_app(image, config):
    if not 256 <= len(image) <= SLOT_SIZE:
        raise ValueError("Application size outside the 3 MiB OTA slot")
    if image[0] != 0xE9 or image[12:14] != b"\x09\x00" or image[32:36] != b"\x32\x54\xcd\xab":
        raise ValueError("Expected an ESP32-S3 application image with an app descriptor")
    if image[23] != 1 or hashlib.sha256(image[:-32]).digest() != image[-32:]:
        raise ValueError("Invalid or missing PlatformIO application image digest")
    for macro, value in config.items():
        if value.encode("ascii") + b"\0" not in image:
            raise ValueError(f"The built application does not contain the configured {macro}")


def write_package(image, config, public_key, output):
    private_pem = os.environ.get("DLNA_OTA_SIGNING_KEY_PEM", "").encode("ascii")
    if not private_pem:
        raise ValueError("Missing DLNA_OTA_SIGNING_KEY_PEM")
    private_key = serialization.load_pem_private_key(private_pem, password=None)
    if not isinstance(private_key, ec.EllipticCurvePrivateKey) or private_key.public_key() != public_key:
        raise ValueError("Signing key does not match the public key in the firmware")
    manifest = (
        f"DLNA-OTA/1\nversion={config['DLNA_FW_VERSION']}\ntarget={TARGET}\n"
        f"layout={LAYOUT}\nsize={len(image)}\nsha256={hashlib.sha256(image).hexdigest()}\n"
    ).encode("ascii")
    algorithm = ec.ECDSA(hashes.SHA256())
    signature = private_key.sign(manifest, algorithm)
    public_key.verify(signature, manifest, algorithm)
    if output.exists():
        raise ValueError(f"Choose a new output directory: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
        package = Path(temporary) / "release"
        package.mkdir()
        (package / "firmware.bin").write_bytes(image)
        (package / "manifest.txt").write_bytes(manifest)
        (package / "manifest.sig").write_bytes(signature)
        package.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", help="Stable Git tag, e.g. v1.2.3")
    parser.add_argument("--repository", help="GitHub owner/name")
    commands = parser.add_subparsers(dest="command", required=True)
    verify = commands.add_parser("verify-source", help="Check the clean public build source")
    verify.add_argument("project", type=Path)
    configure = commands.add_parser("configure", help="Write a public C header for the mono build")
    configure.add_argument("header", type=Path)
    pack = commands.add_parser("pack", help="Validate the built mono files and sign the release")
    pack.add_argument("build_directory", type=Path, help="Directory containing firmware.bin and partitions.bin")
    pack.add_argument("output", type=Path, help="New directory for the three release assets")
    args = parser.parse_args()
    try:
        if args.command == "verify-source":
            check_public_source(args.project)
            return
        if not args.tag or not args.repository:
            parser.error("--tag and --repository are required for configure and pack")
        config, public_key = release_config(args.tag, args.repository)
        if args.command == "configure":
            with args.header.open("x", encoding="ascii", newline="\n") as header:
                header.write("#pragma once\n")
                for macro, value in config.items():
                    header.write(f"#define {macro} {json.dumps(value)}\n")
        else:
            check_partitions((args.build_directory / "partitions.bin").read_bytes())
            image = (args.build_directory / "firmware.bin").read_bytes()
            check_app(image, config)
            check_local_wifi(image, Path(__file__).resolve().parent.parent)
            write_package(image, config, public_key, args.output)
    except (OSError, TypeError, ValueError) as error:
        parser.exit(1, f"Release preparation failed: {error}\n")


if __name__ == "__main__":
    main()
