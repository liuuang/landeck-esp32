#pragma once

#include <Arduino.h>

namespace LanDeckTuningAssets {

static constexpr char Style[] PROGMEM = R"HTML(<style>
.tuning-volume[data-enhanced] input[type=range] {
  --track:linear-gradient(to right,var(--accent) 0 var(--volume,0%),var(--border) var(--volume,0%) 100%);
  appearance:none;-webkit-appearance:none;height:44px;padding:0;border:0;background:transparent;cursor:pointer;
}
.tuning-volume[data-enhanced] input::-webkit-slider-runnable-track{height:.4rem;border-radius:1rem;background:var(--track)}
.tuning-volume[data-enhanced] input::-moz-range-track{height:.4rem;border-radius:1rem;background:var(--track)}
.tuning-volume[data-enhanced] input::-webkit-slider-thumb{
  appearance:none;-webkit-appearance:none;width:1rem;height:1rem;margin-top:-.3rem;
  border:2px solid var(--surface);border-radius:50%;background:var(--accent);
}
.tuning-volume[data-enhanced] input::-moz-range-thumb{
  box-sizing:border-box;width:1rem;height:1rem;border:2px solid var(--surface);
  border-radius:50%;background:var(--accent);
}
.tuning-volume output{flex:0 0 5ch;min-width:5ch;text-align:end;white-space:nowrap;font-variant-numeric:tabular-nums}
#eq-fields[hidden],.tuning-preview[hidden]{display:none}
.eq-chart{height:clamp(13.5rem,44vw,18rem);position:relative}
.eq-chart svg{display:block;width:100%;height:100%;overflow:visible;pointer-events:none}
.eq-chart svg text{font:11px system-ui,sans-serif;fill:var(--muted)}
.eq-grid line{stroke:var(--border)}
.eq-grid .eq-zero{stroke:var(--field)}
.eq-grid .eq-unavailable{fill:var(--subtle);opacity:.65}
.eq-mid-range{fill:var(--accent);fill-opacity:.07;stroke:var(--accent);stroke-opacity:.44;
  stroke-dasharray:4 3}
.eq-mid-area{fill:var(--accent);fill-opacity:.26}
.eq-curve{fill:none;stroke:var(--accent);stroke-width:2.4;stroke-linejoin:round;stroke-linecap:round}
.eq-chart .eq-handle{
  position:absolute;inset:auto;transform:translate(-50%,-50%);padding:0;margin:0;background:transparent;
  width:44px;height:44px;border:0;border-radius:50%;touch-action:none;user-select:none;cursor:ns-resize;
}
.eq-chart .eq-handle[data-band=mid]{cursor:move}
.eq-handle::before{
  content:'';display:block;width:.64rem;height:.64rem;border:2px solid var(--accent);
  border-radius:50%;background:var(--surface);
}
.eq-handle[data-selected]{z-index:1}
.eq-handle[data-selected]::before{background:var(--accent);box-shadow:0 0 0 3px var(--accent-soft)}
.eq-tools{display:flex;flex-wrap:wrap;gap:.25rem .6rem;align-items:center;margin-block:.3rem}
.eq-tools .eq-band{min-width:4rem}
.eq-tools .eq-band[aria-pressed=true]{background:var(--accent-soft);color:var(--accent);border-color:var(--accent)}
.eq-q-slot{display:flex;align-items:center;min-width:min(13rem,100%);min-height:44px;flex:1}
.eq-q-slot label{margin:0;display:grid;grid-template-columns:max-content minmax(0,1fr) 4ch;
  align-items:center;column-gap:.42rem;width:100%;font-size:.875rem}
.eq-q-slot label[hidden]{visibility:hidden}
.eq-q-slot input[type=range]{min-height:44px}
.eq-q-slot output{text-align:end;font-variant-numeric:tabular-nums}
.eq-select{display:flex;align-items:center;min-height:1.5em;margin:.2rem 0;color:var(--muted);
  font-size:.875rem;font-variant-numeric:tabular-nums}
#tuning-feedback{min-height:1.5em;color:var(--muted)}
#tuning-feedback[data-error],#tuning-feedback.status-error{color:var(--danger)}
#tuning-feedback.status-ok{color:var(--good)}
@media(prefers-reduced-motion:no-preference){
  .eq-handle::before,.eq-band{transition:background-color .12s,color .12s,border-color .12s}
}
</style>)HTML";

static constexpr char Script[] PROGMEM = R"JS(
(() => {
  'use strict';
  const form = document.querySelector('#tuning-form');
  if (!form) return;

  const volume = document.querySelector('#volume');
  const volumeRow = volume.closest('.tuning-volume');
  const volumeValue = document.querySelector('#volume-value');
  const feedback = document.querySelector('#tuning-feedback');
  const preview = document.querySelector('#tuning-preview');
  const editor = document.querySelector('#eq-editor');
  const fields = form.elements;
  const tuneKeys = ['bass', 'treble', 'eqHz', 'eqDb', 'eqQ', 'gain', 'limit'];
  let volumeRevision = 0;
  let volumeEdit = '';
  let volumePointer = null;

  const syncVolume = () => {
    volumeRow.style.setProperty('--volume', volume.value + '%');
    volumeValue.value = volume.value + '%';
  };
  volume.addEventListener('input', () => {
    ++volumeRevision;
    volumeEdit = 'input';
    syncVolume();
  });
  syncVolume();
  volumeRow.setAttribute('data-enhanced', '');

  let sampleRate = editor ? Number(editor.dataset.sampleRate) : 44100;
  let repaint = () => {};
  function updateRate(payload) {
    if (payload.sampleRate >= 8000 && payload.sampleRate <= 192000 && sampleRate !== payload.sampleRate) {
      sampleRate = payload.sampleRate;
      repaint();
    }
  }

  function notify(message, error) {
    feedback.textContent = message;
    feedback.classList.remove('status-ok', 'status-error');
    feedback.toggleAttribute('data-error', Boolean(error));
    if (error && error.loginUrl) {
      const link = document.createElement('a');
      link.href = error.loginUrl;
      link.textContent = '重新登录';
      feedback.append(' ', link);
    }
  }

  async function request(url, body) {
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 6500);
    try {
      const response = await fetch(url, {
        method: body ? 'POST' : 'GET', mode: 'same-origin', cache: 'no-store',
        body, signal: controller.signal,
      });
      if (response.redirected) {
        const destination = new URL(response.url);
        if (destination.origin === location.origin && destination.pathname === '/login') {
          const error = new Error('登录已过期。');
          error.loginUrl = response.url;
          throw error;
        }
      }
      const contentType = response.headers.get('Content-Type') || '';
      const payload = contentType.includes('application/json') ? await response.json() : null;
      if (!response.ok || !payload || payload.ok === false) {
        throw new Error(payload && payload.error ? payload.error : '设备未能完成操作，请重试。');
      }
      return payload;
    } catch (error) {
      if (error.name === 'AbortError' || error instanceof TypeError) {
        throw new Error('无法连接设备，请重试。');
      }
      throw error;
    } finally {
      clearTimeout(timeout);
    }
  }

  const owner = preview ? Array.from(crypto.getRandomValues(new Uint8Array(12)),
    byte => byte.toString(16).padStart(2, '0')).join('') : '';
  let queue = Promise.resolve();
  let revision = 0;
  let active = false;
  let applySent = false;
  let leaving = false;
  let saving = false;
  let keepQueued = false;
  let leaseUpdated = 0;
  let statusPending = false;

  function enqueue(task) {
    queue = queue.then(task).catch(error => {
      if (!leaving) notify(error.message, error);
    });
  }

  function displayVolume(payload) {
    if (!Number.isInteger(payload.volumePct) || payload.volumePct < 0 || payload.volumePct > 100) return;
    volume.value = payload.volumePct;
    syncVolume();
  }

  const canRefreshVolume = () => volumePointer === null && !volumeEdit && !saving;

  async function readStatus() {
    if (document.hidden || leaving || statusPending) return;
    statusPending = true;
    const current = volumeRevision;
    const editable = canRefreshVolume();
    try {
      const payload = await request('/tuning/status');
      updateRate(payload);
      if (editable && canRefreshVolume() && current === volumeRevision) displayVolume(payload);
    } catch {
      // Keep the last displayed values while the device is unreachable.
    } finally {
      statusPending = false;
    }
  }

  volume.addEventListener('change', () => {
    const body = new URLSearchParams({vol: volume.value, async: '1'});
    const current = ++volumeRevision;
    volumeEdit = 'commit';
    enqueue(async () => {
      if (leaving || current !== volumeRevision) return;
      try {
        const payload = await request('/playback/volume', body);
        if (!leaving && current === volumeRevision) displayVolume(payload);
      } finally {
        if (current === volumeRevision) {
          volumeEdit = '';
          readStatus();
        }
      }
    });
  });
  volume.addEventListener('pointerdown', event => {
    if (event.isPrimary && event.button === 0) volumePointer = event.pointerId;
  });
  function releaseVolumePointer(event) {
    if (volumePointer !== event.pointerId) return;
    volumePointer = null;
    const current = volumeRevision;
    // A range can release without a change, and a native change can follow pointerup.
    setTimeout(() => {
      if (volumePointer !== null || current !== volumeRevision || volumeEdit !== 'input') return;
      ++volumeRevision;
      volumeEdit = '';
      readStatus();
    }, 0);
  }
  window.addEventListener('pointerup', releaseVolumePointer, true);
  window.addEventListener('pointercancel', releaseVolumePointer, true);

  function previewBody(action) {
    return new URLSearchParams({action, owner});
  }

  async function sendPreview(body) {
    const payload = await request('/tuning/preview', body);
    active = Boolean(payload.active);
    leaseUpdated = Date.now();
    updateRate(payload);
    return active;
  }

  function queuePreview() {
    if (!preview || !preview.checked || leaving) return;
    if (!tuneKeys.every(key => fields[key].value !== '' && fields[key].validity.valid)) return;
    const body = previewBody('apply');
    for (const key of tuneKeys) body.set(key, fields[key].value);
    const current = ++revision;
    enqueue(async () => {
      if (current !== revision || leaving) return;
      applySent = true;
      await sendPreview(body);
      if (current === revision && !leaving) {
        notify(active ? '正在试听' : '试听已结束');
      }
    });
  }

  if (preview) {
    preview.addEventListener('change', () => {
      const current = ++revision;
      if (preview.checked) return;
      enqueue(async () => {
        if (!applySent || leaving) return;
        await sendPreview(previewBody('restore'));
        applySent = false;
        if (current === revision) notify('试听已关闭');
      });
    });
    for (const key of ['gain', 'limit']) fields[key].addEventListener('change', queuePreview);
  }

  form.addEventListener('submit', event => {
    event.preventDefault();
    if (saving) return;
    const body = new URLSearchParams(new FormData(form));
    body.delete('vol');
    body.set('format', 'json');
    const button = form.querySelector('button[type=submit]');
    const current = volumeRevision;
    ++revision;
    saving = true;
    if (button) {
      button.setAttribute('aria-disabled', 'true');
      button.disabled = true;
    }
    enqueue(async () => {
      try {
        if (leaving) return;
        const payload = await request('/tuning', body);
        active = false;
        applySent = false;
        updateRate(payload);
        if (current === volumeRevision) displayVolume(payload);
        notify('已保存');
      } finally {
        saving = false;
        if (button) {
          button.removeAttribute('aria-disabled');
          button.disabled = false;
        }
      }
    });
  });

  function restoreOnLeave() {
    if (!applySent) return;
    const body = previewBody('restore');
    if (!navigator.sendBeacon || !navigator.sendBeacon('/tuning/preview', body)) {
      fetch('/tuning/preview', {method:'POST', mode:'same-origin', body, keepalive:true}).catch(() => {});
    }
  }

  window.addEventListener('pagehide', () => {
    leaving = true;
    ++revision;
    restoreOnLeave();
    // If an apply is still in flight, send restore again if the page gets to finish it.
    if (applySent) queue.then(restoreOnLeave);
  });
  window.addEventListener('pageshow', event => {
    if (!event.persisted) return;
    leaving = false;
    ++volumeRevision;
    volumeEdit = '';
    volumePointer = null;
    active = false;
    applySent = false;
    if (preview) {
      preview.checked = false;
      notify('');
    }
    readStatus();
  });
  if (preview) preview.checked = false;
  if (!editor) {
    setInterval(readStatus, 2000);
    document.addEventListener('visibilitychange', readStatus);
    readStatus();
    return;
  }
)JS" R"JS(

  const minHz = 20;
  const maxHz = 20000;
  const logRange = Math.log(maxHz / minHz);
  const graphDb = 24;
  const rateLimit = Number(editor.dataset.peakRateLimit);
  const bands = [
    {key: 'low', label: '低音', hz: Number(editor.dataset.lowHz), gain: fields.bass},
    {key: 'mid', label: '中频', hz: fields.eqHz, gain: fields.eqDb},
    {key: 'high', label: '高音', hz: Number(editor.dataset.highHz), gain: fields.treble},
  ];
  const gainOf = band => Number(band.gain.value);
  const hzOf = band => typeof band.hz === 'number' ? band.hz : Number(band.hz.value);
  const clamp = (value, min, max) => Math.min(max, Math.max(min, value));
  const assign = (field, value) => {
    field.value = String(clamp(Math.round(value), Number(field.min), Number(field.max)));
  };
  const positionAt = hz => Math.log(hz / minHz) / logRange;
  const freqAt = position => minHz * Math.exp(logRange * position);

  // These are the S=1 RBJ shelf and peak biquads used by Player::updateEq.
  // Coefficients do not need normalization for the magnitude ratio.
  function shelf(gain, hz, high) {
    const A = Math.pow(10, gain / 40);
    const w = 2 * Math.PI * hz / sampleRate;
    const cos = Math.cos(w);
    const beta = Math.sqrt(2 * A) * Math.sin(w);
    const sum = A + 1;
    const diff = A - 1;
    if (high) {
      return [A * (sum + diff * cos + beta), -2 * A * (diff + sum * cos),
        A * (sum + diff * cos - beta), sum - diff * cos + beta,
        2 * (diff - sum * cos), sum - diff * cos - beta];
    }
    return [A * (sum - diff * cos + beta), 2 * A * (diff - sum * cos),
      A * (sum - diff * cos - beta), sum + diff * cos + beta,
      -2 * (diff + sum * cos), sum + diff * cos - beta];
  }

  function peak(gain, hz, q) {
    const A = Math.pow(10, gain / 40);
    const w = 2 * Math.PI * hz / sampleRate;
    const alpha = Math.sin(w) / (2 * q);
    const mid = -2 * Math.cos(w);
    return [1 + alpha * A, mid, 1 - alpha * A, 1 + alpha / A, mid, 1 - alpha / A];
  }

  function peakBandwidth(hz, q) {
    // Half-gain frequencies depend only on center frequency and Q, even as gain approaches 0 dB.
    const center = Math.tan(Math.PI * hz / sampleRate);
    const halfInverseQ = 1 / (2 * q);
    const ratio = Math.hypot(1, halfInverseQ) + halfInverseQ;
    const fromWarped = value => sampleRate * Math.atan(value) / Math.PI;
    return [fromWarped(center / ratio), fromWarped(center * ratio)];
  }

  function responseAt(filters, hz) {
    const w = 2 * Math.PI * hz / sampleRate;
    const cos = Math.cos(w);
    const sin = Math.sin(w);
    const cos2 = 2 * cos * cos - 1;
    const sin2 = 2 * sin * cos;
    function power(a, b, c) {
      return (a + b * cos + c * cos2) ** 2 + (b * sin + c * sin2) ** 2;
    }
    let db = 0;
    for (const [b0, b1, b2, a0, a1, a2] of filters) {
      db += 10 * Math.log10(power(b0, b1, b2) / power(a0, a1, a2));
    }
    return db;
  }

  editor.innerHTML = '<div class="eq-chart"><svg role="img" aria-label="均衡器频响曲线">' +
    '<g class="eq-grid"></g><g class="eq-mid-shading" visibility="hidden" aria-hidden="true">' +
    '<rect class="eq-mid-range"></rect><path class="eq-mid-area"></path></g>' +
    '<path class="eq-curve"></path></svg></div>' +
    '<div class="eq-tools"><div class="actions eq-bands" role="group" aria-label="选择频段"></div>' +
    '<div class="eq-q-slot"><label hidden>带宽（Q）<input type="range" aria-label="带宽 Q" ' +
    'aria-description="Q 越大，带宽越窄。" id="eq-bandwidth"><output for="eq-bandwidth"></output>' +
    '</label></div></div><p class="eq-select"></p>';
  const chart = editor.querySelector('.eq-chart');
  const svg = chart.firstElementChild;
  const grid = svg.querySelector('.eq-grid');
  const midShading = svg.querySelector('.eq-mid-shading');
  const midRange = midShading.querySelector('.eq-mid-range');
  const midArea = midShading.querySelector('.eq-mid-area');
  const curve = svg.querySelector('.eq-curve');
  const bandButtons = editor.querySelector('.eq-bands');
  const bandwidth = editor.querySelector('#eq-bandwidth');
  const bandwidthLabel = bandwidth.closest('label');
  const bandwidthValue = bandwidth.nextElementSibling;
  const selectedValue = editor.querySelector('.eq-select');
  bandwidth.min = fields.eqQ.min;
  bandwidth.max = fields.eqQ.max;
  bandwidth.step = fields.eqQ.step;

  let selected = bands[0];
  let width = 0;
  let height = 0;
  let drawnRate = 0;
  let animation = 0;
  let drag = null;
  let keyboardStart = null;
  const left = 32, right = 17, top = 16, bottom = 25;
  const graphWidth = () => Math.max(1, width - left - right);
  const graphHeight = () => Math.max(1, height - top - bottom);
  const xAt = hz => left + graphWidth() * positionAt(hz);
  const yAt = db => top + graphHeight() * (graphDb - db) / (2 * graphDb);
  const formatHz = hz => hz < 1000 ? hz + ' Hz' :
    (Number((hz / 1000).toFixed(3))) + ' kHz';
  const describe = band => formatHz(hzOf(band)) + ' · ' + gainOf(band) + ' dB';

  function select(band) {
    selected = band;
    for (const option of bands) {
      option.handle.toggleAttribute('data-selected', band === option);
      option.choice.setAttribute('aria-pressed', String(band === option));
    }
    bandwidthLabel.hidden = band.key !== 'mid';
    midShading.setAttribute('visibility', band.key === 'mid' ? 'visible' : 'hidden');
    repaint();
  }

  function drawGrid() {
    const spanX = width - right;
    const spanY = height - bottom;
    const edge = Math.min(maxHz, sampleRate / 2);
    const lines = [];
    svg.setAttribute('viewBox', '0 0 ' + width + ' ' + height);
    if (edge < maxHz) {
      const x = xAt(edge);
      lines.push('<rect class="eq-unavailable" x="' + x + '" y="' + top +
        '" width="' + (spanX - x) + '" height="' + graphHeight() + '"></rect>');
    }
    for (const db of [24, 12, 0, -12, -24]) {
      const y = yAt(db);
      lines.push('<line class="' + (db === 0 ? 'eq-zero' : '') + '" x1="' + left + '" x2="' + spanX +
        '" y1="' + y + '" y2="' + y + '"></line><text x="' + (left - 6) +
        '" y="' + (y + 4) + '" text-anchor="end">' + db + '</text>');
    }
    for (const [hz, label] of [[20, '20'], [50, ''], [100, '100'], [200, ''], [500, ''],
      [1000, '1k'], [2000, ''], [5000, ''], [10000, '10k'], [20000, '20k']]) {
      const x = xAt(hz);
      lines.push('<line x1="' + x + '" x2="' + x + '" y1="' + top + '" y2="' + spanY + '"></line>');
      if (label && (hz !== maxHz || graphWidth() > 265)) {
        lines.push('<text x="' + x + '" y="' + (spanY + 16) +
          '" text-anchor="middle">' + label + '</text>');
      }
    }
    lines.push('<text x="5" y="10">dB</text><text x="' + width +
      '" y="' + (height - 1) + '" text-anchor="end">Hz</text>');
    grid.innerHTML = lines.join('');
  }

  function traceResponse(frequencies, filters) {
    return frequencies.map((hz, i) => (i ? 'L' : 'M') + xAt(hz).toFixed(2) + ',' +
      yAt(clamp(responseAt(filters, hz), -graphDb, graphDb)).toFixed(2)).join('');
  }

  function draw() {
    animation = 0;
    const newWidth = chart.clientWidth;
    const newHeight = chart.clientHeight;
    if (!newWidth || !newHeight) return;
    if (width !== newWidth || height !== newHeight || drawnRate !== sampleRate) {
      width = newWidth;
      height = newHeight;
      drawnRate = sampleRate;
      drawGrid();
    }
    const [low, mid, high] = bands;
    const highHz = high.hz >= sampleRate / 2 ? sampleRate * rateLimit : high.hz;
    const peakHz = Math.min(hzOf(mid), sampleRate * rateLimit);
    const q = Number(fields.eqQ.value);
    const midFilter = gainOf(mid) ? peak(gainOf(mid), peakHz, q) : null;
    const biquads = [];
    if (gainOf(low)) biquads.push(shelf(gainOf(low), low.hz, false));
    if (midFilter) biquads.push(midFilter);
    if (gainOf(high)) biquads.push(shelf(gainOf(high), highHz, true));

    const endpoint = Math.min(maxHz, sampleRate / 2);
    const samples = Math.max(96, Math.min(256, Math.round(graphWidth() / 3)));
    const endPosition = positionAt(endpoint);
    const hzSamples = Array.from({length: samples + 1}, (_, i) => freqAt(i / samples * endPosition));
    hzSamples.push(low.hz, peakHz, highHz);
    if (selected === mid) {
      const [start, end] = peakBandwidth(peakHz, q).map(hz => clamp(hz, minHz, endpoint));
      midRange.setAttribute('x', xAt(start));
      midRange.setAttribute('y', top);
      midRange.setAttribute('width', xAt(end) - xAt(start));
      midRange.setAttribute('height', graphHeight());
      hzSamples.push(start, end);
    }
    hzSamples.sort((a, b) => a - b);
    curve.setAttribute('d', traceResponse(hzSamples, biquads));
    if (selected === mid) {
      midArea.setAttribute('d', midFilter ? traceResponse(hzSamples, [midFilter]) +
        'L' + xAt(endpoint) + ',' + yAt(0) + 'H' + left + 'Z' : '');
    }

    for (const band of bands) {
      band.handle.style.left = xAt(hzOf(band)) + 'px';
      band.handle.style.top = yAt(gainOf(band)) + 'px';
      band.handle.setAttribute('aria-valuenow', gainOf(band));
      band.handle.setAttribute('aria-valuetext', describe(band));
    }
    selectedValue.textContent = selected.label + ' · ' + describe(selected);
    bandwidth.value = fields.eqQ.value;
    bandwidthValue.value = Number(bandwidth.value).toFixed(2);
  }

  repaint = () => {
    if (!animation) animation = requestAnimationFrame(draw);
  };

  function editStamp() {
    return bands.map(band => band.gain.value).join('/') + '/' + fields.eqHz.value + '/' + fields.eqQ.value;
  }

  function endDrag(event, cancel) {
    if (!drag || drag.id !== event.pointerId) return;
    const {band, hz, db, stamp} = drag;
    drag = null;
    if (cancel) {
      band.gain.value = db;
      if (band.key === 'mid') band.hz.value = hz;
      repaint();
    } else if (stamp !== editStamp()) {
      queuePreview();
    }
  }

  function finishKeyboard() {
    if (keyboardStart !== null && keyboardStart !== editStamp()) queuePreview();
    keyboardStart = null;
  }

  for (const band of bands) {
    const handle = document.createElement('button');
    handle.type = 'button';
    handle.className = 'eq-handle';
    handle.dataset.band = band.key;
    handle.setAttribute('role', 'slider');
    handle.setAttribute('aria-label', band.label + (band.key === 'mid' ? '，左右键调频率' : ''));
    handle.setAttribute('aria-valuemin', band.gain.min);
    handle.setAttribute('aria-valuemax', band.gain.max);
    handle.setAttribute('aria-orientation', 'vertical');
    handle.addEventListener('focus', () => select(band));
    handle.addEventListener('pointerdown', event => {
      if (drag || event.button !== 0 || !event.isPrimary) return;
      event.preventDefault();
      handle.focus({preventScroll:true});
      select(band);
      drag = {id: event.pointerId, band, x: event.clientX, y: event.clientY,
        hz: hzOf(band), db: gainOf(band), stamp: editStamp()};
      handle.setPointerCapture(event.pointerId);
    });
    handle.addEventListener('pointermove', event => {
      if (!drag || drag.id !== event.pointerId) return;
      const deltaY = (event.clientY - drag.y) * (2 * graphDb) / graphHeight();
      assign(band.gain, drag.db - deltaY);
      if (band.key === 'mid') {
        const deltaX = (event.clientX - drag.x) / graphWidth();
        assign(band.hz, freqAt(positionAt(drag.hz) + deltaX));
      }
      repaint();
    });
    handle.addEventListener('pointerup', event => endDrag(event, false));
    handle.addEventListener('pointercancel', event => endDrag(event, true));
    handle.addEventListener('lostpointercapture', event => endDrag(event, true));
    handle.addEventListener('keydown', event => {
      const key = event.key;
      const horizontal = key === 'ArrowLeft' || key === 'ArrowRight';
      const vertical = key === 'ArrowDown' || key === 'ArrowUp';
      if ((!horizontal || band.key !== 'mid') && !vertical && key !== 'Home' && key !== 'End') return;
      event.preventDefault();
      if (keyboardStart === null) keyboardStart = editStamp();
      if (horizontal) {
        const factor = Math.pow(2, (key === 'ArrowLeft' ? -1 : 1) * (event.shiftKey ? 1 : 1 / 12));
        assign(band.hz, hzOf(band) * factor);
      } else if (vertical) {
        assign(band.gain, gainOf(band) + (key === 'ArrowDown' ? -1 : 1));
      } else {
        band.gain.value = key === 'Home' ? band.gain.min : band.gain.max;
      }
      repaint();
    });
    handle.addEventListener('keyup', finishKeyboard);
    handle.addEventListener('blur', finishKeyboard);
    chart.append(handle);
    band.handle = handle;

    const choice = document.createElement('button');
    choice.type = 'button';
    choice.className = 'secondary eq-band';
    choice.textContent = band.label;
    choice.addEventListener('click', () => handle.focus({preventScroll:true}));
    bandButtons.append(choice);
    band.choice = choice;
  }

  let bandwidthKeyStart = null;
  const bandwidthKeys = ['ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight', 'Home', 'End', 'PageUp', 'PageDown'];
  function finishBandwidthKey() {
    if (bandwidthKeyStart !== null && bandwidthKeyStart !== bandwidth.value) queuePreview();
    bandwidthKeyStart = null;
  }
  bandwidth.addEventListener('keydown', event => {
    if (bandwidthKeyStart === null && bandwidthKeys.includes(event.key)) bandwidthKeyStart = bandwidth.value;
  });
  bandwidth.addEventListener('keyup', finishBandwidthKey);
  bandwidth.addEventListener('blur', finishBandwidthKey);
  bandwidth.addEventListener('input', () => {
    fields.eqQ.value = bandwidth.value;
    repaint();
  });
  bandwidth.addEventListener('change', () => {
    if (bandwidthKeyStart === null) queuePreview();
  });
  const fallback = document.querySelector('#eq-fields');
  if (fallback) fallback.hidden = true;
  if (preview) preview.closest('label').hidden = false;
  select(bands[0]);
  if ('ResizeObserver' in window) new ResizeObserver(repaint).observe(chart);
  else window.addEventListener('resize', repaint);

  function tick() {
    if (document.hidden || leaving) return;
    readStatus();
    if (!active || !preview.checked || Date.now() - leaseUpdated < 10000 || keepQueued) return;
    keepQueued = true;
    enqueue(async () => {
      try {
        if (active && preview.checked && !leaving) {
          if (!await sendPreview(previewBody('keep'))) {
            applySent = false;
            notify('试听已结束');
          }
        }
      } finally {
        keepQueued = false;
      }
    });
  }
  setInterval(tick, 2000);
  document.addEventListener('visibilitychange', tick);
  tick();
})();
)JS";

}  // namespace LanDeckTuningAssets
