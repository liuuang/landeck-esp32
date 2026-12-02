#include "control.h"
#include "lan_deck_web_ui.h"
#include "player.h"
#include "settings.h"
#include "tuning_assets.h"
#include "tuning_output_assets.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {
using namespace TuningLimits;

constexpr uint32_t PreviewLeaseMs = 30000;
constexpr size_t PreviewOwnerLength = 24;
constexpr int BufferMinMs = 300;
constexpr int BufferMaxMs = 4000;
constexpr int StartMinMs = 150;
constexpr int StartMaxMs = 1000;

void tuningJson(WebServer& server, int code, const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", body);
}

void appendNumber(String& page, const char* label, const char* name, const String& value,
                  const String& min, const String& max, const char* step = "1") {
  page += F("<label>");
  page += label;
  page += F("<input type='number' name='");
  page += name;
  page += F("' min='");
  page += min;
  page += F("' max='");
  page += max;
  page += F("' step='");
  page += step;
  page += F("' value='");
  page += value;
  page += F("' required></label>");
}

template <typename T>
bool readInteger(WebServer& server, const char* name, int min, int max, T& result) {
  const String field = server.arg(name);
  if (field.isEmpty()) return false;
  char* end = nullptr;
  const long value = std::strtol(field.c_str(), &end, 10);
  if (end != field.c_str() + field.length() || value < min || value > max) return false;
  result = static_cast<T>(value);
  return true;
}

bool readQ(WebServer& server, uint16_t& result) {
  const String field = server.arg("eqQ");
  if (field.isEmpty()) return false;
  char* end = nullptr;
  const float scaled = std::strtof(field.c_str(), &end) * 100.0f;
  if (end != field.c_str() + field.length() || !std::isfinite(scaled) ||
      scaled < PeakMinQ100 - 0.001f || scaled > PeakMaxQ100 + 0.001f) return false;
  const long rounded = std::lround(scaled);
  if (std::fabs(scaled - rounded) > 0.001f) return false;
  result = static_cast<uint16_t>(rounded);
  return true;
}

bool readTuning(WebServer& server, TuningParameters& tuning) {
  return readInteger(server, "bass", EqMinDb, EqMaxDb, tuning.bassDb) &&
         readInteger(server, "treble", EqMinDb, EqMaxDb, tuning.trebleDb) &&
         readInteger(server, "eqHz", PeakMinHz, PeakMaxHz, tuning.peakHz) &&
         readInteger(server, "eqDb", EqMinDb, EqMaxDb, tuning.peakDb) &&
         readQ(server, tuning.peakQ100) &&
         readInteger(server, "gain", GainMinDb, GainMaxDb, tuning.gainCeilDb) &&
         readInteger(server, "limit", LimitMinPct, LimitMaxPct, tuning.limitThPct);
}

bool validPreviewOwner(const String& owner) {
  if (owner.length() != PreviewOwnerLength) return false;
  for (size_t i = 0; i < owner.length(); ++i) {
    const char c = owner[i];
    if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) return false;
  }
  return true;
}
}  // namespace

void ControlPanel::registerTuningRoutes() {
  m_server.on("/tuning", HTTP_GET, [this]() {
    if (m_authorizeAdmin && !m_authorizeAdmin(false)) return;
    renderTuningPage(200, m_server.arg("saved") == "1" ? "已保存" : nullptr);
  });
  m_server.on("/tuning", HTTP_POST, [this]() { handleTuningSave(); });
  m_server.on("/tuning/status", HTTP_GET, [this]() { sendTuningStatus(); });
  m_server.on("/tuning/preview", HTTP_POST, [this]() { handleTuningPreview(); });
  m_server.on("/tuning/script", HTTP_GET, [this]() {
    if (m_authorizeAdmin && !m_authorizeAdmin(false)) return;
    m_server.send_P(200, PSTR("application/javascript; charset=utf-8"), LanDeckTuningAssets::Script);
  });
  m_server.on("/tuning/output-script", HTTP_GET, [this]() {
    if (m_authorizeAdmin && !m_authorizeAdmin(false)) return;
    m_server.send_P(200, PSTR("application/javascript; charset=utf-8"), LanDeckTuningOutput::Script);
  });
}

void ControlPanel::renderTuningPage(int status, const char* feedback) {
  using namespace LanDeckWebUi;
  const bool single = m_role == DeviceRole::Single;
  const int volume = panelVolumePct();
  String page;
  page.reserve(single ? 16000 : 14500);
  LanDeckWebUi::begin(page, "调音", Page::Tuning, false, nullptr, false, m_name.c_str(),
                      roleLabel(m_role));
  page += FPSTR(LanDeckTuningAssets::Style);
  if (single) page += FPSTR(LanDeckTuningOutput::Style);
  page += F("<form id='tuning-form' method='post' action='/tuning'><section><h2 id='volume-title'>");
  icon(page, Icon::Sliders);
  page += F("音量</h2><div class='row tuning-volume' style='--volume:");
  page += String(volume);
  page += F("%'><input id='volume' aria-labelledby='volume-title' type='range' name='vol' min='0' max='100' value='");
  page += String(volume);
  page += F("'><output id='volume-value' for='volume'>");
  page += String(volume);
  page += F("%</output></div></section>");

  if (single) {
    const TuningParameters tuning = m_set->tuning();
    page += F("<section><h2>均衡器</h2><div id='eq-editor' data-sample-rate='");
    page += String(tuningSampleRate());
    page += F("' data-low-hz='");
    page += String(BassHz);
    page += F("' data-high-hz='");
    page += String(TrebleHz);
    page += F("' data-peak-rate-limit='");
    page += String(NyquistRatio, 2);
    page += F("'></div><div id='eq-fields' class='status-grid'>");
    const String eqMin(EqMinDb), eqMax(EqMaxDb);
    appendNumber(page, "低音（dB）", "bass", String(tuning.bassDb), eqMin, eqMax);
    appendNumber(page, "高音（dB）", "treble", String(tuning.trebleDb), eqMin, eqMax);
    appendNumber(page, "中频（Hz）", "eqHz", String(tuning.peakHz), String(PeakMinHz), String(PeakMaxHz));
    appendNumber(page, "中频增益（dB）", "eqDb", String(tuning.peakDb), eqMin, eqMax);
    appendNumber(page, "带宽（Q）", "eqQ", String(tuning.peakQ100 / 100.0f, 2),
                 String(PeakMinQ100 / 100.0f, 2), String(PeakMaxQ100 / 100.0f, 2), "0.01");
    page += F("</div><div class='status-grid tuning-output'>");
    appendNumber(page, "满音量增益（dB）", "gain", String(tuning.gainCeilDb), String(GainMinDb), String(GainMaxDb));
    appendNumber(page, "限幅门限（%FS）", "limit", String(tuning.limitThPct), String(LimitMinPct), String(LimitMaxPct));
    page += F("</div><figure id='tuning-output-wave' class='output-wave' hidden></figure></section>");

    const AppSettings& settings = m_set->get();
    page += F("<section><h2>缓冲</h2><div class='status-grid'>");
    appendNumber(page, "目标水位（ms）", "target", String(settings.targetMs),
                 String(std::min<int>(BufferMinMs, settings.targetMs)), String(std::max<int>(BufferMaxMs, settings.targetMs)));
    appendNumber(page, "首声门槛（ms）", "start", String(settings.startMs),
                 String(std::min<int>(StartMinMs, settings.startMs)), String(std::max<int>(StartMaxMs, settings.startMs)));
    page += F("</div><small>重启后生效</small></section>");
  }

  page += F("<div class='actions tuning-actions'><button type='submit'>保存</button>");
  if (single && m_player) {
    page += F("<label class='tuning-preview' for='tuning-preview' hidden>"
              "<input id='tuning-preview' type='checkbox'>试听</label>");
  }
  page += F("</div><p id='tuning-feedback' role='status'");
  if (status >= 400) page += F(" class='status-error'");
  else if (feedback) page += F(" class='status-ok'");
  page += F(">");
  if (feedback) page += escapeHtml(feedback);
  page += F("</p>");

  page += F("</form><script src='/tuning/script' defer></script>");
  if (single) page += F("<script src='/tuning/output-script' defer></script>");
  end(page);
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.sendHeader("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; script-src 'self'; "
                      "connect-src 'self'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'");
  m_server.send(status, "text/html; charset=utf-8", page);
}

void ControlPanel::handleTuningSave() {
  if (m_authorizeAdmin && !m_authorizeAdmin(true)) return;
  const bool json = m_server.arg("format") == "json";
  const auto fail = [&](int code, const char* error) {
    if (json) tuningJson(m_server, code, String(F("{\"ok\":false,\"error\":\"")) + error + F("\"}"));
    else renderTuningPage(code, error);
  };

  const AppSettings& settings = m_set->get();
  uint16_t target = settings.targetMs, start = settings.startMs;
  uint8_t volume = panelVolumePct();
  TuningParameters tuning = m_set->tuning();
  if (m_server.hasArg("vol") && !readInteger(m_server, "vol", 0, 100, volume)) {
    fail(400, "音量必须在 0–100% 之间。");
    return;
  }
  if (m_role == DeviceRole::Single &&
      (!readTuning(m_server, tuning) ||
       !readInteger(m_server, "target", std::min<int>(BufferMinMs, target), std::max<int>(BufferMaxMs, target), target) ||
       !readInteger(m_server, "start", std::min<int>(StartMinMs, start), std::max<int>(StartMaxMs, start), start))) {
    fail(400, "请检查调音和缓冲数值的范围。");
    return;
  }
  if (!Settings::validBufferWatermarks(target, start)) {
    fail(400, "目标水位至少比首声门槛高 100 毫秒。");
    return;
  }
  if (!m_set->saveAudio(volume, tuning, target, start)) {
    fail(500, "设备未能保存调音，请重试。");
    return;
  }

  m_tuningPreviewOwner[0] = '\0';
  m_volSavePending = false;
  applySettingsToRuntime();
  if (json) {
    tuningJson(m_server, 200, String(F("{\"ok\":true,\"sampleRate\":")) + tuningSampleRate() +
               F(",\"volumePct\":") + panelVolumePct() + '}');
  } else {
    m_server.sendHeader("Location", "/tuning?saved=1", true);
    m_server.send(303, "text/plain", "");
  }
}

uint32_t ControlPanel::tuningSampleRate() const {
  return m_player ? m_player->sampleRate() : 44100;
}

void ControlPanel::sendTuningStatus() {
  if (m_authorizeAdmin && !m_authorizeAdmin(false)) return;
  tuningJson(m_server, 200, String(F("{\"sampleRate\":")) + tuningSampleRate() +
             F(",\"volumePct\":") + panelVolumePct() + '}');
}

void ControlPanel::clearTuningPreview() {
  m_tuningPreviewOwner[0] = '\0';
  if (m_player) m_player->setTuning(m_set->tuning());
}

void ControlPanel::expireTuningPreview() {
  if (m_tuningPreviewOwner[0] && millis() - m_tuningPreviewAt >= PreviewLeaseMs) clearTuningPreview();
}

void ControlPanel::handleTuningPreview() {
  if (m_authorizeAdmin && !m_authorizeAdmin(true)) return;
  if (!m_player) {
    tuningJson(m_server, 409, F("{\"ok\":false,\"error\":\"当前设备无法试听。\"}"));
    return;
  }
  const String action = m_server.arg("action");
  const String owner = m_server.arg("owner");
  if (!validPreviewOwner(owner) || (action != "apply" && action != "keep" && action != "restore")) {
    tuningJson(m_server, 400, F("{\"ok\":false,\"error\":\"试听请求无效。\"}"));
    return;
  }

  expireTuningPreview();
  if (action == "apply") {
    TuningParameters tuning;
    if (!readTuning(m_server, tuning)) {
      tuningJson(m_server, 400, F("{\"ok\":false,\"error\":\"请检查调音数值的范围。\"}"));
      return;
    }
    std::memcpy(m_tuningPreviewOwner, owner.c_str(), sizeof(m_tuningPreviewOwner));
    m_tuningPreviewAt = millis();
    m_player->setTuning(tuning);
  } else if (owner == m_tuningPreviewOwner) {
    if (action == "restore") clearTuningPreview();
    else m_tuningPreviewAt = millis();
  }
  const char* active = owner == m_tuningPreviewOwner ? "true" : "false";
  tuningJson(m_server, 200, String(F("{\"ok\":true,\"active\":")) + active +
            F(",\"sampleRate\":") + tuningSampleRate() + '}');
}
