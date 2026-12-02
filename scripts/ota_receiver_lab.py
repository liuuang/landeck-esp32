"""Build signed Receiver migration fixtures in a private temporary directory."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import subprocess
import tempfile

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

import ota_release


PROJECT = Path(__file__).resolve().parent.parent
PEM = serialization.Encoding.PEM
PORT = 18443
BRIDGE_VERSION = "90.0.0"
TARGET_VERSIONS = ("90.1.0", "90.2.0")


def private_pem(key):
    return key.private_bytes(PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())


def certificate(host, issuer, key):
    now = datetime.now(timezone.utc)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, host)])
    return (x509.CertificateBuilder().subject_name(name).issuer_name(issuer or name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - timedelta(days=1)).not_valid_after(now + timedelta(days=7)))


def setup_tls(lab, address):
    ca_key = ec.generate_private_key(ec.SECP256R1())
    ca = (certificate("LanDeck temporary OTA test CA", None, ca_key)
          .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
          .sign(ca_key, hashes.SHA256()))
    server_key = ec.generate_private_key(ec.SECP256R1())
    address_text = str(address)
    # Include the numeric DNS form for ESP32 clients that match DNS SANs only.
    san = x509.SubjectAlternativeName([x509.IPAddress(address), x509.DNSName(address_text)])
    server = (certificate(address_text, ca.subject, server_key)
              .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
              .add_extension(san, critical=False)
              .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
              .sign(ca_key, hashes.SHA256()))
    ca_pem = ca.public_bytes(PEM)
    (lab / "tls-ca.pem").write_bytes(ca_pem)
    (lab / "tls-server.pem").write_bytes(server.public_bytes(PEM))
    (lab / "tls-server-key.pem").write_bytes(private_pem(server_key))
    return ca_pem.decode("ascii")


def build_release(lab, version, board_env, config_values, signer, pio, jobs):
    work = lab / version
    work.mkdir()
    config = {"DLNA_FW_VERSION": version, **config_values}
    header = work / "release-config.h"
    header.write_text("#pragma once\n" + "".join(
        f"#define {macro} {json.dumps(value)}\n" for macro, value in config.items()), encoding="ascii")

    env = os.environ.copy()
    env.pop("DLNA_OTA_SIGNING_KEY_PEM", None)
    build_root = work / "build"
    env["PLATFORMIO_BUILD_DIR"] = build_root.as_posix()
    env["PLATFORMIO_BUILD_SRC_FLAGS"] = f'-include "{header.as_posix()}"'
    log = work / "build.log"
    with log.open("w", encoding="utf-8") as output:
        subprocess.run([pio, "run", "-e", board_env, "-j", str(jobs)], cwd=PROJECT, env=env,
                       stdout=output, stderr=subprocess.STDOUT, check=True)

    build = build_root / board_env
    ota_release.check_partitions((build / "partitions.bin").read_bytes())
    image = (build / "firmware.bin").read_bytes()
    ota_release.check_app(image, config)
    ota_release.check_local_wifi(image, PROJECT)
    ota_release.write_package(image, config, signer, work / "release")
    print(f"Verified {board_env} {version}: {work / 'release'}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address", type=IPv4Address, help="Build computer's LAN address")
    parser.add_argument("--pio", default="pio", help="PlatformIO executable or full path")
    parser.add_argument("--jobs", type=int, default=4, help="Compiler jobs per environment")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    try:
        ota_release.check_public_source(PROJECT)
        lab = Path(tempfile.mkdtemp(prefix="landeck-receiver-ota-"))
        print(f"Receiver OTA lab: {lab}", flush=True)
        key = ec.generate_private_key(ec.SECP256R1())
        public = key.public_key()
        public_pem = public.public_bytes(PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
        (lab / "ota-public.pem").write_bytes(public_pem)
        config = {"DLNA_OTA_BASE_URL": f"https://{args.address}:{PORT}",
                  "DLNA_OTA_PUBLIC_KEY_PEM": public_pem.decode("ascii"),
                  "DLNA_OTA_TLS_CA_PEM": setup_tls(lab, args.address)}
        os.environ["DLNA_OTA_SIGNING_KEY_PEM"] = private_pem(key).decode("ascii")
        with ThreadPoolExecutor(max_workers=1) as executor:
            bridge = executor.submit(build_release, lab, BRIDGE_VERSION, "multi_slave",
                                     config, public, args.pio, args.jobs)
            # The mono targets share a PlatformIO dependency cache.
            for version in TARGET_VERSIONS:
                build_release(lab, version, "mono", config, public, args.pio, args.jobs)
            bridge.result()
    except (OSError, TypeError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Receiver OTA lab preparation failed: {error}\n")


if __name__ == "__main__":
    main()
