#include "control.h"
#include "lan_deck_web_ui.h"
#include "music_playlist.h"
#include <utility>

namespace {
constexpr const char* PlaylistPath = "/playback/playlist";
constexpr const char* FormPrefix = "playlist=";

const char PlaylistScript[] PROGMEM = R"JS(
(() => {
  const form = document.getElementById('playlist-form');
  const file = document.getElementById('playlist-file');
  const text = form.elements.playlist;
  const submit = form.querySelector('button');
  const feedback = document.getElementById('playlist-feedback');
  const limit = Number(text.dataset.maxBytes);
  let busy = false;

  function setBusy(value) {
    busy = value;
    submit.disabled = value;
    file.disabled = value;
    text.readOnly = value;
    if (value) form.setAttribute('aria-busy', 'true');
    else form.removeAttribute('aria-busy');
  }

  function report(message, error = true) {
    feedback.textContent = message;
    feedback.className = error ? 'status-error' : 'muted';
  }

  file.closest('label').hidden = false;
  file.addEventListener('change', async () => {
    const selected = file.files[0];
    if (!selected) return;
    file.value = '';
    if (selected.size > limit) {
      report('歌单文件超过 32 KB。');
      return;
    }
    setBusy(true);
    try {
      text.value = await selected.text();
      report('已读取歌单文件。', false);
    } catch {
      report('无法读取文件，请重新选择或粘贴歌单内容。');
    } finally {
      setBusy(false);
    }
  });

  form.addEventListener('submit', async event => {
    event.preventDefault();
    if (busy) return;
    const body = new Blob([text.value], {type: 'text/plain; charset=utf-8'});
    if (body.size > limit) {
      report('歌单内容超过 32 KB。');
      return;
    }
    setBusy(true);
    report('正在导入…', false);
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 8000);
    try {
      const response = await fetch(form.action + '?async=1', {
        method: 'POST', mode: 'same-origin', body, signal: controller.signal
      });
      if (response.redirected) {
        window.location.assign(response.url);
      } else if (response.ok) {
        window.location.assign('/');
      } else {
        const type = response.headers.get('Content-Type') || '';
        report(type.startsWith('text/plain') ? await response.text() : '无法导入歌单，请重试。');
      }
    } catch {
      report('暂时连不上设备，请重试。');
    } finally {
      clearTimeout(timer);
      setBusy(false);
    }
  });
})();
)JS";

void playlistHeaders(WebServer& server) {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Frame-Options", "DENY");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("Content-Security-Policy",
                    "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'unsafe-inline'; "
                    "form-action 'self'; base-uri 'none'; frame-ancestors 'none'");
}

void showPlaylistPage(WebServer& server, const String& name, DeviceRole role,
                      int status = 200, const char* message = nullptr) {
  using namespace LanDeckWebUi;
  String page;
  begin(page, "导入歌单", Page::Playlist, false, nullptr, false, name.c_str(), roleLabel(role));
  page += F("<section><form id='playlist-form' method='post' action='/playback/playlist' enctype='text/plain'>"
            "<label hidden>歌单文件<input type='file' id='playlist-file' accept='.m3u,.m3u8'></label>"
            "<label>歌单内容<textarea class='playlist-text' name='playlist' rows='5' required "
            "spellcheck='false' autocapitalize='off' aria-describedby='playlist-help' data-max-bytes='");
  page += String(MusicPlaylist::MaxBytes);
  page += F("'></textarea></label><p id='playlist-help' class='kv'>支持 UTF-8 M3U/M3U8 歌单，"
            "或粘贴 HTTP(S) 音频地址，每行一个。上限 32 KB、");
  page += String(MusicPlaylist::MaxTracks);
  page += F(" 首。</p><div class='actions'><button type='submit'>导入并播放</button>"
            "<a href='/' class='button secondary'>返回播放</a></div>"
            "<p id='playlist-feedback' class='");
  page += message ? F("status-error") : F("muted");
  page += F("' role='status'>");
  if (message) page += escapeHtml(message);
  page += F("</p></form></section><script src='/assets/playlist.js' defer></script>");
  end(page);
  server.send(status, "text/html; charset=utf-8", page);
}
}

void ControlPanel::registerPlaylistRoutes() {
  m_server.on("/assets/playlist.js", HTTP_GET, [this]() {
    if (isSetupClient()) { m_server.send(403); return; }
    m_server.sendHeader("X-Content-Type-Options", "nosniff");
    m_server.send_P(200, PSTR("application/javascript; charset=utf-8"), PlaylistScript);
  });
  m_server.on(PlaylistPath, HTTP_GET, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(false)) return;
    playlistHeaders(m_server);
    showPlaylistPage(m_server, m_name, m_role);
  });
  m_server.on(PlaylistPath, HTTP_POST, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(true)) return;
    playlistHeaders(m_server);
    const bool async = m_server.arg("async") == "1";
    const auto reject = [this, async](int status, const char* message) {
      if (async) m_server.send(status, "text/plain; charset=utf-8", message);
      else showPlaylistPage(m_server, m_name, m_role, status, message);
    };
    if (playbackBlocked() || !m_src) {
      reject(409, "播放暂不可用。");
      return;
    }

    String type = m_server.header("Content-Type");
    const int separator = type.indexOf(';');
    if (separator >= 0) type.remove(separator);
    type.trim();
    if (!type.equalsIgnoreCase("text/plain")) {
      reject(415, "请从歌单页面提交内容。");
      return;
    }
    const int bodyIndex = async ? 1 : 0;
    if (m_server.args() != bodyIndex + 1 || m_server.argName(bodyIndex) != "plain" ||
        m_server.clientContentLength() <= 0) {
      reject(400, "请提供歌单内容。");
      return;
    }
    constexpr size_t prefixLength = sizeof("playlist=") - 1;
    constexpr size_t formOverhead = prefixLength + 2;
    if (size_t(m_server.clientContentLength()) > MusicPlaylist::MaxBytes + (async ? 0 : formOverhead)) {
      reject(413, "歌单超过 32 KB。");
      return;
    }
    String text = m_server.arg(bodyIndex);
    if (!async) {
      // The native text/plain form adds the input name and a final CRLF.
      if (!text.startsWith(FormPrefix) || !text.endsWith("\r\n")) {
        reject(400, "请提供歌单内容。");
        return;
      }
      text.remove(text.length() - 2);
      text.remove(0, prefixLength);
    }

    MusicPlaylist::Tracks tracks;
    const auto result = MusicPlaylist::parse(text, String(), tracks);
    if (result == MusicPlaylist::Result::Hls) {
      reject(400, "这是 HLS 流媒体清单，请选择歌曲歌单。");
      return;
    }
    if (result == MusicPlaylist::Result::TooLarge) {
      reject(413, "歌单超出大小或首数限制。");
      return;
    }
    if (result != MusicPlaylist::Result::Ok) {
      reject(400, "歌单需要包含可直接播放的 HTTP(S) 音频地址。");
      return;
    }
    if (!playPlaylist(std::move(tracks))) {
      reject(409, "当前无法开始播放歌单。");
      return;
    }
    if (async) m_server.send(204);
    else {
      m_server.sendHeader("Location", "/", true);
      m_server.send(303);
    }
  });
}
