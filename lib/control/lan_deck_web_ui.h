#pragma once

#include <Arduino.h>
#include "settings.h"

namespace LanDeckWebUi {
enum class Page { Player, Settings, Tuning, Network, Display, Update, Slaves, Radio, Direct, Playlist, Diagnostics, Other };
enum class Icon { Sliders, Wifi, Play, Device, Chevron };

inline const char* roleLabel(DeviceRole role) {
  switch (role) {
    case DeviceRole::Single: return "单机";
    case DeviceRole::Host: return "多房间主机";
    case DeviceRole::Slave: return "多房间从机";
  }
  return "";
}

inline String escapeHtml(const String& value) {
  String escaped;
  escaped.reserve(value.length());
  for (size_t i = 0; i < value.length(); ++i) {
    switch (value[i]) {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += value[i]; break;
    }
  }
  return escaped;
}

inline void icon(String& html, Icon type) {
  html += F("<svg class='icon' width='20' height='20' viewBox='0 0 24 24' fill='none'"
            " stroke='currentColor' stroke-width='1.75' stroke-linecap='round'"
            " stroke-linejoin='round' aria-hidden='true' focusable='false'>");
  switch (type) {
    case Icon::Sliders:
      html += F("<path d='M4 7h8m4 0h4M4 17h4m4 0h8M12 4v6m-4 4v6'/>");
      break;
    case Icon::Wifi:
      html += F("<path d='M3 9a14 14 0 0 1 18 0m-15 4a9 9 0 0 1 12 0m-9 4a4.5 4.5 0 0 1 6 0'/><circle cx='12' cy='20' r='.7' fill='currentColor' stroke='none'/>");
      break;
    case Icon::Play:
      html += F("<path d='m9 5 10 7-10 7z'/>");
      break;
    case Icon::Device:
      html += F("<rect x='4' y='5' width='16' height='14' rx='3'/><path d='M8 15h.01M12 15h4'/>");
      break;
    case Icon::Chevron:
      html += F("<path d='m9 6 6 6-6 6'/>");
      break;
  }
  html += F("</svg>");
}

inline void tab(String& html, const char* href, const char* label, bool current) {
  html += F("<a href='");
  html += href;
  html += current ? F("' aria-current='page'>") : F("'>");
  html += label;
  html += F("</a>");
}

inline void begin(String& html, const char* title, Page page, bool setup = false,
                  const char* refreshPath = nullptr, bool multiroom = false,
                  const char* deviceName = nullptr, const char* roleName = nullptr) {
  html += F("<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>");
  if (refreshPath) {
    html += F("<meta http-equiv='refresh' content='2;url=");
    html += escapeHtml(refreshPath);
    html += F("'>");
  }
  html += F("<title>LanDeck · ");
  html += escapeHtml(title);
  html += F("</title><style>"
            ":root{font:100%/1.55 system-ui,-apple-system,'PingFang SC','Microsoft YaHei UI',sans-serif;"
            "--paper:#f7f4ee;--surface:#fffcf7;--ink:#242320;--border:#e5ddd1;--field:#998b7b;"
            "--muted:#5d554d;--accent:#a64b35;--accent-soft:#f4e6de;--subtle:#efe9e0;"
            "--good:#2d664d;--good-soft:#e8f1e9;--warning:#795015;--warning-soft:#f8edd6;"
            "--danger:#a42d38;--danger-soft:#fae8e8;color:var(--ink);background:var(--paper)}"
            "*{box-sizing:border-box}html{scrollbar-gutter:stable}body{margin:0}a{color:var(--accent)}"
            ".shell{max-width:74rem;margin:auto;padding:.75rem .9rem 3rem}main,.top{min-width:0}"
            "h1{font-size:1.625rem;font-weight:650;line-height:1.2;margin:1.2rem 0 .95rem;letter-spacing:-.025em}"
            "h2{font-size:1.125rem;font-weight:650;line-height:1.3;margin:0 0 .7rem}"
            "h2 .icon{margin-inline-end:.45rem}p{margin:.4rem 0 .7rem}"
            ".top{border-bottom:1px solid var(--border);padding:.15rem 0 .7rem}"
            ".identity{display:flex;flex-wrap:wrap;align-items:center;gap:.1rem .75rem}"
            ".brand{display:inline-flex;align-items:center;min-height:44px;text-decoration:none;"
            "font-size:1.125rem;font-weight:680;color:var(--ink);letter-spacing:-.015em}"
            ".device-meta{display:flex;flex-wrap:wrap;align-items:baseline;gap:.1rem .5rem;min-width:0}"
            ".device-name{font-weight:600;overflow-wrap:anywhere}.device-role{font-size:.875rem;color:var(--muted)}"
            ".top nav,.actions{display:flex;flex-wrap:wrap;gap:.35rem .55rem;align-items:center}"
            ".top nav a{display:inline-flex;align-items:center;justify-content:center;min-height:44px;min-width:44px;"
            "padding:.25rem .48rem;text-decoration:none;border-radius:.65rem;color:var(--muted);white-space:nowrap}"
            ".top nav a:hover{background:var(--subtle);color:var(--ink)}"
            ".top nav a[aria-current]{background:var(--accent-soft);color:var(--accent);font-weight:650}"
            "section,.card{background:var(--surface);border:1px solid var(--border);border-radius:1rem;"
            "padding:1rem;margin:.8rem 0;min-width:0}"
            ".status-grid{display:grid;grid-template-columns:minmax(0,1fr);gap:.8rem;margin:.8rem 0}"
            ".status-card,.settings-grid>section{margin:0}.status-card h2{display:flex;align-items:center}"
            ".state,.kv,.status,code{overflow-wrap:anywhere}.state{font-size:1rem;margin:0 0 .45rem}"
            ".facts{display:grid;grid-template-columns:max-content minmax(0,1fr);gap:.3rem .75rem;align-items:baseline}"
            ".facts dt,.facts dd{margin:0}.facts>div{display:contents}.facts dd{font-variant-numeric:tabular-nums}"
            ".row{display:flex;align-items:center;justify-content:space-between;gap:.6rem;margin:.55rem 0}"
            ".row>*{min-width:0;overflow-wrap:anywhere}.row input,.row select{flex:1}"
            ".row label{margin:0;min-width:5rem}.row b{white-space:nowrap}"
            ".muted,.kv,small{color:var(--muted)}.small,.kv,small,dt{font-size:.875rem}"
            "label{display:block;margin:.75rem 0}.field-note{display:block;margin-top:.2rem}"
            "[hidden]{display:none!important}.simple{font-size:1.125rem}.simple h1{font-size:1.875rem}"
            ".simple button,.simple .button,.simple input:not([type=checkbox]):not([type=radio]),"
            ".simple select{min-height:48px}"
            ".steps{padding-inline-start:1.45rem}.steps li+li{margin-top:.42rem}"
            ".diagnostic-text{white-space:pre-wrap;overflow-wrap:anywhere;font:inherit}"
            ".skip-link{position:absolute;left:.75rem;top:.75rem;z-index:2;transform:translateY(-150%)}"
            ".skip-link:focus{transform:none}"
            "button,input,select{font:inherit}input:not([type=checkbox]):not([type=radio]),select{"
            "display:block;width:100%;min-height:44px;min-width:0;padding:.5rem .65rem;"
            "border:1px solid var(--field);border-radius:.55rem;background:var(--surface);color:inherit}"
            "input[type=range]{padding:0;accent-color:var(--accent)}"
            "input[type=checkbox],input[type=radio],progress{accent-color:var(--accent)}"
            "button,.button{display:inline-flex;align-items:center;justify-content:center;gap:.45rem;min-height:44px;"
            "min-width:44px;border:1px solid var(--accent);border-radius:.62rem;padding:.4rem .85rem;"
            "background:var(--accent);color:#fff;text-decoration:none;font-weight:620;line-height:1.3}"
            ".secondary{background:var(--surface);border-color:var(--field);color:var(--ink)}"
            "button:hover:not(:disabled),.button:hover{filter:brightness(.94)}"
            "button+button{margin-left:.4rem}.actions button+button{margin-left:0}"
            "button:disabled{opacity:.55}:focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
            ".icon{display:inline-block;width:20px;height:20px;flex:0 0 20px;vertical-align:middle}"
            ".item{border-top:1px solid var(--border);padding:.65rem 0;overflow-wrap:anywhere}"
            ".item p{margin:.1rem 0 .4rem}progress{width:100%}"
            "dl{margin:.72rem 0}dt{color:var(--muted)}dd{margin:0 0 .5rem;overflow-wrap:anywhere}"
            "code{background:var(--subtle);padding:.06rem .25rem;border-radius:.25rem}"
            "summary{min-height:44px;padding-block:.55rem}"
            ".disclosure{border:1px solid var(--field);border-radius:.62rem;overflow:hidden}"
            ".disclosure>summary{display:flex;align-items:center;justify-content:space-between;gap:.65rem;"
            "list-style:none;padding:.45rem .75rem;font-weight:620;cursor:pointer}"
            ".disclosure>summary::-webkit-details-marker{display:none}"
            ".disclosure>summary:hover{background:var(--subtle)}"
            ".disclosure>summary:focus-visible{outline-offset:-3px}"
            ".disclosure[open]>summary{border-bottom:1px solid var(--border)}"
            ".disclosure[open]>summary .icon{transform:rotate(90deg)}"
            ".disclosure-body{padding:.55rem .75rem .75rem}"
            ".confirm-dialog{border:1px solid var(--border);border-radius:1rem;background:var(--surface);"
            "color:var(--ink);width:min(calc(100% - 1.8rem),27rem);padding:1.15rem}"
            ".confirm-dialog:not([open]){display:none}"
            ".confirm-dialog::backdrop{background:rgba(36,35,32,.4)}"
            ".confirm-dialog .actions{justify-content:flex-end;margin-top:1rem}"
            ".confirm-dialog .danger{background:var(--danger);border-color:var(--danger)}"
            "@media(prefers-reduced-motion:no-preference){"
            "@keyframes page-in{from{opacity:.82}to{opacity:1}}main,.confirm-dialog[open]{animation:page-in .14s ease-out}"
            ".disclosure>summary{transition:background-color .14s ease-out}"
            ".disclosure>summary .icon{transition:transform .14s ease-out}}"
            ".status-ok,.status-pending,.status-error{display:inline-block;font-size:.875rem;"
            "line-height:1.35;padding:.16em .52em;border-radius:.45rem}"
            ".status-ok{color:var(--good);background:var(--good-soft)}"
            ".status-pending{color:var(--warning);background:var(--warning-soft)}"
            ".status-error{color:var(--danger);background:var(--danger-soft)}"
            "@media(max-width:480px){.top nav{gap:.22rem}.top nav a{padding-inline:.32rem}}"
            "@media(max-width:360px){.shell{padding-inline:.75rem}}"
            "@media(min-width:800px){.shell{display:grid;grid-template-columns:11rem minmax(0,1fr);"
            "align-items:start;gap:2rem;padding:2rem 1.5rem 4rem}.top{position:sticky;top:1rem;"
            "border:0;border-inline-end:1px solid var(--border);padding-inline-end:1rem}"
            ".identity{display:grid;padding-bottom:.8rem}.top nav{display:grid;gap:.25rem}"
            ".top nav a{justify-content:flex-start;padding-inline:.7rem}"
            "h1{font-size:1.875rem;margin:.2rem 0 1.1rem}.status-grid{grid-template-columns:repeat(2,minmax(0,1fr));gap:1rem}"
            "section,.card{padding:1.15rem}}");
  if (page == Page::Player || page == Page::Direct || page == Page::Playlist) {
    html += F(".player-mode-panel{padding:.4rem}"
              ".player-mode{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,8rem),1fr));gap:.3rem}"
              ".player-mode button{margin:0;padding-inline:.45rem;min-width:0;background:transparent;"
              "border-color:transparent;color:var(--muted);white-space:nowrap}"
              ".player-mode button[aria-pressed=true]{background:var(--accent-soft);"
              "border-color:var(--accent-soft);color:var(--accent)}"
              ".player-transport{display:flex;flex-wrap:wrap;gap:.35rem;width:min(100%,22rem);margin-bottom:.55rem}"
              ".player-transport button{flex:1 1 5rem;margin:0;min-width:0;padding-inline:.24rem;white-space:nowrap}"
              ".player-source-actions{display:flex;flex-wrap:wrap;gap:.55rem;align-items:center}"
              ".player-source-actions .source-save:not([data-visible]){display:none}"
              ".player-feedback{min-block-size:1.35rem;margin:.45rem 0 0;font-size:.875rem}"
              ".playlist-text{display:block;width:100%;min-height:48px;resize:vertical;font:inherit;"
              "padding:.5rem .65rem;border:1px solid var(--field);border-radius:.55rem;"
              "background:var(--surface);color:inherit}"
              "#selected-station{min-width:0;overflow-wrap:anywhere}"
              ".player-volume{display:flex;flex-wrap:wrap;align-items:center;gap:.55rem;margin:.75rem 0}"
              ".player-volume button{margin:0}.player-volume span{min-width:4.5rem;text-align:center}"
              "#playback-state{display:inline-block;font-size:1rem;line-height:1.35;"
              "padding:.16em .52em;border-radius:.45rem}"
              ".player-mode button,.player-transport button,.player-source-actions button,#playback-state,"
              ".player-source-actions .source-save{transition:opacity 140ms ease,background-color 140ms ease,"
              "border-color 140ms ease,color 140ms ease,outline-color 140ms ease}"
              "@media(prefers-reduced-motion:reduce){.player-mode button,.player-transport button,"
              ".player-source-actions button,#playback-state,.player-source-actions .source-save{transition:none}}");
  }
  html += F("</style></head><body>");
  if (!setup) html += F("<a href='#content' class='button skip-link'>跳到主要内容</a>");
  html += F("<div class='shell'><header class='top'><div class='identity'>");
  html += setup ? F("<a class='brand' href='/wifi'>LanDeck</a>") : F("<a class='brand' href='/'>LanDeck</a>");
  if ((deviceName && *deviceName) || (roleName && *roleName)) {
    html += F("<div class='device-meta'>");
    if (deviceName && *deviceName) {
      html += F("<span class='device-name'>");
      html += escapeHtml(deviceName);
      html += F("</span>");
    }
    if (roleName && *roleName) {
      html += F("<span class='device-role'>");
      html += escapeHtml(roleName);
      html += F("</span>");
    }
    html += F("</div>");
  }
  html += F("</div>");
  if (!setup) {
    html += F("<nav aria-label='设备导航'>");
    if (multiroom) {
      tab(html, "/", "播放", page == Page::Player);
      tab(html, "/slaves", "从机", page == Page::Slaves);
    } else {
      tab(html, "/", "日常播放", page == Page::Player);
      tab(html, "/settings", "专业设置", page == Page::Settings);
    }
    html += F("</nav>");
  }
  html += setup || page == Page::Player || page == Page::Playlist
      ? F("</header><main id='content' class='simple'><h1>") : F("</header><main id='content'><h1>");
  html += escapeHtml(title);
  html += F("</h1>");
}

inline void end(String& html) { html += F("</main></div></body></html>"); }

inline void confirmDialog(String& html, const char* id, const char* title, const char* message,
                          const char* action, const char* confirmLabel, const char* fieldName = nullptr,
                          const String& fieldValue = String()) {
  html += F("<dialog class='confirm-dialog' id='");
  html += id;
  html += F("' aria-labelledby='");
  html += id;
  html += F("-title' aria-describedby='");
  html += id;
  html += F("-message'><h2 id='");
  html += id;
  html += F("-title'>");
  html += escapeHtml(title);
  html += F("</h2><p id='");
  html += id;
  html += F("-message'>");
  html += escapeHtml(message);
  html += F("</p><form method='post' action='");
  html += action;
  html += F("' data-confirm-form><input type='hidden' name='confirm' value='yes'>");
  if (fieldName) {
    html += F("<input type='hidden' name='");
    html += fieldName;
    html += F("' value='");
    html += escapeHtml(fieldValue);
    html += F("'>");
  }
  html += F("<div class='actions'><button type='button' class='secondary' data-close-dialog autofocus>取消</button>"
            "<button type='submit' class='danger'>");
  html += escapeHtml(confirmLabel);
  html += F("</button></div></form></dialog>");
}
}  // namespace LanDeckWebUi
