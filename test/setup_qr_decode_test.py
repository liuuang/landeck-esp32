"""Decode the firmware encoder's OLED-sized test frame using OpenCV."""

import argparse
from pathlib import Path
import subprocess

import cv2
import numpy as np


def check_payload(fixture, expected, *arguments):
    pgm = subprocess.check_output([fixture, *arguments])
    panel = cv2.imdecode(np.frombuffer(pgm, dtype=np.uint8), cv2.IMREAD_GRAYSCALE)
    assert panel is not None and panel.shape == (64, 128)

    image = cv2.resize(panel, (768, 384), interpolation=cv2.INTER_NEAREST)
    decoded, _, _ = cv2.QRCodeDetector().detectAndDecode(image)
    assert decoded == expected, f"expected {expected!r}, got {decoded!r}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path, help="path to compiled setup_qr_fixture")
    fixture = parser.parse_args().fixture.resolve()

    check_payload(fixture, "WIFI:T:WPA;S:LanDeck-000000;P:ABCD234567;;", "LanDeck-000000", "ABCD234567")
    check_payload(fixture, "WIFI:T:WPA;S:LanDeck-FFAB09;P:Z987654321;;", "LanDeck-FFAB09", "Z987654321")
    check_payload(fixture, r"WIFI:T:WPA;S:Lan\;Deck;P:AB\:CD23456;;", "Lan;Deck", "AB:CD23456")
    check_payload(fixture, "http://192.168.4.1/", "192.168.4.1")
    check_payload(fixture, "http://100.100.100.100/", "100.100.100.100")
    invalid_inputs = (("", "ABCD234567"), ("LanDeck-000000", ""), ("x" * 32, "p" * 63),
                      ("",), ("100.100.100.1000",))
    for arguments in invalid_inputs:
        result = subprocess.run([fixture, *arguments], capture_output=True, check=False)
        assert result.returncode == 2 and not result.stdout
    print("PASS: OLED hotspot and setup URL QR payloads, escaping and fallback")


if __name__ == "__main__":
    main()
