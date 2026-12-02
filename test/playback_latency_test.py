"""Measure local HTTP stages and the production WAV decoder on a fixed prefix."""

import argparse
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
from statistics import median
import tempfile
import threading
import time

from device_wav_gena_test import wav_bytes
from wav_http_regression_test import run_fixture


PREFIX_BYTES = 65536  # 371 ms of 44.1 kHz stereo PCM16, including WAV header.
PLAYLIST = (b"#EXTM3U\r\n#EXTINF:2,First\r\n./fixed.wav\r\n"
            b"#EXTINF:2,Second\r\n/fixed.wav\r\n#EXTINF:2,Third\r\n/music/../fixed.wav\r\n")
MP3 = Path("lib/EspUsbHost/examples/Audio/EspUsbHostAudioOutputMP3PCMFlow/assets/sfx_alarm_loop6.mp3")


def make_handler(wav, mp3):
    live_wav = wav[:4] + b"\xff" * 4 + wav[8:40] + b"\xff" * 4 + wav[44:]

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_args):
            pass

        def do_GET(self):
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.close_connection = True
            if self.path == "/queue.m3u":
                content, media = PLAYLIST, "audio/x-mpegurl"
            elif self.path == "/seek.mp3":
                content, media = mp3, "audio/mpeg"
            elif self.path in ("/fixed.wav", "/live.wav"):
                content, media = (live_wav if self.path == "/live.wav" else wav), "audio/wav"
            else:
                self.send_error(404)
                return

            live = self.path == "/live.wav"
            range_value = self.headers.get("Range")
            total = len(content)
            start = 0
            if range_value:
                start = int(range_value.removeprefix("bytes=").removesuffix("-"))
                assert 0 <= start < total and not live
            self.send_response(206 if range_value else 200)
            self.send_header("Content-Type", media)
            self.send_header("Connection", "close")
            if range_value:
                self.send_header("Content-Range", f"bytes {start}-{total - 1}/{total}")
            if not live:
                self.send_header("Content-Length", str(total - start))
            self.end_headers()
            try:
                if not live:
                    self.wfile.write(content[start:])
                    return
                start_clock = time.perf_counter()
                # One 10 ms PCM block per write, with the header in the first block.
                for block, offset in enumerate(range(0, PREFIX_BYTES + 1764, 1764)):
                    time.sleep(max(0, start_clock + block / 100 - time.perf_counter()))
                    self.wfile.write(content[offset:offset + 1764])
            except (BrokenPipeError, ConnectionResetError):
                pass  # The timed client closes after capturing the prefix.

    return Handler


def read_body(port, path, wanted, start=None):
    header = {"Range": f"bytes={start}-"} if start is not None else {}
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        t0 = time.perf_counter_ns()
        connection.connect()
        t1 = time.perf_counter_ns()
        connection.request("GET", path, headers=header)
        response = connection.getresponse()
        t2 = time.perf_counter_ns()
        assert response.status == (206 if header else 200)
        if header:
            assert response.getheader("Content-Range").startswith(f"bytes {start}-")
        first = response.read(1)
        t3 = time.perf_counter_ns()
        body = first + response.read(wanted - 1)
        t4 = time.perf_counter_ns()
        assert len(body) == wanted
    finally:
        connection.close()
    return body, tuple((t - t0) / 1000 for t in (t1, t2, t3, t4))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parent.parent
    parser.add_argument("--source-root", type=Path, default=root)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "cl" if os.name == "nt" else "c++"))
    parser.add_argument("--samples", type=int, default=30)
    parser.add_argument("--raw", type=Path)
    args = parser.parse_args()
    if args.samples < 1:
        parser.error("--samples must be positive")

    wav = wav_bytes(2, 2, 2)
    mp3 = (root / MP3).read_bytes()
    mp3_start = len(mp3) // 2
    paths = {"fixed_wav": ("/fixed.wav", PREFIX_BYTES),
             "m3u": ("/queue.m3u", len(PLAYLIST)),
             "m3u_track": ("/fixed.wav", PREFIX_BYTES),
             "paced_live_wav": ("/live.wav", PREFIX_BYTES),
             "mp3_range": ("/seek.mp3", 1024)}
    samples = {name: [] for name in paths}
    prefixes = {}
    with ThreadingHTTPServer(("127.0.0.1", 0), make_handler(wav, mp3)) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for _ in range(args.samples):
                for name, (path, length) in paths.items():
                    start = mp3_start if name == "mp3_range" else None
                    data, times = read_body(server.server_port, path, length, start)
                    if name == "m3u":
                        assert data == PLAYLIST
                    elif name == "mp3_range":
                        assert data == mp3[mp3_start:mp3_start + length]
                    prefixes[name] = data
                    samples[name].append(times)
        finally:
            server.shutdown()
            thread.join()

    stages = {name: ("connect", "headers", "body_first_byte", "body_prefix") for name in paths}
    with tempfile.TemporaryDirectory(prefix="landeck-latency-") as work:
        prefix = Path(work) / "prefix.wav"
        for name, total in (("fixed_wav", len(wav)), ("paced_live_wav", 0)):
            prefix.write_bytes(prefixes[name])
            output = run_fixture(args.cxx, args.source_root.resolve(),
                                 ("--measure-prefix", str(prefix), str(total), str(args.samples)))
            samples[f"{name}_decode"] = [tuple(map(float, row.split())) for row in output.splitlines()]
            stages[f"{name}_decode"] = ("first_pcm", "350ms_pcm")

    print("Microseconds, cumulative from connect or from an available prefix")
    print("Path / stage, n, median [min, max]")
    for name, rows in samples.items():
        for stage, values in zip(stages[name], zip(*rows), strict=True):
            print(f"{name} / {stage}, {len(values)}, {median(values):.1f} [{min(values):.1f}, {max(values):.1f}]")
    if args.raw:
        raw = {name: dict(zip(stages[name], zip(*rows), strict=True)) for name, rows in samples.items()}
        args.raw.write_text(json.dumps(raw, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
