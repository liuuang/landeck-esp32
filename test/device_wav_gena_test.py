"""Run LAN WAV, playlist and GENA checks on a connected LanDeck. This interrupts playback."""

import argparse
from contextlib import contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import ipaddress
import json
import queue
import socket
import threading
import time
import wave
import xml.etree.ElementTree as ET


WAV_CASES = {
    "/mono-u8.wav": (1, 1, 2),
    "/stereo-u8.wav": (2, 1, 3),
    "/stereo-s16.wav": (2, 2, 12),
}
WAV_FAULT_CASES = {
    "/chunk-extensions.wav": (2, 2, 3, None),
    "/truncated-fixed.wav": (2, 2, 4, 2),
    "/truncated-length.wav": (2, 2, 4, 2),
    "/truncated-chunk.wav": (2, 2, 4, 2),
}
EVENT_PATH = "/RenderingControl/Event"
PLAYLIST_PATH = "/queue.m3u"


def wav_bytes(channels, width, seconds):
    output = io.BytesIO()
    with wave.open(output, "wb") as audio:
        audio.setparams((channels, width, 44100, 0, "NONE", "not compressed"))
        audio.writeframes(bytes([128 if width == 1 else 0]) * (44100 * seconds * channels * width))
    return output.getvalue()


@contextmanager
def fixture(address, chunked=False, wav_faults=False):
    wavs = {path: wav_bytes(*params) for path, params in WAV_CASES.items()}
    if wav_faults:
        wavs.update({path: wav_bytes(channels, width, duration)
                     for path, (channels, width, duration, _received) in WAV_FAULT_CASES.items()})
    events = queue.Queue()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, _format, *_args):
            pass

        def do_GET(self):
            if self.path == PLAYLIST_PATH:
                playlist = ("#EXTM3U\r\n#EXTINF:2,Mono\r\n./mono-u8.wav\r\n"
                            "#EXTINF:3,Stereo\r\n/stereo-u8.wav\r\n"
                            "#EXTINF:12,Final\r\n/music/../stereo-s16.wav\r\n").encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "audio/x-mpegurl")
                self.send_header("Content-Length", str(len(playlist)))
                self.end_headers()
                self.wfile.write(playlist)
                return
            if self.path not in wavs:
                self.send_error(404)
                return
            content = wavs[self.path]
            content_sent = content
            fault = WAV_FAULT_CASES.get(self.path)
            if fault and fault[3] is not None:
                channels, width, _, received = fault
                # Keep the WAV header unchanged and cut during the next PCM frame.
                content_sent = content[:44 + 44100 * received * channels * width + 1]
            extended = self.path == "/chunk-extensions.wav"
            truncated_chunk = self.path == "/truncated-chunk.wav"
            chunked_response = (chunked and not fault) or extended or truncated_chunk
            if chunked_response:
                self.protocol_version = "HTTP/1.1"
            self.send_response(200)
            self.send_header("Content-Type", "audio/wav")
            self.send_header("Connection", "close")
            if chunked_response:
                self.send_header("Transfer-Encoding", "chunked")
            else:
                length = len(content_sent) if self.path == "/truncated-length.wav" else len(content)
                self.send_header("Content-Length", str(length))
            self.end_headers()
            if chunked_response:
                self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                for offset in range(0, len(content_sent), 4093):
                    block = content_sent[offset:offset + 4093]
                    if truncated_chunk and offset + len(block) == len(content_sent):
                        self.wfile.write(f"{len(block) + 64:x}\r\n".encode("ascii") + block)
                        return
                    extension = ';note="lan;deck";id=7' if extended else ""
                    size_line = f"{len(block):x}{extension}\r\n".encode("ascii")
                    if extended and offset < 3 * 4093:
                        for piece in (size_line[:1], size_line[1:-1], size_line[-1:]):
                            self.wfile.write(piece)
                            time.sleep(0.035)
                    else:
                        self.wfile.write(size_line)
                    self.wfile.write(block + b"\r\n")
                ending = b"0;end=yes\r\nX-Test: complete\r\n\r\n" if extended else b"0\r\n\r\n"
                self.wfile.write(ending)
            else:
                self.wfile.write(content_sent)

        def do_NOTIFY(self):
            content = self.rfile.read(int(self.headers["Content-Length"]))
            events.put((self.path, self.headers["SID"], self.headers["SEQ"], content))
            self.send_response(200)
            self.end_headers()

    with ThreadingHTTPServer((address, 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://{address}:{server.server_port}", events
        finally:
            server.shutdown()
            thread.join()


def request(device, method, path, headers=None, body=None):
    connection = http.client.HTTPConnection(device, timeout=5)
    try:
        connection.request(method, path, body, headers or {})
        response = connection.getresponse()
        return response.status, response.headers, response.read()
    finally:
        connection.close()


def soap(device, service, action, args=""):
    schema = f"urn:schemas-upnp-org:service:{service}:1"
    body = (f'<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
            f'<u:{action} xmlns:u="{schema}"><InstanceID>0</InstanceID>{args}'
            f'</u:{action}></s:Body></s:Envelope>')
    code, _, content = request(device, "POST", f"/{service}/Control", {
        "Content-Type": "text/xml; charset=utf-8", "SOAPACTION": f'"{schema}#{action}"',
    }, body.encode("utf-8"))
    assert code == 200, f"{action} returned HTTP {code}"
    return ET.fromstring(content)


def verify_wav(device, origin, wav_faults=False):
    cases = {path: (params[2], None) for path, params in WAV_CASES.items()}
    if wav_faults:
        cases = {path: params[2:] for path, params in WAV_FAULT_CASES.items()}
    for path, (seconds, received) in cases.items():
        url = origin + path
        soap(device, "AVTransport", "SetAVTransportURI",
             f"<CurrentURI>{url}</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>")
        started = None
        durations = set()
        deadline = time.monotonic() + seconds + 9
        try:
            while time.monotonic() < deadline:
                transport = soap(device, "AVTransport", "GetTransportInfo")
                state = transport.findtext(".//CurrentTransportState")
                status = transport.findtext(".//CurrentTransportStatus")
                if received is None:
                    assert status == "OK", f"{path}: transport error"
                now = time.monotonic()
                if state == "PLAYING":
                    info = soap(device, "AVTransport", "GetPositionInfo")
                    if info.findtext(".//TrackURI") == url:
                        if started is None:
                            started = now
                        durations.add(info.findtext(".//TrackDuration"))
                elif state == "STOPPED" and (started is not None or status == "ERROR_OCCURRED"):
                    break
                time.sleep(0.22)
            else:
                raise AssertionError(f"{path} did not play to completion; state={state}, durations={durations}")
            assert started is not None, f"{path}: stopped before received audio played"
            elapsed = now - started
            expected = f"0:00:{seconds:02d}"
            assert expected in durations, f"{path}: expected {seconds}s duration, got {durations}"
            position = soap(device, "AVTransport", "GetPositionInfo").findtext(".//RelTime")
            played = seconds if received is None else received
            assert position == f"0:00:{played:02d}", f"{path}: stopped at {position}, expected {played}s"
            expected_status = "OK" if received is None else "ERROR_OCCURRED"
            assert status == expected_status, f"{path}: STOPPED reported {status}, expected {expected_status}"
            if received is not None:
                code, _, body = request(device, "GET", "/playback/status")
                assert code == 200, f"{path}: web playback status returned HTTP {code}"
                playback = json.loads(body)
                assert playback["badge"] == "status-error" and "play" in playback["actions"], (
                    f"{path}: web playback did not expose a retryable error")
            assert played - 1.25 <= elapsed <= played + 1.25, f"{path}: playback took {elapsed:.2f}s"
            print(f"PASS: {path}, {seconds}s duration, {elapsed:.2f}s from PLAYING to STOPPED, {status}", flush=True)
        finally:
            soap(device, "AVTransport", "Stop")


def verify_gena(device, origin, events):
    active = {}

    def subscribe(path):
        code, headers, _ = request(device, "SUBSCRIBE", EVENT_PATH, {
            "CALLBACK": f"<{origin}{path}>", "NT": "upnp:event", "TIMEOUT": "Second-1800",
        })
        assert code == 200 and headers.get("SID", "").startswith("uuid:"), f"SUBSCRIBE: HTTP {code}"
        active[path] = headers["SID"]
        return active[path]

    def expect_events(sequence, *paths):
        pending = {(path, active[path], str(sequence)) for path in paths}
        while pending:
            try:
                received = events.get(timeout=8)
            except queue.Empty:
                raise AssertionError(f"Missing NOTIFY for {pending}; check LAN access to {origin}") from None
            assert received[:3] in pending, f"Unexpected NOTIFY {received[:3]}"
            assert b"LastChange" in received[3]
            pending.remove(received[:3])

    try:
        old_sid = subscribe("/first")
        expect_events(0, "/first")
        second = subscribe("/second")
        expect_events(0, "/second")
        sid = subscribe("/first")
        assert sid != old_sid, f"Replacement reused SID {sid}"
        expect_events(0, "/first")
        for method in ("SUBSCRIBE", "UNSUBSCRIBE"):
            assert request(device, method, EVENT_PATH, {"SID": old_sid})[0] == 412, method
        for subscribed in (sid, second):
            code, headers, _ = request(device, "SUBSCRIBE", EVENT_PATH, {"SID": subscribed})
            assert code == 200 and headers["SID"] == subscribed, "Current subscription could not renew"
        mute = soap(device, "RenderingControl", "GetMute", "<Channel>Master</Channel>").findtext(".//CurrentMute")
        assert mute in ("0", "1")
        soap(device, "RenderingControl", "SetMute", f"<Channel>Master</Channel><DesiredMute>{mute}</DesiredMute>")
        expect_events(1, "/first", "/second")
        print("PASS: independent GENA callbacks, replacement SID, stale renew/unsubscribe 412, and NOTIFY SEQ 0/1", flush=True)
    finally:
        for sid in active.values():
            request(device, "UNSUBSCRIBE", EVENT_PATH, {"SID": sid})


def verify_playlist(device, origin):
    expected = [origin + path for path in WAV_CASES]
    observed = []
    try:
        soap(device, "AVTransport", "SetAVTransportURI",
             f"<CurrentURI>{origin}{PLAYLIST_PATH}</CurrentURI><CurrentURIMetaData/>")
        soap(device, "AVTransport", "Play", "<Speed>1</Speed>")
        # Only observe playback from here. No SetNext or other commands drive the queue.
        deadline = time.monotonic() + sum(params[2] for params in WAV_CASES.values()) + 15
        while time.monotonic() < deadline:
            state = soap(device, "AVTransport", "GetTransportInfo").findtext(".//CurrentTransportState")
            if state == "PLAYING":
                uri = soap(device, "AVTransport", "GetPositionInfo").findtext(".//TrackURI")
                if uri and (not observed or observed[-1] != uri):
                    observed.append(uri)
                    assert observed == expected[:len(observed)], f"Unexpected queue order: {observed}"
            elif state == "STOPPED" and observed == expected:
                print("PASS: DLNA M3U loaded once, three tracks played in order, final STOPPED", flush=True)
                return
            time.sleep(0.15)
        raise AssertionError(f"Playlist did not finish: {observed}")
    finally:
        soap(device, "AVTransport", "Stop")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", type=ipaddress.IPv4Address)
    parser.add_argument("--listen", type=ipaddress.IPv4Address, help="LAN address reachable by the device")
    parser.add_argument("--suite", choices=("all", "gena", "wav", "playlist"), default="all")
    parser.add_argument("--chunked", action="store_true", help="serve WAVs using HTTP chunked transfer")
    parser.add_argument("--wav-faults", action="store_true", help="run extended/split chunk and truncated WAV cases")
    args = parser.parse_args()
    device = str(args.device)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.connect((device, 80))
        address = str(args.listen or probe.getsockname()[0])
    with fixture(address, args.chunked, args.wav_faults) as (origin, events):
        if args.suite in ("all", "gena"):
            verify_gena(device, origin, events)
        if args.suite in ("all", "wav"):
            verify_wav(device, origin, args.wav_faults)
        if args.suite == "playlist":
            verify_playlist(device, origin)


if __name__ == "__main__":
    main()
