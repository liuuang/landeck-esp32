#include "control.h"

#include <cstring>
#include <memory>
#include <new>

#include "lan_deck_web_ui.h"
#include "radio.h"

namespace {
using LanDeckWebUi::escapeHtml;
using RadioResult = RadioCatalog::Result;
using Station = RadioCatalog::Station;

constexpr unsigned MaxPlaylistBytes = 12 * 1024;

const char RadioPageScript[] PROGMEM = R"JS(
(() => {
  const catalog = document.getElementById('radio-catalog');
  if (!catalog) return;
  const daily = catalog.dataset.daily === 'true';

  async function request(path, options = {}) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 6000);
    try {
      const response = await fetch(path, {...options, signal: controller.signal});
      return {response, text: response.ok && response.status === 204 ? '' : await response.text()};
    } catch {
      throw new Error('暂时连不上设备，请重试。');
    } finally {
      clearTimeout(timer);
    }
  }

  function showLogin(response) {
    if (!response.redirected) return false;
    const destination = new URL(response.url);
    if (destination.origin !== location.origin || destination.pathname !== '/login') return false;
    const section = document.createElement('section');
    const link = document.createElement('a');
    link.className = 'button secondary';
    link.href = daily ? '/login?next=/' : '/login?next=/radio';
    link.textContent = '登录后查看电台';
    section.append(link);
    catalog.replaceChildren(section);
    return true;
  }

  function mount(page) {
    const file = document.getElementById('m3u-file');
    const text = document.getElementById('m3u-text');
    const importStatus = document.getElementById('m3u-status');
    const feedback = document.getElementById('radio-feedback');
    const edit = document.getElementById('radio-edit-start');
    const editForm = document.getElementById('radio-edit-form');
    const remove = document.getElementById('radio-delete-start');
    const confirm = document.getElementById('radio-delete-confirm');
    const sizeLimit = text ? Number(text.dataset.maxBytes) : 0;
    const importInstructions = importStatus?.textContent;
    let acting = false;
    let refreshing = false;
    let refreshingStations = false;
    let refreshStationsPending = false;
    let stateRevision = 0;
    let feedbackTimer;

    function updateSelection() {
      if (daily) return;
      const count = page.querySelectorAll('.radio-check:checked').length;
      edit.hidden = count !== 1;
      remove.hidden = count === 0;
      confirm.disabled = count === 0;
    }

    function announce(message, failed = false) {
      clearTimeout(feedbackTimer);
      feedback.hidden = !message;
      feedback.textContent = message;
      feedback.className = 'radio-feedback ' + (failed ? 'status-error' : 'status-ok');
      if (message && !failed) feedbackTimer = setTimeout(() => { feedback.hidden = true; }, 4500);
    }

    page.addEventListener('change', event => {
      if (event.target.matches('.radio-check')) updateSelection();
    });
    for (const button of page.querySelectorAll('[data-radio-editor]')) {
      button.addEventListener('click', () => {
        if (acting) return;
        const dialog = document.getElementById(button.dataset.radioEditor);
        if (!dialog || typeof dialog.showModal !== 'function') return;
        if (button === edit) {
          const selected = page.querySelectorAll('.radio-check:checked');
          if (selected.length !== 1) return;
          const station = selected[0].closest('.radio-station');
          editForm.elements.id.value = station.dataset.id;
          editForm.elements.name.value = station.querySelector('.radio-name strong').textContent;
          editForm.elements.url.value = station.dataset.url;
          editForm.querySelector('.radio-form-error').textContent = '';
        }
        dialog.showModal();
      });
    }
    for (const button of page.querySelectorAll('[data-radio-close]')) {
      button.addEventListener('click', () => button.closest('dialog').close());
    }

    file?.addEventListener('change', () => {
      const selection = file.files[0];
      if (!selection) return;
      if (selection.size > sizeLimit) {
        importStatus.textContent = '文件超过 12 KB，请先保留要导入的电台。';
        return;
      }
      const reader = new FileReader();
      reader.onload = () => {
        if (file.files[0] !== selection) return;
        text.value = reader.result;
        importStatus.textContent = '已读取文件内容，可以导入。';
      };
      reader.onerror = () => { importStatus.textContent = '无法读取文件，请重选或直接粘贴。'; };
      reader.readAsText(selection);
    });

    async function refreshState() {
      if (catalog.hidden || !page.isConnected || document.hidden || acting || refreshing) return;
      refreshing = true;
      const requestedRevision = stateRevision;
      try {
        const {response, text} = await request('/radio/status?detail=1', {cache: 'no-store'});
        if (showLogin(response) || !response.ok || response.redirected) return;
        const state = JSON.parse(text);
        if (acting || requestedRevision !== stateRevision) return;
        const labels = {
          playing: ['播放中', 'status-ok'],
          connecting: ['连接中', 'status-pending'],
          reconnecting: ['正在重连', 'status-pending'],
          failed: ['连接失败', 'status-error']
        };
        for (const station of page.querySelectorAll('.radio-station')) {
          const current = station.dataset.id === state.selected;
          const badge = station.querySelector('.radio-badge');
          const play = station.querySelector('.radio-play');
          const [label, style] = (current && labels[state.status]) || ['', ''];
          if (badge.textContent !== label) badge.textContent = label;
          badge.className = 'radio-badge ' + style;
          play.setAttribute('aria-disabled', current && state.status === 'playing' ? 'true' : 'false');
        }
      } catch {} finally {
        refreshing = false;
        if (!acting && requestedRevision !== stateRevision) refreshState();
      }
    }

    async function refreshStations() {
      const requestedRevision = stateRevision;
      const {response, text} = await request(daily ? '/radio?fragment=daily-list' : '/radio?fragment=list', {cache: 'no-store'});
      if (showLogin(response)) return false;
      if (!response.ok || response.redirected) throw new Error('列表刷新失败，请刷新页面。');
      const fragment = new DOMParser().parseFromString(text, 'text/html');
      if (requestedRevision !== stateRevision || !page.isConnected) return false;
      const list = fragment.getElementById('radio-stations');
      if (!list) throw new Error('列表刷新失败，请刷新页面。');
      const section = page.querySelector('#radio-stations');
      const rows = section.querySelector('.radio-list');
      const incoming = list.querySelector('.radio-list');
      if (rows && incoming) {
        const newRows = Array.from(incoming.children);
        const ids = new Set(newRows.map(row => row.dataset.id));
        const retained = new Map();
        for (const row of Array.from(rows.children)) {
          if (ids.has(row.dataset.id)) retained.set(row.dataset.id, row);
          else row.remove();
        }
        let position = rows.firstElementChild;
        for (const row of newRows) {
          const existing = retained.get(row.dataset.id);
          if (existing) {
            if (existing.dataset.url !== row.dataset.url) existing.dataset.url = row.dataset.url;
            const name = existing.querySelector('.radio-name strong');
            const updatedName = row.querySelector('.radio-name strong').textContent;
            if (name.textContent !== updatedName) {
              name.textContent = updatedName;
              for (const selector of (daily ? ['.radio-play'] : ['.radio-check', '.radio-play'])) {
                existing.querySelector(selector).setAttribute('aria-label', row.querySelector(selector).getAttribute('aria-label'));
              }
            }
          }
          const desired = existing || row;
          if (desired === position) position = position.nextElementSibling;
          else rows.insertBefore(desired, position);
        }
      } else {
        section.replaceWith(list);
      }
      updateSelection();
      return true;
    }

    async function refreshVisibleStations() {
      if (!refreshStationsPending || refreshingStations || acting || catalog.hidden || !page.isConnected) return;
      refreshStationsPending = false;
      refreshingStations = true;
      try {
        if (!await refreshStations()) refreshStationsPending = true;
      } catch (error) {
        announce(error.message || '列表刷新失败，请刷新页面。', true);
      } finally {
        refreshingStations = false;
        refreshVisibleStations();
      }
    }

    page.addEventListener('submit', async event => {
      const form = event.target;
      if (!form.matches('form[data-radio-action]')) return;
      event.preventDefault();
      if (acting) return;
      const action = form.dataset.radioAction;
      if (action === 'play' && form.querySelector('.radio-play').getAttribute('aria-disabled') === 'true') return;
      if (action === 'import' && new TextEncoder().encode(text.value).length > sizeLimit) {
        importStatus.textContent = '内容超过 12 KB，请先保留要导入的电台。';
        text.focus();
        return;
      }
      if (action === 'delete' && (confirm.disabled || !form.closest('dialog').open)) return;
      const body = new URLSearchParams(new FormData(form));
      const submitter = event.submitter || form.querySelector('button[type=submit][name]');
      if (submitter && submitter.name) body.append(submitter.name, submitter.value);
      body.set('async', '1');
      const errorSlot = form.querySelector('.radio-form-error');
      if (errorSlot) errorSlot.textContent = '';
      acting = true;
      ++stateRevision;
      form.setAttribute('aria-busy', 'true');
      announce('');
      try {
        const {response, text} = await request(form.action, {method: 'POST', mode: 'same-origin', body});
        if (showLogin(response)) return;
        if (!response.ok || response.redirected) {
          const plain = (response.headers.get('content-type') || '').startsWith('text/plain');
          throw new Error((plain && text) || '操作失败，请重试。');
        }
        document.dispatchEvent(new Event('radio-change'));
        if (action === 'play') return;
        form.reset();
        if (action === 'import') importStatus.textContent = importInstructions;
        const dialog = form.closest('dialog');
        if (dialog) dialog.close();
        if (!await refreshStations()) return;
        if (action === 'delete' && !catalog.hidden) {
          const target = page.querySelector('.radio-check') || page.querySelector('[data-radio-editor="radio-add"]');
          target.focus({preventScroll: true});
        }
        const done = {add: '已添加电台', edit: '已保存电台', import: '已导入电台',
          delete: '已删除电台', restore: '内置电台已恢复'};
        announce(done[action]);
      } catch (error) {
        if (errorSlot && (!form.closest('dialog') || form.closest('dialog').open)) {
          errorSlot.textContent = error.message || '连接失败，请重试。';
        } else {
          announce(error.message || '连接失败，请重试。', true);
        }
      } finally {
        form.removeAttribute('aria-busy');
        acting = false;
        refreshVisibleStations();
        refreshState();
      }
    });
    updateSelection();
    setInterval(refreshState, 2500);
    document.addEventListener('visibilitychange', refreshState);
    return () => {
      if (catalog.hidden) {
        for (const dialog of page.querySelectorAll('dialog[open]')) dialog.close();
      } else {
        refreshStationsPending = true;
        refreshVisibleStations();
      }
    };
  }

  let loaded = false;
  let loading = false;
  let wasHidden = catalog.hidden;
  let onVisibilityChange;
  async function loadCatalog() {
    if (catalog.hidden || loaded || loading) return;
    loading = true;
    try {
      const path = daily ? '/radio?fragment=daily' : '/radio?fragment=catalog';
      const {response, text} = await request(path, {mode: 'same-origin', cache: 'no-store'});
      if (showLogin(response)) {
        loaded = true;
        return;
      }
      if (!response.ok || response.redirected) throw new Error();
      const fragment = new DOMParser().parseFromString(text, 'text/html');
      const page = fragment.getElementById('radio-page');
      const style = fragment.getElementById('radio-style');
      if (!page || !style) throw new Error();
      catalog.replaceChildren(style, page);
      onVisibilityChange = mount(page);
      loaded = true;
    } catch {
      const section = document.createElement('section');
      const retry = document.createElement('button');
      retry.type = 'button';
      retry.className = 'secondary';
      retry.textContent = '重试加载电台';
      retry.addEventListener('click', loadCatalog);
      section.append(retry);
      catalog.replaceChildren(section);
    } finally {
      loading = false;
    }
  }
  new MutationObserver(() => {
    if (wasHidden === catalog.hidden) return;
    wasHidden = catalog.hidden;
    if (onVisibilityChange) onVisibilityChange();
    else loadCatalog();
  }).observe(catalog, {attributes: true, attributeFilter: ['hidden']});
  const rendered = catalog.querySelector('#radio-page');
  if (rendered) {
    onVisibilityChange = mount(rendered);
    loaded = true;
  } else loadCatalog();
})();
)JS";

const char* radioStatus(bool radioMode, bool failed, bool reconnecting, const char* state) {
  if (!radioMode) return "phone";
  if (failed) return "failed";
  if (reconnecting) return "reconnecting";
  if (std::strcmp(state, "BUFFERING") == 0) return "connecting";
  if (std::strcmp(state, "PLAYING") == 0) return "playing";
  return "idle";
}

void radioHeaders(WebServer& server) {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Frame-Options", "DENY");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("Content-Security-Policy",
      "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'unsafe-inline'; "
      "form-action 'self'; base-uri 'none'; frame-ancestors 'none'");
}

void redirectRadio(WebServer& server, const char* target) {
  radioHeaders(server);
  server.sendHeader("Location", target, true);
  server.send(303);
}

void radioError(WebServer& server, int status, const char* title, const char* message,
                const char* name, DeviceRole role) {
  String page;
  LanDeckWebUi::begin(page, title, LanDeckWebUi::Page::Radio, false, nullptr, false,
                      name, LanDeckWebUi::roleLabel(role));
  page += F("<section><p>");
  page += escapeHtml(message);
  page += server.arg("return") == "player"
      ? F("</p><a class='button secondary' href='/#radio-catalog'>返回日常播放</a></section>")
      : F("</p><a class='button secondary' href='/radio'>返回电台管理</a></section>");
  LanDeckWebUi::end(page);
  radioHeaders(server);
  server.send(status, "text/html; charset=utf-8", page);
}

const char* resultMessage(RadioResult result) {
  switch (result) {
    case RadioResult::Invalid: return "请检查电台名称或 HTTP(S) 音频地址。";
    case RadioResult::Duplicate: return "列表中已有这个直播地址。";
    case RadioResult::Full: return "自定义电台存储已满，请缩小导入范围或删除旧电台。";
    case RadioResult::StorageError: return "设备未能保存电台，请重试。";
    case RadioResult::Missing: return "电台不存在或无法删除。";
    case RadioResult::Ok: break;
  }
  return "";
}

int resultStatus(RadioResult result) {
  switch (result) {
    case RadioResult::Invalid: return 400;
    case RadioResult::Duplicate:
    case RadioResult::Full: return 409;
    case RadioResult::StorageError: return 500;
    case RadioResult::Missing: return 404;
    case RadioResult::Ok: return 200;
  }
  return 500;
}

bool directStationUrl(const String& url) {
  if (!RadioCatalog::validUrl(url)) return false;
  int end = url.indexOf('?');
  String path = end < 0 ? url : url.substring(0, end);
  path.toLowerCase();
  return !path.endsWith(".m3u") && !path.endsWith(".pls");
}

String m3uName(const String& entry) {
  bool quoted = false;
  for (unsigned i = 0; i < entry.length(); ++i) {
    if (entry[i] == '"') quoted = !quoted;
    if (entry[i] == ',' && !quoted) return entry.substring(i + 1);
  }
  return String();
}

bool containsUrl(const RadioCatalog& catalog, const Station* batch, size_t count, const String& url) {
  for (size_t i = 0; i < count; ++i) {
    if (batch[i].url == url) return true;
  }
  Station stored;
  for (size_t i = 0; i < catalog.count(); ++i) {
    if (catalog.station(i, stored) && stored.url == url) return true;
  }
  return false;
}

RadioResult importPlaylist(RadioCatalog& catalog, const String& playlist, bool& hls) {
  if (playlist.isEmpty() || playlist.length() > MaxPlaylistBytes) return RadioResult::Invalid;
  std::unique_ptr<Station[]> batch(new (std::nothrow) Station[RadioCatalog::MaxCustom]);
  if (!batch) return RadioResult::StorageError;

  const bool hasBom = playlist.startsWith("\xEF\xBB\xBF");
  unsigned start = hasBom ? 3 : 0;
  size_t count = 0;
  bool duplicate = false;
  String name;
  while (start < playlist.length()) {
    const int newline = playlist.indexOf('\n', start);
    const unsigned end = newline < 0 ? playlist.length() : static_cast<unsigned>(newline);
    String line = playlist.substring(start, end);
    line.trim();
    start = end + 1;
    if (line.isEmpty()) continue;
    if (line.startsWith("#EXT-X-")) {
      hls = true;
      return RadioResult::Invalid;
    }
    if (line.startsWith("#EXTINF:")) {
      name = m3uName(line);
      name.trim();
      continue;
    }
    if (line[0] == '#') continue;
    if (!directStationUrl(line)) return RadioResult::Invalid;
    if (containsUrl(catalog, batch.get(), count, line)) {
      duplicate = true;
    } else {
      if (count == RadioCatalog::MaxCustom) return RadioResult::Full;
      batch[count].name = name.isEmpty() ? String("电台 ") + String(count + 1) : name;
      batch[count].url = line;
      ++count;
    }
    name = "";
  }
  if (!count) return duplicate ? RadioResult::Duplicate : RadioResult::Invalid;
  return catalog.add(batch.get(), count);
}

void appendStationList(String& page, const RadioCatalog& catalog, const char* state, bool daily) {
  page += F("<div id='radio-stations'>");
  if (!catalog.count()) {
    page += daily ? F("<p>还没有可播放的电台。<a href='/radio'>打开电台管理</a></p></div>")
                  : F("<p class='muted'>暂无电台，可添加地址或恢复内置电台。</p></div>");
    return;
  }
  page += F("<ul class='radio-list'>");
  Station station;
  for (size_t i = 0; i < catalog.count(); ++i) {
    if (!catalog.station(i, station)) continue;
    const bool selected = station.id == catalog.selectedId();
    const String name = escapeHtml(station.name);
    const String id = escapeHtml(station.id);
    const char* label = "";
    const char* badgeClass = "";
    if (selected && std::strcmp(state, "playing") == 0) {
      label = "播放中";
      badgeClass = "status-ok";
    } else if (selected && std::strcmp(state, "connecting") == 0) {
      label = "连接中";
      badgeClass = "status-pending";
    } else if (selected && std::strcmp(state, "reconnecting") == 0) {
      label = "正在重连";
      badgeClass = "status-pending";
    } else if (selected && std::strcmp(state, "failed") == 0) {
      label = "连接失败";
      badgeClass = "status-error";
    }
    page += F("<li class='item radio-station' data-id='");
    page += id;
    if (!daily) {
      page += F("' data-url='");
      page += escapeHtml(station.url);
    }
    page += F("'><div class='radio-name'><strong>");
    page += name;
    page += F("</strong><span class='radio-badge ");
    page += badgeClass;
    page += F("'>");
    page += label;
    page += F("</span></div>");
    if (!daily) {
      page += F("<label class='radio-check-slot'><input class='radio-check' type='checkbox' "
                "form='radio-delete-form' name='id' value='");
      page += id;
      page += F("' aria-label='选择 ");
      page += name;
      page += F("'></label>");
    }
    page += F("<form method='post' action='/radio/select' data-radio-action='play'>");
    if (daily) page += F("<input type='hidden' name='return' value='player'>");
    page += F("<button class='button secondary radio-play' type='submit' name='id' value='");
    page += id;
    page += F("' aria-label='播放 ");
    page += name;
    page += F("' aria-disabled='");
    page += selected && std::strcmp(state, "playing") == 0 ? "true" : "false";
    page += F("'>播放</button></form></li>");
  }
  page += F("</ul></div>");
}

void beginEditor(String& page, const char* key, const char* title) {
  page += F("<dialog class='radio-editor' id='");
  page += key;
  page += F("' aria-label='");
  page += title;
  page += F("'><section><h2>");
  page += title;
  page += F("</h2>");
}

void endEditor(String& page) {
  page += F("<button class='secondary' type='button' data-radio-close>取消</button>"
            "</div><p class='radio-form-error' role='status'></p></form></section></dialog>");
}

void appendStationFields(String& page) {
  page += F("<label>电台名称<input name='name' maxlength='");
  page += String(RadioCatalog::MaxNameBytes);
  page += F("' required></label><label>直播地址<input type='url' name='url' "
            "placeholder='https://…' maxlength='");
  page += String(RadioCatalog::MaxUrlBytes);
  page += F("' required spellcheck='false' autocapitalize='none'></label>"
            "<p class='kv'>支持 MP3、AAC 和 HLS（.m3u8）的 HTTP(S) 直播地址。</p>");
}

void appendAddForm(String& page) {
  beginEditor(page, "radio-add", "添加电台");
  page += F("<form method='post' action='/radio/add' data-radio-action='add'>");
  appendStationFields(page);
  page += F("<div class='actions'><button type='submit'>添加电台</button>");
  endEditor(page);
}

void appendEditForm(String& page) {
  beginEditor(page, "radio-edit", "编辑电台");
  page += F("<form id='radio-edit-form' method='post' action='/radio/edit' data-radio-action='edit'>"
            "<input type='hidden' name='id'>");
  appendStationFields(page);
  page += F("<div class='actions'><button type='submit'>保存</button>");
  endEditor(page);
}

void appendImportForm(String& page) {
  beginEditor(page, "radio-import", "导入 M3U 电台列表");
  page += F("<form method='post' action='/radio/import' data-radio-action='import'>"
            "<label>选择列表文件<input type='file' id='m3u-file' accept='.m3u,.m3u8,.txt'></label>"
            "<p class='kv' id='m3u-status' aria-live='polite'>选择 UTF-8 文件，或粘贴列表内容。每次最多 12 KB。</p>"
            "<label>列表内容<textarea id='m3u-text' name='playlist' rows='5' required "
            "spellcheck='false' data-max-bytes='");
  page += String(MaxPlaylistBytes);
  page += F("' class='radio-playlist'></textarea></label>"
            "<div class='actions'><button type='submit'>导入电台</button>");
  endEditor(page);
}

void appendRestoreForm(String& page) {
  beginEditor(page, "radio-restore", "恢复内置电台");
  page += F("<p>补回缺少的内置电台，保留现有电台。</p>"
            "<form method='post' action='/radio/restore' data-radio-action='restore'>"
            "<div class='actions'><button type='submit' name='confirm' value='yes'>确认恢复</button>");
  endEditor(page);
}

void appendToolbar(String& page) {
  page += F("<div class='radio-toolbar' role='group' aria-label='电台列表操作'>"
            "<button class='secondary' type='button' data-radio-editor='radio-add'>添加</button>"
            "<button class='secondary' type='button' data-radio-editor='radio-import'>导入</button>"
            "<button class='secondary' type='button' id='radio-edit-start' hidden "
            "data-radio-editor='radio-edit'>编辑</button>"
            "<button class='secondary' type='button' id='radio-delete-start' hidden "
            "data-radio-editor='radio-delete-dialog'>删除</button></div>"
            "<dialog class='confirm-dialog' id='radio-delete-dialog' aria-labelledby='radio-delete-title' "
            "aria-describedby='radio-delete-description'><h2 id='radio-delete-title'>删除电台</h2>"
            "<p id='radio-delete-description'>将从设备中删除勾选的电台。</p>"
            "<form id='radio-delete-form' method='post' action='/radio/delete' data-radio-action='delete'>"
            "<input type='hidden' name='confirm' value='yes'><div class='actions'>"
            "<button class='secondary' type='button' id='radio-delete-cancel' data-radio-close autofocus>取消</button>"
            "<button class='danger' id='radio-delete-confirm' type='submit' disabled>确认删除</button></div>"
            "<p class='radio-form-error' role='status'></p></form></dialog>");
}

const char RadioPageStyle[] PROGMEM =
    "<style id='radio-style'>.radio-toolbar{display:grid;grid-template-columns:max-content max-content 3.25rem max-content;"
    "gap:.4rem;align-items:center;margin-bottom:.7rem}"
    ".radio-toolbar button{margin:0;padding-inline:.55rem;white-space:nowrap}"
    "#radio-edit-start{grid-column:3;grid-row:1}#radio-delete-start{grid-column:4;grid-row:1}"
    "#radio-edit-start[hidden],#radio-delete-start[hidden]{display:none}.radio-footer{margin-top:.7rem}"
    ".radio-list{list-style:none;padding:0;margin:0}"
    ".radio-station{display:grid;grid-template-columns:minmax(0,1fr) 2.75rem auto;"
    "align-items:center;column-gap:.55rem}.radio-name{display:grid;justify-items:start;align-content:center;gap:.15rem}"
    "[data-daily=true] .radio-station{grid-template-columns:minmax(0,1fr) auto}"
    "[data-daily=true] .radio-feedback{position:static;padding:0}"
    ".radio-badge{height:1.5rem;white-space:nowrap}.radio-check-slot{display:grid;place-items:center;"
    "width:2.75rem;min-height:44px;margin:0}.radio-check{width:1.12rem;height:1.12rem}"
    ".radio-play[aria-disabled=true]{opacity:.55}.radio-toolbar button,.radio-play"
    "{transition:opacity .14s,background-color .14s,border-color .14s}"
    ".radio-editor{width:min(34rem,calc(100% - 1.5rem));max-height:calc(100% - 1.5rem);padding:0;"
    "border:1px solid var(--border);border-radius:1rem;background:var(--surface);color:var(--ink)}"
    ".radio-editor::backdrop{background:#24232055}.radio-editor>section{margin:0;border:0}"
    ".radio-playlist{display:block;width:100%;min-height:7rem;padding:.5rem .65rem;font:inherit;color:inherit;"
    "background:var(--surface);border:1px solid var(--field);border-radius:.55rem;resize:vertical}"
    ".radio-form-error{color:var(--danger);margin:.4rem 0 0}.radio-form-error:empty{display:none}"
    ".radio-feedback{position:fixed;inset-inline-end:1rem;bottom:1rem;max-width:min(24rem,calc(100% - 2rem));"
    "margin:0;padding:.65rem .8rem;z-index:1;pointer-events:none}.radio-feedback[hidden]{display:none}"
    "@media(prefers-reduced-motion:reduce){.radio-toolbar button,.radio-play{transition:none}}"
    "</style>";

void appendCatalog(String& page, const RadioCatalog& catalog, const char* state, bool daily) {
  page += FPSTR(RadioPageStyle);
  page += F("<section id='radio-page' aria-labelledby='radio-title'><h2 id='radio-title'>电台列表</h2>");
  page += F("<p id='radio-feedback' class='radio-feedback' role='status' hidden></p>");
  if (daily) {
    appendStationList(page, catalog, state, true);
    page += F("</section>");
    return;
  }
  appendToolbar(page);
  appendAddForm(page);
  appendEditForm(page);
  appendImportForm(page);
  appendStationList(page, catalog, state, false);
  page += F("<div class='actions radio-footer'>"
            "<button type='button' class='secondary' data-radio-editor='radio-restore'>恢复内置电台</button>"
            "<a class='button secondary' href='/radio/export.m3u'>导出 M3U</a></div>");
  appendRestoreForm(page);
  page += F("</section>");
}

bool exportPlaylist(const RadioCatalog& catalog, String& playlist) {
  if (!playlist.concat(F("#EXTM3U\n"))) return false;
  Station station;
  for (size_t i = 0; i < catalog.count(); ++i) {
    // The catalog validates names and URLs before storage, including line breaks.
    if (!catalog.station(i, station) || !playlist.concat(F("#EXTINF:-1,")) ||
        !playlist.concat(station.name) || !playlist.concat('\n') ||
        !playlist.concat(station.url) || !playlist.concat('\n')) return false;
  }
  return true;
}

}

void ControlPanel::registerRadioRoutes() {
  const auto access = [this](bool write) {
    if (isSetupClient()) {
      if (write) m_server.send(403);
      else redirectRadio(m_server, "/wifi");
      return false;
    }
    if (!panelRadioAvailable()) {
      m_server.send(404);
      return false;
    }
    if (!m_authorizeAdmin) {
      m_server.send(503);
      return false;
    }
    return m_authorizeAdmin(write);
  };
  const auto failure = [this](int status, const char* title, const char* message) {
    if (m_server.arg("async") == "1") {
      radioHeaders(m_server);
      m_server.send(status, "text/plain; charset=utf-8", message);
    } else {
      radioError(m_server, status, title, message, m_name.c_str(), m_role);
    }
  };
  const auto success = [this](const char* target) {
    if (m_server.arg("async") == "1") {
      radioHeaders(m_server);
      m_server.send(204);
    } else {
      redirectRadio(m_server, target);
    }
  };
  const auto complete = [failure, success](RadioResult result, const char* target) {
    if (result == RadioResult::Ok) success(target);
    else failure(resultStatus(result), "电台操作未完成", resultMessage(result));
  };

  m_server.on("/radio", HTTP_GET, [this, access]() {
    const String fragment = m_server.arg("fragment");
    if (!access(false)) return;
    const bool daily = fragment == "daily" || fragment == "daily-list";
    String page;
    page.reserve(6500);
    const char* state = radioStatus(panelRadioMode(), panelRadioFailed(), panelRadioReconnecting(),
                                    panelStateLabel());
    if (fragment == "list" || fragment == "daily-list") {
      appendStationList(page, *m_radio, state, daily);
    } else if (fragment == "catalog" || fragment == "daily") {
      appendCatalog(page, *m_radio, state, daily);
    } else {
      using namespace LanDeckWebUi;
      LanDeckWebUi::begin(page, "电台管理", Page::Radio, false, nullptr, false, m_name.c_str(), roleLabel(m_role));
      const String notice = m_server.arg("notice");
      const char* feedback = nullptr;
      if (notice == "added") feedback = "已添加电台";
      else if (notice == "edited") feedback = "已保存电台";
      else if (notice == "imported") feedback = "已导入电台";
      else if (notice == "removed") feedback = "已删除电台";
      else if (notice == "restored") feedback = "内置电台已恢复";
      if (feedback) {
        page += F("<p class='status-ok' role='status'>");
        page += feedback;
        page += F("</p>");
      }
      page += F("<div id='radio-catalog'>");
      appendCatalog(page, *m_radio, state, false);
      page += F("</div><script src='/assets/radio-import.js' defer></script>");
      end(page);
    }
    radioHeaders(m_server);
    m_server.send(200, "text/html; charset=utf-8", page);
  });
  m_server.on("/assets/radio-import.js", HTTP_GET, [this]() {
    if (isSetupClient()) { m_server.send(403); return; }
    radioHeaders(m_server);
    m_server.send_P(200, PSTR("application/javascript; charset=utf-8"), RadioPageScript);
  });
  m_server.on("/radio/export.m3u", HTTP_GET, [this, access, failure]() {
    if (!access(false)) return;
    String playlist;
    if (!exportPlaylist(*m_radio, playlist)) {
      failure(500, "无法导出电台", "设备未能生成电台列表，请稍后重试。");
      return;
    }
    radioHeaders(m_server);
    m_server.sendHeader("Content-Disposition", "attachment; filename=\"LanDeck-radio.m3u\"");
    m_server.send(200, "audio/x-mpegurl; charset=utf-8", playlist);
  });
  m_server.on("/radio/status", HTTP_GET, [this, access]() {
    const String fetchSite = m_server.header("Sec-Fetch-Site");
    if (!fetchSite.isEmpty() && fetchSite != "same-origin") {
      m_server.send(403);
      return;
    }
    if (!access(false)) return;
    radioHeaders(m_server);
    const char* state = radioStatus(panelRadioMode(), panelRadioFailed(), panelRadioReconnecting(), panelStateLabel());
    if (m_server.arg("detail") == "1") {
      const String json = String(F("{\"status\":\"")) + state + F("\",\"selected\":\"") +
                          jsonEscape(m_radio->selectedId()) + F("\"}");
      m_server.send(200, "application/json; charset=utf-8", json);
    } else {
      m_server.send(200, "text/plain; charset=utf-8", state);
    }
  });
  m_server.on("/radio/mode", HTTP_POST, [this, access, failure]() {
    if (!access(true)) return;
    const String mode = m_server.arg("mode");
    if (mode != "phone" && mode != "radio") {
      failure(400, "模式无效", "请选择手机投播或网络电台。");
    } else if (!panelSetRadioMode(mode == "radio")) {
      failure(409, "暂无法切换", "请检查设备网络或稍后重试。");
    } else {
      redirectRadio(m_server, m_server.arg("return") == "player" ? "/" : "/radio");
    }
  });
  m_server.on("/radio/select", HTTP_POST, [this, access, failure, success]() {
    if (!access(true)) return;
    const String id = m_server.arg("id");
    const char* target = m_server.arg("return") == "player" ? "/#radio-catalog" : "/radio";
    if (m_radio->indexOf(id) < 0) {
      failure(404, "找不到电台", "请刷新列表后重新选择。");
    } else if (panelRadioMode() && id == m_radio->selectedId() && !std::strcmp(panelStateLabel(), "PLAYING")) {
      success(target);
    } else if (!panelSelectRadio(id)) {
      failure(409, "暂无法切台", "请检查设备网络或稍后重试。");
    } else {
      success(target);
    }
  });
  m_server.on("/radio/stop", HTTP_POST, [this, access, failure]() {
    if (!access(true)) return;
    if (!panelRadioMode() || !panelStop()) {
      failure(409, "暂无法停止", "请刷新页面查看当前播放状态。");
    } else {
      redirectRadio(m_server, m_server.arg("return") == "player" ? "/" : "/radio");
    }
  });
  m_server.on("/radio/add", HTTP_POST, [this, access, complete]() {
    if (!access(true)) return;
    Station station;
    station.name = m_server.arg("name");
    station.url = m_server.arg("url");
    station.url.trim();
    complete(directStationUrl(station.url) ? m_radio->add(&station, 1) : RadioResult::Invalid,
             "/radio?notice=added");
  });
  m_server.on("/radio/edit", HTTP_POST, [this, access, complete]() {
    if (!access(true)) return;
    const char* target = "/radio?notice=edited";
    const String id = m_server.arg("id");
    const int index = m_radio->indexOf(id);
    if (index < 0) { complete(RadioResult::Missing, target); return; }
    Station current;
    if (!m_radio->station(index, current)) { complete(RadioResult::StorageError, target); return; }

    Station replacement;
    replacement.name = m_server.arg("name");
    replacement.url = m_server.arg("url");
    replacement.url.trim();
    const bool changedUrl = replacement.url != current.url;
    if (changedUrl && !directStationUrl(replacement.url)) { complete(RadioResult::Invalid, target); return; }
    const auto result = m_radio->edit(id, replacement);
    const bool active = m_radioRetryPending || (m_origin == PlaybackOrigin::Radio && !m_userStopped);
    if (result == RadioResult::Ok && changedUrl && !playbackBlocked() && m_radioSelected &&
        active && id == m_radio->selectedId()) {
      requestRadioPlayback();
    }
    complete(result, target);
  });
  m_server.on("/radio/import", HTTP_POST, [this, access, complete, failure]() {
    if (!access(true)) return;
    const String playlist = m_server.arg("playlist");
    if (playlist.length() > MaxPlaylistBytes) {
      failure(413, "电台列表过大", "每次最多导入 12 KB，请先保留要导入的电台。");
      return;
    }
    bool hls = false;
    const auto result = importPlaylist(*m_radio, playlist, hls);
    if (hls) {
      failure(400, "这是单台直播的 HLS 列表", "请把该电台的 .m3u8 直播地址填到「添加电台」。");
    } else {
      complete(result, "/radio?notice=imported");
    }
  });
  m_server.on("/radio/delete", HTTP_POST, [this, access, complete, failure]() {
    if (!access(true)) return;
    const int fields = m_server.args();
    if (fields < 1 || static_cast<size_t>(fields) > RadioCatalog::MaxStations + 2) {
      failure(400, "未选中有效电台", "请选择要删除的电台。");
      return;
    }
    std::unique_ptr<String[]> ids(new (std::nothrow) String[fields]);
    if (!ids) {
      complete(RadioResult::StorageError, "/radio?notice=removed");
      return;
    }
    size_t count = 0;
    bool async = false;
    bool confirmed = false;
    for (int i = 0; i < fields; ++i) {
      if (!async && m_server.argName(i) == "async" && m_server.arg(i) == "1") {
        async = true;
        continue;
      }
      if (!confirmed && m_server.argName(i) == "confirm" && m_server.arg(i) == "yes") {
        confirmed = true;
        continue;
      }
      if (m_server.argName(i) != "id" || (ids[count] = m_server.arg(i)).isEmpty() ||
          ++count > RadioCatalog::MaxStations) {
        failure(400, "未选中有效电台", "请选择要删除的电台。");
        return;
      }
    }
    if (!count) {
      failure(400, "未选中有效电台", "请选择要删除的电台。");
      return;
    }
    if (!confirmed) {
      failure(400, "需要确认", "请先在电台列表中确认删除。");
      return;
    }
    complete(removeRadioStations(ids.get(), count), "/radio?notice=removed");
  });
  m_server.on("/radio/restore", HTTP_POST, [this, access, complete, failure]() {
    if (!access(true)) return;
    if (m_server.arg("confirm") != "yes") {
      failure(400, "需要确认", "请先在电台列表中确认恢复。");
    } else {
      complete(m_radio->restorePresets(), "/radio?notice=restored");
    }
  });
}
