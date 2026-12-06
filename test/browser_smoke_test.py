"""Run embedded device JavaScript against local browser fixtures."""

import argparse
from contextlib import contextmanager
import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
from threading import Thread
from urllib.parse import parse_qs, urlparse

import cv2
from playwright.sync_api import expect, sync_playwright


ROOT = Path(__file__).resolve().parent.parent
ORIGIN = "http://landeck.test"
CPP_LITERAL = r'"(?:[^"\\]|\\.)*"'


def firmware_script(file, delimiter):
    source = (ROOT / file).read_text(encoding="utf-8")
    return source.split(f'R"{delimiter}(', 1)[1].split(f'){delimiter}"', 1)[0]


def qr_decoder():
    header = (ROOT / "src/web_assets/wifi_qr_decoder.h").read_text(encoding="utf-8")
    compressed = bytes.fromhex("".join(re.findall(r"\\x([0-9a-f]{2})", header)))
    decoder = gzip.decompress(compressed)
    assert hashlib.sha256(decoder).hexdigest() in header
    return decoder


def qr_file(payload):
    image = cv2.QRCodeEncoder_create().encode(payload)
    image = cv2.copyMakeBorder(image, 4, 4, 4, 4, cv2.BORDER_CONSTANT, value=255)
    image = cv2.resize(image, None, fx=6, fy=6, interpolation=cv2.INTER_NEAREST)
    return {"name": "share.png", "mimeType": "image/png", "buffer": cv2.imencode(".png", image)[1].tobytes()}


def cpp_literal_group(file, marker):
    source = (ROOT / file).read_text(encoding="utf-8")
    start = source.index(marker)
    group = re.match(rf"(?:{CPP_LITERAL}\s*)+", source[start:]).group()
    return "".join(json.loads(value) for value in re.findall(CPP_LITERAL, group))


def fixture_document(content, setup=False):
    theme = "lib/control/lan_deck_web_ui.h"
    css = cpp_literal_group(theme, '"</title><style>"').removeprefix("</title><style>")
    if not setup:
        css += cpp_literal_group(theme, '".player-mode-panel')
    title = "Wi-Fi 配网" if setup else "日常播放"
    nav = "" if setup else ("<nav><a href='/' aria-current='page'>日常播放</a>"
                             "<a href='/settings'>专业设置</a></nav>")
    return ("<!doctype html><html lang='zh-CN'><head><meta charset='UTF-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            f"<style>{css}</style></head><body><div class='shell'><header class='top'>"
            f"<div class='identity'><a class='brand' href='/'>LanDeck</a></div>{nav}</header>"
            f"<main class='simple'><h1>{title}</h1>{content}</main></div></body></html>")


def check_narrow_layout(page, key_target):
    # Set the root font size as if the browser text-size preference doubled it.
    for font_size in ("100%", "200%"):
        page.evaluate("size => { document.documentElement.style.fontSize = size; }", font_size)
        result = page.evaluate("""() => {
          const root = document.documentElement;
          const controls = [...document.querySelectorAll('main button, main .button, main input, main select, main textarea')];
          const visible = controls.filter(control => !control.closest('details:not([open])') &&
                                                     control.getBoundingClientRect().height > 0);
          const sizes = visible.map(control => {
            const rect = control.getBoundingClientRect();
            return {control: control.id || control.getAttribute('name') || control.textContent.trim(),
              width: rect.width, height: rect.height};
          });
          return {width: root.clientWidth, scroll: root.scrollWidth, font: getComputedStyle(root).fontSize,
            small: sizes.filter(size => size.width < 48 || size.height < 48)};
        }""")
        assert result["width"] == 320 and result["scroll"] <= result["width"], (font_size, result)
        assert result["font"] == ("16px" if font_size == "100%" else "32px"), result
        assert not result["small"], (font_size, result["small"])
        page.locator("main h1").evaluate("heading => { heading.tabIndex = -1; heading.focus(); }")
        page.keyboard.press("Tab")
        expect(key_target).to_be_focused()
        assert key_target.evaluate("button => button.matches(':focus-visible') && getComputedStyle(button).outlineStyle === 'solid'")
    page.evaluate("document.documentElement.style.fontSize = ''")


def check_wifi(page):
    script = firmware_script("src/web_assets/wifi_setup_script.h", "LANDECKJS")
    decoder = qr_decoder()
    fixture = fixture_document("""
        <section>
          <form id='wifi-scan' action='/wifi/scan' method='post' data-auto><button>查找附近的 Wi-Fi</button></form>
          <p id='wifi-scan-status' hidden></p>
          <form id='wifi-connect' action='/wifi/connect' method='post'>
            <label id='wifi-network-choice'>Wi-Fi 名称<select name='found_ssid'>
              <option value=''>请选择 Wi-Fi</option>
              <option value='' data-manual>手动输入 Wi-Fi 名称</option>
            </select></label>
            <label id='wifi-manual'>Wi-Fi 名称<input name='ssid'></label>
            <input name='password' type='password'>
            <button id='wifi-show-password' type='button' hidden>Show password</button>
            <button type='submit'>Connect</button>
          </form>
          <details class='disclosure' id='wifi-qr' hidden><summary>导入 Wi-Fi 分享码</summary><input id='wifi-qr-file' type='file'></details>
          <p id='wifi-connect-status' hidden></p>
        </section>
        <section id='wifi-complete' hidden><h2>Connected</h2><p id='wifi-handoff-network'></p>
          <code id='wifi-handoff-address'></code><a id='wifi-continue' hidden>Open</a>
        </section>
        <script src='/assets/wifi-setup.js' defer></script>
    """, setup=True)
    profiles = """<section id='wifi-profiles'>
      <form id='wifi-setup-toggle' action='/wifi/setup'><button>配网</button></form>
      <button id='wifi-clear'>清除</button><p id='wifi-action-status'></p>
      <p id='wifi-profile-empty' hidden></p><div id='wifi-profile-list'>
        <form action='/wifi/connect-saved' method='post'>
          <input name='ssid' type='hidden' value='Saved Wi-Fi'>
          <button type='submit'>连接</button>
        </form>
      </div>
    </section>"""
    attempts = []
    scan_posts = []
    scan_replies = [None]

    def route(request):
        url = urlparse(request.request.url)
        if url.path == "/wifi":
            body = fixture
            if url.query == "scan-in-progress":
                body = body.replace("data-auto>", "data-pending>").replace("<script ", profiles + "<script ", 1)
            request.fulfill(content_type="text/html; charset=utf-8", body=body)
        elif url.path == "/assets/wifi-setup.js":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=script)
        elif url.path == "/assets/wifi-qr.js":
            request.fulfill(content_type="application/javascript", body=decoder)
        elif url.path == "/wifi/scan":
            assert parse_qs(request.request.post_data) == {"inline": ["1"]}
            scan_posts.append(url.path)
            request.fulfill(json={"state": "pending"})
        elif url.path == "/wifi/status":
            assert parse_qs(url.query) == {"inline": ["1"], "scan": ["1"]}
            networks = [{"ssid": "LanDeck-Test", "secure": True}, {"ssid": "Test-Open", "secure": False}]
            result = scan_replies.pop(0) if scan_replies else {"state": "scanned", "networks": networks}
            if result is None:
                request.abort("connectionreset")
            else:
                request.fulfill(json=result)
        elif url.path in ("/wifi/connect", "/wifi/connect-saved"):
            fields = parse_qs(request.request.post_data, keep_blank_values=True)
            assert re.fullmatch(r"[0-9a-f]{32}", fields["attempt"][0])
            if url.path == "/wifi/connect-saved":
                assert fields.keys() == {"ssid", "attempt"} and fields["ssid"] == ["Saved Wi-Fi"]
            attempts.append(fields)
            request.fulfill(json={"state": "pending"})
        elif url.path == "/wifi/connection":
            assert parse_qs(url.query)["attempt"] == attempts[-1]["attempt"]
            result = {"state": "failed"} if len(attempts) % 2 else {
                "state": "connected", "ip": "192.168.20.10", "ssid": attempts[-1]["ssid"][0]
            }
            request.fulfill(json=result)
        else:
            request.fulfill(status=404)

    page.route(ORIGIN + "/**", route)
    page.goto(ORIGIN + "/wifi")
    scan = page.locator("[name=found_ssid]")
    options = scan.locator("option")
    manual_option = scan.locator("option[data-manual]")
    manual_selected = scan.locator("option[data-manual]:checked")
    ssid = page.locator("#wifi-manual [name=ssid]")
    scan_button = page.locator("#wifi-scan button")
    scan_status = page.locator("#wifi-scan-status")
    expect(options).to_have_count(4)
    expect(options.last).to_have_text("手动输入 Wi-Fi 名称")
    expect(manual_option).to_have_count(1)
    expect(ssid).to_be_hidden()
    expect(ssid).to_be_disabled()
    assert len(scan_posts) == 1 and not scan_replies
    check_narrow_layout(page, scan_button)
    scan.select_option("Test-Open")
    scan_replies.append({"state": "scan-failed", "message": "Wi-Fi 扫描未完成。请重试，或手动输入网络名称。"})
    scan_button.click()
    expect(scan_status).to_contain_text("扫描未完成")
    expect(options).to_have_count(4)
    expect(scan).to_have_value("Test-Open")

    scan_replies.append({"state": "scanned", "networks": [],
                         "message": "这次没有找到 2.4 GHz Wi-Fi。请重试，隐藏网络可手动输入名称。"})
    scan_button.click()
    expect(scan_status).to_contain_text("2.4 GHz Wi-Fi")
    expect(scan).to_be_visible()
    expect(options).to_have_count(2)
    expect(manual_selected).to_have_count(1)
    expect(ssid).to_be_visible()
    expect(ssid).not_to_be_focused()
    ssid.fill("Hidden Wi-Fi")

    scan_button.click()
    expect(options).to_have_count(4)
    expect(scan_status).to_be_hidden()
    expect(manual_selected).to_have_count(1)
    expect(ssid).to_have_value("Hidden Wi-Fi")
    check_narrow_layout(page, scan_button)
    scan.select_option("Test-Open")
    expect(ssid).to_be_hidden()
    expect(ssid).to_be_disabled()
    scan.select_option(label="手动输入 Wi-Fi 名称")
    expect(ssid).to_be_visible()
    expect(ssid).to_be_enabled()
    expect(ssid).to_be_focused()
    scan.select_option("Test-Open")
    password = page.locator("[name=password]")
    status = page.locator("#wifi-connect-status")
    choose = page.locator("#wifi-qr-file")
    choose.set_input_files(qr_file(r"WIFI:T:WPA;S:Lan\;Deck;P:1234\:5678;;"))
    expect(manual_selected).to_have_count(1)
    expect(ssid).to_be_visible()
    expect(ssid).to_have_value("Lan;Deck")
    expect(password).to_have_value("1234:5678")
    assert not attempts

    choose.set_input_files(qr_file("https://example.invalid/"))
    expect(status).to_have_class("status-error")
    expect(ssid).to_have_value("Lan;Deck")
    expect(password).to_have_value("1234:5678")

    reveal = page.locator("#wifi-show-password")
    reveal.click()
    expect(password).to_have_attribute("type", "text")
    reveal.click()
    expect(password).to_have_attribute("type", "password")
    connect = page.locator("#wifi-connect button[type=submit]")
    connect.click()
    expect(status).to_have_class("status-error")
    assert attempts[0]["ssid"] == ["Lan;Deck"] and attempts[0]["password"] == ["1234:5678"]
    expect(password).to_have_value("1234:5678")
    expect(connect).to_be_enabled()
    password.fill("new-good-pass")
    connect.click()
    expect(page.locator("#wifi-complete")).to_be_visible()
    expect(page.locator("#wifi-continue")).to_have_attribute("href", "http://192.168.20.10/")
    expect(page.locator("#wifi-handoff-network")).to_contain_text("Lan;Deck")
    expect(ssid).to_have_value("")

    previous_scan_posts = len(scan_posts)
    page.goto(ORIGIN + "/wifi?scan-in-progress")
    expect(options).to_have_count(4)
    expect(scan_button).to_be_enabled()
    assert len(scan_posts) == previous_scan_posts
    saved = page.locator("#wifi-profile-list button[type=submit]")
    saved.click()
    expect(page.locator("#wifi-action-status")).to_contain_text("连接失败")
    expect(saved).to_be_enabled()
    assert page.url == ORIGIN + "/wifi?scan-in-progress"
    saved.click()
    expect(page.locator("#wifi-complete")).to_be_visible()
    expect(page.locator("#wifi-handoff-network")).to_contain_text("Saved Wi-Fi")


def check_playback(page):
    script = firmware_script("lib/control/playback_web.cpp", "JS")
    radio_script = firmware_script("lib/control/radio_web.cpp", "JS")
    fixture = fixture_document("""
        <section class='player-mode-panel'><form id='playback-mode' class='player-mode' action='/playback/control' method='post'>
          <button name='cmd' value='phone' aria-pressed='true'>手机投播</button>
          <button name='cmd' value='radio' aria-pressed='false'>网络电台</button>
        </form></section>
        <section>
        <form id='playback-controls' class='player-transport' action='/playback/control' method='post'>
          <button id='playback-primary' name='cmd' value='play'>播放</button>
        </form>
        <form id='playback-volume-controls' class='player-volume' action='/playback/volume' method='post'>
          <button name='delta' value='-5'>音量 −</button><span id='playback-volume'>62%</span>
          <button name='delta' value='5'>音量 +</button>
        </form>
        <p id='playback-state'></p><p id='playback-progress'></p>
        <p id='playback-message'></p><p id='playback-connection' hidden>Retrying</p>
        <div id='playback-station' hidden><span id='selected-station'></span></div>
        <div id='playback-playlist' hidden><span id='playlist-current-track'></span></div>
        </section>
        <div id='playback-phone-guide'>Connect to the same network</div>
        <div id='radio-catalog' data-daily='true' hidden>Stations</div>
        <script src='/assets/playback.js' defer></script>
        <script src='/assets/radio-import.js' defer></script>
    """)
    station_list = """<div id='radio-stations'><ul class='radio-list'>
        <li class='radio-station' data-id='demo'>
          <div class='radio-name'><strong>Test station</strong><span class='radio-badge'></span></div>
          <form action='/radio/select' method='post' data-radio-action='play'>
            <input type='hidden' name='return' value='player'>
            <button class='radio-play' type='submit' name='id' value='demo' aria-disabled='false'>Play station</button>
          </form>
        </li></ul></div>"""
    radio_style = cpp_literal_group("lib/control/radio_web.cpp", '"<style id=\'radio-style\'>')
    radio_fragment = (radio_style + "<section id='radio-page'>"
                      "<p id='radio-feedback' hidden></p>" + station_list + "</section>")
    status = {"modeKey": "phone", "status": "待机", "badge": "idle", "actions": ["play"],
              "station": "", "volume": "62%", "canSwitchMode": True, "canAdjustVolume": True}
    state = {"offline": False}
    volume_adjustments = []

    def route(request):
        url = urlparse(request.request.url)
        path = url.path
        if path == "/":
            request.fulfill(content_type="text/html; charset=utf-8", body=fixture)
        elif path == "/assets/playback.js":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=script)
        elif path == "/assets/radio-import.js":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=radio_script)
        elif path == "/playback/status":
            if state["offline"]:
                request.fulfill(status=503)
            else:
                request.fulfill(json=status)
        elif path == "/playback/control":
            fields = parse_qs(request.request.post_data)
            if fields == {"async": ["1"], "cmd": ["radio"]}:
                status.update(modeKey="radio")
            elif fields == {"async": ["1"], "cmd": ["play"]}:
                status.update(status="缓冲中", badge="status-pending", actions=[], progress="0:12 / 0:40")
            else:
                assert fields == {"async": ["1"], "cmd": ["pause"]}
                status.update(status="已暂停", actions=["play"])
            request.fulfill(status=204)
        elif path == "/playback/volume":
            fields = parse_qs(request.request.post_data)
            assert fields.keys() == {"async", "delta"} and fields["async"] == ["1"]
            delta = int(fields["delta"][0])
            volume_adjustments.append(delta)
            volume_pct = int(status["volume"].rstrip("%")) + delta
            status["volume"] = f"{volume_pct}%"
            request.fulfill(json={"volumePct": volume_pct, "muted": False})
        elif path == "/radio":
            fragment = parse_qs(url.query).get("fragment")
            assert fragment in (["daily"], ["daily-list"])
            request.fulfill(content_type="text/html; charset=utf-8",
                            body=radio_fragment if fragment == ["daily"] else station_list)
        elif path == "/radio/select":
            assert parse_qs(request.request.post_data) == {"async": ["1"], "id": ["demo"], "return": ["player"]}
            status.update(status="播放中", actions=["pause"], station="Test station")
            request.fulfill(status=204)
        elif path == "/radio/status":
            playing = status["status"] == "播放中" and status["station"]
            request.fulfill(json={"selected": "demo" if playing else "", "status": "playing" if playing else "ready"})
        else:
            request.fulfill(status=404)

    page.route(ORIGIN + "/**", route)
    page.goto(ORIGIN + "/")
    radio = page.locator("#playback-mode [value=radio]")
    radio.click()
    expect(radio).to_have_attribute("aria-pressed", "true")
    expect(page.locator("#radio-catalog")).to_be_visible()
    expect(page.locator("#playback-phone-guide")).to_be_hidden()
    play_station = page.locator("#radio-catalog .radio-play")
    expect(play_station).to_be_visible()
    check_narrow_layout(page, page.locator("#playback-mode [value=phone]"))
    play_station.click()
    expect(play_station).to_have_attribute("aria-disabled", "true")
    expect(page.locator("#selected-station")).to_have_text("Test station")
    state["offline"] = True
    page.locator("#playback-volume-controls").evaluate("""form => {
        form.querySelector('[value="-5"]').click();
        form.querySelector('[value="5"]').click();
        form.querySelector('[value="5"]').click();
    }""")
    expect(page.locator("#playback-volume")).to_have_text("67%")
    assert volume_adjustments == [-5, 5, 5]
    state["offline"] = False
    status["volume"] = "45%"
    expect(page.locator("#playback-volume")).to_have_text("45%")
    page.locator("#playback-primary").click()
    expect(page.locator("#playback-primary")).to_have_attribute("value", "play")
    state["offline"] = True
    expect(page.locator("#playback-connection")).to_be_visible()
    state["offline"] = False
    expect(page.locator("#playback-connection")).to_be_hidden()
    status.update(modeKey="phone", status="播放失败，请重试", badge="status-error", actions=["play"])
    expect(page.locator("#playback-state")).to_have_text("播放失败，请重试")
    expect(page.locator("#playback-state")).to_have_class("status-error")
    primary = page.locator("#playback-primary")
    expect(primary).to_be_enabled()
    primary.click()
    expect(page.locator("#playback-state")).to_have_text("缓冲中")
    expect(page.locator("#playback-progress")).to_have_text("0:12 / 0:40")
    expect(page.locator("#playback-phone-guide")).to_be_hidden()
    playlist_row = page.locator("#playback-playlist")
    expect(playlist_row).to_be_hidden()
    first = '1 / 2 · 第一首 <b>标题</b>'
    status.update(status="已停止", playlistTrack=first)
    expect(playlist_row).to_be_visible()
    expect(playlist_row).to_have_text(first)
    expect(page.locator("#playback-phone-guide")).to_be_hidden()
    status["playlistTrack"] = "2 / 2 · 第二首"
    expect(playlist_row).to_have_text("2 / 2 · 第二首")
    status["playlistTrack"] = ""
    expect(playlist_row).to_be_hidden()
    expect(page.locator("#playback-phone-guide")).to_be_visible()


def playlist_fixture():
    source = "lib/control/playlist_web.cpp"
    return fixture_document(
        cpp_literal_group(source, '"<section><form id=\'playlist-form\'') + "32768"
        + cpp_literal_group(source, '"\'></textarea></label>') + "128"
        + cpp_literal_group(source, '" 首。</p><div') + "muted"
        + cpp_literal_group(source, '"\' role=\'status\'>')
        + cpp_literal_group(source, '"</p></form></section><script')
    )


def check_playlist(page):
    source = "lib/control/playlist_web.cpp"
    fixture = playlist_fixture()
    script = firmware_script(source, "JS")
    policy = cpp_literal_group(source, '"default-src \'none\'; script-src \'self\'; connect-src \'self\'; style-src')
    playlist = ("#EXTM3U\n#EXTINF:30,第一首\nhttps://example.invalid/1.mp3?x=a+b&y=%20\n"
                "https://example.invalid/2.mp3\n")
    hls = "#EXTM3U\n#EXT-X-TARGETDURATION:10\nhttps://example.invalid/segment.ts"
    failure = "这是 HLS 流媒体清单，请选择歌曲歌单。"
    submissions = []

    def route(request):
        url = urlparse(request.request.url)
        method = request.request.method
        if url.path == "/playback/playlist" and method == "GET":
            request.fulfill(content_type="text/html; charset=utf-8", body=fixture,
                            headers={"Content-Security-Policy": policy})
        elif url.path == "/assets/playlist.js":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=script)
        elif url.path == "/playback/playlist" and method == "POST":
            assert url.query == "async=1"
            assert request.request.headers["content-type"].startswith("text/plain")
            body = request.request.post_data
            submissions.append(body)
            if body == hls:
                request.fulfill(status=400, content_type="text/plain; charset=utf-8", body=failure)
            else:
                assert body == playlist
                request.fulfill(status=204)
        elif url.path == "/":
            request.fulfill(content_type="text/html; charset=utf-8", body=fixture_document(""))
        else:
            request.fulfill(status=404)

    page.route(ORIGIN + "/**", route)
    page.goto(ORIGIN + "/playback/playlist")
    file = page.get_by_label("歌单文件")
    contents = page.get_by_label("歌单内容")
    play = page.get_by_role("button", name="导入并播放")
    feedback = page.locator("#playlist-feedback")
    expect(file).to_be_visible()
    check_narrow_layout(page, file)
    play.click()
    assert not submissions
    contents.fill("新" * 11000)
    play.click()
    expect(feedback).to_have_text("歌单内容超过 32 KB。")
    assert not submissions
    contents.fill(hls)
    play.click()
    expect(feedback).to_have_text(failure)
    expect(contents).to_have_value(hls)
    file.set_input_files({"name": "too-large.m3u", "mimeType": "text/plain", "buffer": b"a" * 32769})
    expect(feedback).to_have_text("歌单文件超过 32 KB。")
    assert submissions == [hls]
    file.set_input_files({"name": "two-songs.m3u8", "mimeType": "audio/mpegurl",
                          "buffer": ("\ufeff" + playlist.replace("\n", "\r\n")).encode("utf-8")})
    expect(contents).to_have_value(playlist)
    play.click()
    expect(page).to_have_url(ORIGIN + "/")
    assert submissions == [hls, playlist]


def check_playlist_without_script(page):
    playlist = "https://example.invalid/1.mp3?x=a+b&y=%20\nhttps://example.invalid/2.mp3"
    submissions = []

    class PlaylistEndpoint(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def do_GET(self):
            if self.path not in ("/playback/playlist", "/"):
                self.send_error(404)
                return
            body = (playlist_fixture() if self.path == "/playback/playlist" else fixture_document("")).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            submissions.append((self.path, self.headers.get_content_type(), self.rfile.read(length).decode("utf-8")))
            self.send_response(303)
            self.send_header("Location", "/")
            self.end_headers()

    with local_http_fixture(PlaylistEndpoint) as origin:
        page.goto(origin + "/playback/playlist")
        expect(page.get_by_label("歌单文件")).to_be_hidden()
        page.get_by_label("歌单内容").fill(playlist)
        page.get_by_role("button", name="导入并播放").click()
        expect(page).to_have_url(origin + "/")
    assert submissions == [("/playback/playlist", "text/plain", "playlist=" + playlist.replace("\n", "\r\n") + "\r\n")]


def check_direct_url(page):
    script = firmware_script("lib/control/playback_web.cpp", "JS")
    failure = "无法连接或播放此音频，请检查地址后重试。"
    notes = {"ready": "", "pending": "正在识别音源…", "failed": failure, "finite": "",
             "unknown": "暂无法判断是否为直播。", "saved": "已加入电台。"}
    state = {"phase": "ready"}
    urls = []

    def route(request):
        url = urlparse(request.request.url)
        if url.path == "/playback/url" and request.request.method == "GET":
            save_form = """<form action='/playback/url/save' method='post' id='direct-save' class='source-save'>
                <input type='hidden' name='session'><button disabled>加入电台</button></form>""" if url.query else ""
            fixture = fixture_document(f"""
                <section><form action='/playback/url' method='post' id='direct-play'>
                  <label>网络音频地址<input name='url' type='url' required></label></form>
                  <div class='player-source-actions'><button type='submit' form='direct-play'
                    id='direct-play-button'>播放</button>{save_form}</div>
                  <p role='status'><span id='direct-note'></span><span id='source-message'></span></p>
                </section><script src='/assets/playback.js' defer></script>
            """)
            request.fulfill(content_type="text/html; charset=utf-8", body=fixture)
        elif url.path == "/assets/playback.js":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=script)
        elif url.path == "/playback/status":
            phase = state["phase"]
            request.fulfill(json={"canPlayUrl": True, "directNote": notes[phase],
                                  "directSession": 27 if phase == "unknown" else 0})
        elif url.path == "/playback/url":
            fields = parse_qs(request.request.post_data)
            assert fields.keys() == {"async", "url"} and fields["async"] == ["1"]
            urls.extend(fields["url"])
            state["phase"] = "pending"
            request.fulfill(status=204)
        elif url.path == "/playback/url/save":
            assert parse_qs(request.request.post_data) == {"async": ["1"], "session": ["27"]}
            state["phase"] = "saved"
            request.fulfill(status=204)
        else:
            request.fulfill(status=404)

    page.route(ORIGIN + "/**", route)
    for catalog in (False, True):
        state["phase"] = "ready"
        page.goto(ORIGIN + "/playback/url" + ("?catalog=1" if catalog else ""))
        note = page.locator("#direct-note")
        audio_url = page.locator("[name=url]")
        play = page.locator("#direct-play-button")
        audio_url.fill("https://example.invalid/unavailable.mp3")
        play.click()
        expect(note).to_have_text(notes["pending"])
        state["phase"] = "failed"
        expect(note).to_have_text(failure)
        expect(audio_url).to_have_value(urls[-1])
        audio_url.fill("https://example.invalid/retry.mp3")
        play.click()
        expect(note).to_have_text(notes["pending"])
        assert urls[-1] == "https://example.invalid/retry.mp3"
        if catalog:
            state["phase"] = "unknown"
            save = page.locator("#direct-save button")
            expect(save).to_be_enabled()
            save.click()
            expect(note).to_have_text(notes["saved"])
            expect(save).to_be_hidden()
        else:
            state["phase"] = "finite"
            expect(note).to_be_empty()


def check_tuning_volume(page):
    source = (ROOT / "lib/control/tuning_assets.h").read_text(encoding="utf-8")
    script = "".join(re.findall(r'R"JS\((.*?)\)JS"', source, re.S))
    eq_fields = {"bass": "0", "treble": "0", "eqHz": "1000", "eqDb": "0", "eqQ": "1.00",
                 "gain": "-6", "limit": "70", "target": "1400", "start": "350"}
    controls = "".join(f"<input name='{name}' type='number' step='any' value='{value}'>"
                       for name, value in eq_fields.items())
    fixture = fixture_document(f"""
        <form id='tuning-form' method='post' action='/tuning'>
          <div class='tuning-volume'><input type='range' id='volume' name='vol' value='62'>
            <output id='volume-value' for='volume'></output></div>
          <div id='eq-editor' data-sample-rate='44100' data-low-hz='120' data-high-hz='5000' data-peak-rate-limit='0.45'></div>
          <div id='eq-fields'>{controls}</div>
          <button type='submit'>保存</button>
          <p id='tuning-feedback'></p>
        </form>
        <script defer src='/tuning/script'></script>
    """)
    state = {"volume": 70}
    volume_writes = []

    def route(request):
        path = urlparse(request.request.url).path
        if path == "/tuning/script":
            request.fulfill(content_type="application/javascript; charset=utf-8", body=script)
        elif path == "/tuning/status":
            request.fulfill(json={"sampleRate": 44100, "volumePct": state["volume"]})
        elif path == "/playback/volume":
            fields = parse_qs(request.request.post_data)
            assert fields["async"] == ["1"]
            state["volume"] = int(fields["vol"][0])
            volume_writes.append(state["volume"])
            request.fulfill(json={"volumePct": state["volume"], "muted": False})
        elif path == "/tuning" and request.request.method == "POST":
            expected = {name: [value] for name, value in eq_fields.items()}
            assert parse_qs(request.request.post_data) == dict(expected, format=["json"])
            request.fulfill(json={"ok": True, "sampleRate": 44100, "volumePct": state["volume"]})
        elif path == "/tuning":
            request.fulfill(content_type="text/html; charset=utf-8", body=fixture)
        else:
            request.fulfill(status=404)

    page.route(ORIGIN + "/**", route)
    page.goto(ORIGIN + "/tuning")
    slider = page.locator("#volume")
    percentage = page.locator("#volume-value")
    expect(slider).to_have_value("70")
    expect(percentage).to_have_text("70%")
    slider.evaluate("""input => {
        input.value = '68';
        input.dispatchEvent(new Event('input', {bubbles: true}));
    }""")
    state["volume"] = 30
    with page.expect_response(ORIGIN + "/tuning/status"):
        page.evaluate("document.dispatchEvent(new Event('visibilitychange'))")
    expect(percentage).to_have_text("68%")
    assert not volume_writes
    with page.expect_response(ORIGIN + "/playback/volume"):
        slider.dispatch_event("change")
    expect(percentage).to_have_text("68%")
    assert volume_writes == [68]
    state["volume"] = 46
    expect(slider).to_have_value("46")
    expect(percentage).to_have_text("46%")

    state["volume"] = 50
    expect(slider).to_have_value("50")
    bounds = slider.bounding_box()
    x = round(bounds["x"] + bounds["width"] / 2)
    y = round(bounds["y"] + bounds["height"] / 2)
    page.mouse.move(x, y)
    page.mouse.down()
    page.mouse.move(x + 20, y, steps=4)
    expect(slider).not_to_have_value("50")
    page.mouse.move(x, y, steps=4)
    expect(slider).to_have_value("50")
    page.mouse.up()
    state["volume"] = 32
    expect(percentage).to_have_text("32%")
    assert volume_writes == [68]

    state["volume"] = 50
    expect(slider).to_have_value("50")
    touch = page.context.new_cdp_session(page)
    touch.send("Input.dispatchTouchEvent", {"type": "touchStart", "touchPoints": [{"x": x, "y": y}]})
    touch.send("Input.dispatchTouchEvent", {"type": "touchMove", "touchPoints": [{"x": x + 20, "y": y}]})
    expect(slider).not_to_have_value("50")
    touch.send("Input.dispatchTouchEvent", {"type": "touchCancel", "touchPoints": []})
    state["volume"] = 45
    expect(percentage).to_have_text("45%")
    assert volume_writes == [68]

    touch.send("Input.dispatchTouchEvent", {"type": "touchStart", "touchPoints": [{"x": x, "y": y}]})
    touch.send("Input.dispatchTouchEvent", {"type": "touchMove", "touchPoints": [{"x": x - 20, "y": y}]})
    touch_volume = int(slider.input_value())
    assert touch_volume != 45
    with page.expect_response(ORIGIN + "/playback/volume"):
        touch.send("Input.dispatchTouchEvent", {"type": "touchEnd", "touchPoints": []})
    touch.detach()
    expect(percentage).to_have_text(f"{touch_volume}%")

    page.mouse.move(x - 20, y)
    page.mouse.down()
    page.mouse.move(x, y, steps=4)
    mouse_volume = int(slider.input_value())
    assert mouse_volume != touch_volume
    with page.expect_response(ORIGIN + "/playback/volume"):
        page.mouse.up()
    expect(percentage).to_have_text(f"{mouse_volume}%")

    with page.expect_response(ORIGIN + "/playback/volume"):
        slider.press("ArrowRight")
    final_volume = mouse_volume + 1
    expect(percentage).to_have_text(f"{final_volume}%")
    assert volume_writes == [68, touch_volume, mouse_volume, final_volume]

    page.locator("#tuning-form button[type=submit]").click()
    expect(page.locator("#tuning-feedback")).to_have_text("已保存")
    assert state["volume"] == final_volume


@contextmanager
def local_http_fixture(handler):
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        thread = Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}"
        finally:
            server.shutdown()
            thread.join()


def firmware_upload_fixture(requests):
    responses = iter(((422, "签名未通过验证。"), (202, "已接收固件更新。")))

    class UploadEndpoint(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            requests.append((self.path, self.headers, self.rfile.read(length)))
            status, message = next(responses)
            body = message.encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    return local_http_fixture(UploadEndpoint)


def check_firmware_upload(page):
    requests = []
    with firmware_upload_fixture(requests) as origin:
        exercise_firmware_upload(page, origin, requests)


def exercise_firmware_upload(page, origin, requests):
    script = firmware_script("src/web_assets/firmware_upload_script.h", "LANDECKJS")
    source = "src/device_web.cpp"
    markup = cpp_literal_group(source, '"<form id=\'firmware-upload\'')
    fixture = fixture_document(f"<section>{markup}</section>")
    policy = cpp_literal_group(source, '"default-src \'none\'; script-src \'self\'; connect-src \'self\'; style-src')
    page.route(origin + "/update", lambda route: route.fulfill(
        content_type="text/html; charset=utf-8", headers={"Content-Security-Policy": policy}, body=fixture))
    page.route(origin + "/assets/firmware-upload.js", lambda route: route.fulfill(
        content_type="application/javascript; charset=utf-8", body=script))
    page.route(origin + "/update/upload", lambda route: route.abort("connectionreset"), times=1)
    page.goto(origin + "/update")
    manifest = page.get_by_label("发布清单（manifest.txt）")
    signature = page.get_by_label("清单签名（manifest.sig）")
    firmware = page.get_by_label("固件应用（firmware.bin）")
    submit = page.get_by_role("button", name="上传固件")
    feedback = page.get_by_role("status")
    progress = page.locator("#firmware-upload-progress")
    result = page.get_by_role("link", name="查看更新状态")
    expect(submit).to_be_disabled()

    def select(locator, filename, contents):
        locator.set_input_files({"name": filename, "mimeType": "application/octet-stream", "buffer": contents})

    manifest_bytes = b"test release manifest " * 14
    signature_bytes = b"\x30\x00\x80\xff"
    firmware_bytes = b"\xe9\x00\x00signed firmware payload\x00"
    select(manifest, "manifest.txt", b"x" * 512)
    expect(feedback).to_contain_text("511 字节")
    select(manifest, "manifest.txt", manifest_bytes)
    select(signature, "manifest.sig", b"")
    expect(feedback).to_contain_text("81 字节")
    select(signature, "manifest.sig", signature_bytes)
    expect(submit).to_be_disabled()
    select(firmware, "firmware.bin", b"\xe9" * (3 * 1024 * 1024 + 1))
    expect(feedback).to_contain_text("3 MiB")
    expect(submit).to_be_disabled()
    select(firmware, "firmware.bin", firmware_bytes)
    expect(submit).to_be_enabled()

    # Observe progress visibility as soon as submission starts.
    assert submit.evaluate("button => { button.click(); return !document.querySelector('progress').hidden; }")
    expect(feedback).to_contain_text("连接中断")
    expect(progress).to_be_hidden()
    expect(submit).to_be_enabled()
    expect(result).to_have_attribute("href", "/update")
    submit.click()
    expect(feedback).to_have_text("签名未通过验证。")
    expect(submit).to_be_enabled()
    submit.click()
    expect(feedback).to_have_text("已接收固件更新。")
    assert progress.evaluate("element => element.value") == 100
    expect(submit).to_be_disabled()
    expect(result).to_be_visible()
    for field in (manifest, signature, firmware):
        assert field.evaluate("input => input.files.length") == 0
    expected = len(manifest_bytes).to_bytes(2, "big") + len(signature_bytes).to_bytes(2, "big")
    expected += manifest_bytes + signature_bytes + firmware_bytes
    assert len(requests) == 2
    for path, headers, body in requests:
        assert path == "/update/upload"
        assert headers["Origin"] == origin
        assert headers["Sec-Fetch-Site"] == "same-origin"
        assert headers["Content-Type"] == "application/octet-stream"
        assert int(headers["Content-Length"]) == len(expected)
        assert body == expected



def check_firmware_update(page):
    source = "src/device_web.cpp"
    script = firmware_script(source, "OTAUI")
    form_start = cpp_literal_group(source, '"<form id=\'firmware-install-now\'')
    form_end = cpp_literal_group(source, '"\'><p id=\'firmware-install-impact\'')
    status_start = cpp_literal_group(source, '"<section id=\'firmware-update-panel\'')
    feedback = cpp_literal_group(source, '"<p id=\'firmware-install-feedback\'')
    upload = cpp_literal_group(source, '"<form id=\'firmware-upload\'')
    candidate = ""
    update_status = "正在检查签名发布信息"
    installs = []

    def fragment():
        form = form_start + candidate + form_end if candidate else ""
        return f"<div id='firmware-update-state'><p>{update_status}</p>{form}</div>"

    def status(route):
        route.fulfill(content_type="text/html; charset=utf-8", body=fragment())

    def install(route):
        nonlocal candidate, update_status
        request = route.request
        fields = parse_qs(request.post_data)
        assert request.method == "POST" and request.headers["origin"] == ORIGIN
        assert fields == {"inline": ["1"], "version": [candidate]}
        installs.append(candidate)
        if len(installs) == 1:
            candidate = "1.3.0"
            route.fulfill(status=409, content_type="text/plain; charset=utf-8", body="版本已变更，请重试。")
        else:
            candidate = ""
            update_status = "正在验证并写入固件"
            route.fulfill(status=202, content_type="text/plain; charset=utf-8", body="已安排更新。")

    markup = status_start + fragment() + feedback + "</section>"
    markup += upload + "<script defer src='/assets/firmware-update.js'></script>"
    page.route(ORIGIN + "/update", lambda route: route.fulfill(
        content_type="text/html; charset=utf-8", body=fixture_document(markup)))
    page.route(ORIGIN + "/update/status", status)
    page.route(ORIGIN + "/update/install", install)
    page.route(ORIGIN + "/assets/firmware-update.js", lambda route: route.fulfill(
        content_type="application/javascript; charset=utf-8", body=script))
    page.route(ORIGIN + "/assets/firmware-upload.js", lambda route: route.fulfill(
        content_type="application/javascript; charset=utf-8",
        body=firmware_script("src/web_assets/firmware_upload_script.h", "LANDECKJS")))

    page.goto(ORIGIN + "/update")
    start = page.get_by_role("button", name="立即更新")
    expect(start).to_have_count(0)
    manifest = page.get_by_label("发布清单（manifest.txt）")
    manifest.set_input_files({"name": "manifest.txt", "mimeType": "text/plain", "buffer": b"metadata"})

    candidate = "1.2.0"
    update_status = "已确认新版本，等待停止播放"
    page.evaluate("document.dispatchEvent(new Event('visibilitychange'))")
    expect(start).to_be_visible()
    expect(page.locator("#firmware-install-impact")).to_contain_text("停止当前播放")
    expect(page.locator("#firmware-install-impact")).to_contain_text("自动重启")
    start.click()
    notice = page.locator("#firmware-install-feedback")
    expect(notice).to_have_text("版本已变更，请重试。")
    expect(page.locator("#firmware-install-now input[name=version]")).to_have_value("1.3.0")
    expect(start).to_be_focused()
    start.click()
    expect(notice).to_have_text("已安排更新。")
    expect(page.locator("#firmware-update-state")).to_have_text("正在验证并写入固件")
    expect(start).to_have_count(0)
    expect(manifest).to_have_value(re.compile(r"manifest\.txt$"))
    assert installs == ["1.2.0", "1.3.0"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--channel", help="installed Playwright browser channel such as msedge")
    options = parser.parse_args()
    with sync_playwright() as playwright:
        browser = playwright.chromium.launch(channel=options.channel)
        for check in (check_wifi, check_playback, check_direct_url, check_playlist, check_playlist_without_script,
                      check_tuning_volume, check_firmware_upload, check_firmware_update):
            page = browser.new_page(viewport={"width": 320, "height": 844}, is_mobile=True, has_touch=True,
                                    java_script_enabled=check is not check_playlist_without_script)
            errors = []
            page.on("pageerror", lambda error: errors.append(str(error)))
            check(page)
            assert not errors, errors
            page.close()
        browser.close()
    print("PASS: Wi-Fi, daily playback, tuning volume, direct URL, playlist, signed firmware upload and immediate update workflows, "
          "320 px reflow, 200% text and keyboard focus")


if __name__ == "__main__":
    main()
