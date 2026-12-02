#pragma once

#include <Arduino.h>

namespace WebAssets {
static constexpr char WifiSetupScript[] PROGMEM = R"LANDECKJS(
(() => {
  'use strict';
  const form = document.getElementById('wifi-connect');
  if (!form) return;
  const status = document.getElementById('wifi-connect-status');
  const scan = document.getElementById('wifi-scan');
  const scanStatus = document.getElementById('wifi-scan-status');
  const manual = document.getElementById('wifi-manual');
  const complete = document.getElementById('wifi-complete');
  const continueLink = document.getElementById('wifi-continue');
  const qrDetails = document.getElementById('wifi-qr');
  const qrFile = document.getElementById('wifi-qr-file');
  const ssid = form.elements.ssid;
  const password = form.elements.password;
  const scanResults = form.elements.found_ssid;
  const placeholder = scanResults.options[0];
  const manualOption = scanResults.querySelector('[data-manual]');
  const submit = form.querySelector('button[type=submit]');
  const scanButton = scan.querySelector('button');
  const reveal = document.getElementById('wifi-show-password');
  const canConnectInline = window.fetch && window.AbortController && window.crypto && window.crypto.getRandomValues;
  const errors = {
    busy: '设备正在连接或扫描，请稍后重试。',
    invalid: '请核对 Wi-Fi 名称和密码。',
    failed: '连接失败，请检查 Wi-Fi 名称、密码或信号。',
    full: '已保存 32 个网络。请先忘记一个不用的网络。',
    'save-failed': '网络已验证，设备保存失败，请重试。',
    missing: '这次连接请求已过期，可以重新提交。',
    auth: '请在另一页重新登录设备后再试。',
    rejected: '设备暂时无法修改网络，请稍后重试。'
  };
  let connecting = false;
  let importing = false;
  let scanning = false;
  let managing = false;
  let decoder;

  function report(message, tone) {
    status.textContent = message;
    status.className = 'status-' + tone;
    status.hidden = false;
  }

  function syncManualInput() {
    manual.hidden = !manualOption.selected;
    ssid.disabled = manual.hidden;
    ssid.required = !manual.hidden;
  }

  function selectManualIfEmpty() {
    if (scanResults.options.length === 2) manualOption.selected = true;
    syncManualInput();
  }

  scanResults.addEventListener('change', () => {
    syncManualInput();
    if (manualOption.selected) ssid.focus();
  });
  syncManualInput();
  reveal.hidden = false;
  reveal.addEventListener('click', () => {
    const shown = password.type === 'password';
    password.type = shown ? 'text' : 'password';
    reveal.setAttribute('aria-pressed', String(shown));
    reveal.textContent = shown ? '隐藏密码' : '显示密码';
  });

  function attemptId() {
    const bytes = new Uint8Array(16);
    window.crypto.getRandomValues(bytes);
    return Array.from(bytes, byte => byte.toString(16).padStart(2, '0')).join('');
  }

  async function request(path, options = {}, timeoutMs = 5500) {
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), timeoutMs);
    try {
      const response = await fetch(path, {
        ...options, cache: 'no-store', credentials: 'same-origin', signal: controller.signal
      });
      if (response.redirected && new URL(response.url).pathname === '/login') {
        return { state: 'auth' };
      }
      if (!(response.headers.get('content-type') || '').startsWith('application/json')) {
        return { state: 'rejected' };
      }
      return await response.json();
    } finally {
      clearTimeout(timeout);
    }
  }

  function reportScan(message, tone) {
    scanStatus.hidden = !message;
    scanStatus.textContent = message;
    scanStatus.className = 'status-' + tone;
  }

  async function scanNetworks(pending = false) {
    if (scanning || connecting || importing || managing) return;
    scanning = true;
    scanButton.disabled = true;
    reportScan('正在查找附近的 Wi-Fi…', 'pending');
    try {
      let result = pending ? {state: 'pending'} : await request('/wifi/scan', {
        method: 'POST', body: new URLSearchParams({inline: '1'})
      });
      const deadline = Date.now() + 20000;
      while (result.state === 'pending' && deadline - Date.now() > 450) {
        await new Promise(resolve => setTimeout(resolve, 450));
        const remaining = deadline - Date.now();
        if (remaining <= 0) break;
        try {
          result = await request('/wifi/status?inline=1&scan=1', {}, Math.min(remaining, 5500));
        } catch {
          // The radio temporarily leaves the hotspot channel during scanning.
        }
      }
      if (result.state !== 'scanned' || !Array.isArray(result.networks)) {
        reportScan(result.message || errors[result.state] || '扫描未完成，请重试或手动输入 Wi-Fi 名称。', 'error');
        selectManualIfEmpty();
        return;
      }
      const selected = scanResults.value;
      const keepManual = manualOption.selected;
      const options = result.networks.map(network =>
        new Option(network.ssid + (network.secure ? '' : '（无需密码）'), network.ssid));
      scanResults.replaceChildren(placeholder, ...options, manualOption);
      if (keepManual || !options.length) manualOption.selected = true;
      else scanResults.value = options.some(option => option.value === selected) ? selected : '';
      syncManualInput();
      reportScan(options.length ? '' : result.message || '没有找到 2.4 GHz Wi-Fi，请重试或手动输入。', 'error');
    } catch {
      reportScan('暂未取得扫描结果，可以重试或手动输入。', 'error');
      selectManualIfEmpty();
    } finally {
      scanning = false;
      scanButton.disabled = false;
    }
  }

  if (window.fetch && window.AbortController) {
    scan.addEventListener('submit', event => {
      event.preventDefault();
      scanNetworks();
    });
    if (scan.hasAttribute('data-pending')) scanNetworks(true);
    else if (scan.hasAttribute('data-auto')) scanNetworks();
  }

  const profiles = document.getElementById('wifi-profiles');
  if (profiles) {
    const forgetForm = document.querySelector('#wifi-forget-one form');
    const profileList = document.getElementById('wifi-profile-list');
    const empty = document.getElementById('wifi-profile-empty');
    const clear = document.getElementById('wifi-clear');
    const setup = document.getElementById('wifi-setup-toggle');
    const setupButton = setup.querySelector('button');
    const feedback = document.getElementById('wifi-action-status');
    const wifiState = document.getElementById('wifi-state');
    const hotspot = document.getElementById('wifi-ap-name');

    profiles.addEventListener('click', event => {
      const forget = event.target.closest('[data-forget-ssid]');
      if (forget) forgetForm.elements.ssid.value = forget.dataset.forgetSsid;
    });

    function actionStatus(message, tone) {
      feedback.textContent = message;
      feedback.className = 'status-' + tone;
    }

    async function waitForSetup() {
      const deadline = Date.now() + 8000;
      while (Date.now() < deadline) {
        await new Promise(resolve => setTimeout(resolve, 450));
        try {
          const result = await request('/wifi/status?inline=1');
          if (result.state !== 'pending') return result.state;
        } catch {
          // The hotspot can interrupt a round trip when its network interface changes.
        }
      }
      return '';
    }

    function showSetup(state) {
      const active = state === 'hotspot' || state === 'provisioning';
      const cancellable = state === 'hotspot';
      setup.action = cancellable ? '/wifi/cancel' : '/wifi/setup';
      setupButton.textContent = cancellable ? '结束配网' : '配网';
      setupButton.disabled = active && !cancellable;
      if (hotspot) hotspot.textContent = active ? hotspot.dataset.name : '未开启';
      if (wifiState) {
        wifiState.textContent = active ? '配网热点已开启' : state === 'online' ? '已连接 Wi-Fi' : 'Wi-Fi 未连接';
        wifiState.className = state === 'online' || cancellable ? 'status-ok' : 'status-pending';
      }
      return active;
    }

    if (window.fetch && window.AbortController) profiles.addEventListener('submit', async event => {
      const action = event.target;
      if (action.matches('form[action="/wifi/connect-saved"]')) {
        if (canConnectInline) {
          event.preventDefault();
          await connectNetwork(action, actionStatus);
        }
        return;
      }
      const changingSetup = action === setup;
      if (!changingSetup && !action.hasAttribute('data-confirm-form')) return;
      event.preventDefault();
      if (managing) return;
      if (connecting || importing || scanning) {
        action.closest('dialog')?.close();
        actionStatus(errors.busy, 'error');
        return;
      }
      const path = action.getAttribute('action');
      const fields = new URLSearchParams(new FormData(action));
      fields.set('inline', '1');
      action.closest('dialog')?.close();
      managing = true;
      if (changingSetup) setupButton.disabled = true;
      actionStatus('正在处理…', 'pending');
      try {
        const result = await request(path, { method: 'POST', body: fields });
        if (result.state === 'removed') {
          const all = path === '/wifi/forget-all';
          if (all) {
            profileList.replaceChildren();
            if (wifiState?.classList.contains('status-ok') && hotspot?.textContent === '未开启') {
              wifiState.textContent = '已连接 Wi-Fi';
            }
          } else {
            const row = Array.from(profileList.querySelectorAll('[data-forget-ssid]'))
              .find(button => button.dataset.forgetSsid === fields.get('ssid'))?.closest('form');
            row?.remove();
          }
          empty.hidden = profileList.childElementCount > 0;
          clear.disabled = !empty.hidden;
          if (all || !profileList.contains(document.activeElement)) {
            const next = clear.disabled ? setupButton : clear;
            if (!next.disabled) next.focus({preventScroll: true});
          }
          actionStatus(all ? '已清除已保存的网络。' : '已忘记此网络。', 'ok');
        } else if (changingSetup && result.state === 'pending') {
          const state = await waitForSetup();
          if (['hotspot', 'provisioning', 'online', 'offline'].includes(state)) {
            const active = showSetup(state);
            if (active === (path === '/wifi/setup')) {
              actionStatus(active ? '配网热点已开启。' : '已结束配网。', 'ok');
            } else {
              actionStatus('热点状态未按请求改变，请查看设备屏幕。', 'error');
            }
          } else {
            setupButton.disabled = false;
            actionStatus(errors[state] || '暂未确认热点状态，请查看设备屏幕。', 'error');
          }
        } else {
          const message = result.state === 'save-failed' ? '设备没有成功保存网络设置，请重试。'
            : result.state === 'missing' ? '未找到此网络，请刷新后重试。'
            : result.state === 'confirmation' ? '请在弹窗中确认后再删除。'
            : errors[result.state] || errors.rejected;
          actionStatus(message, 'error');
          if (changingSetup) setupButton.disabled = false;
        }
      } catch {
        actionStatus('暂未收到操作结果，请刷新后核对。', 'error');
        if (changingSetup) setupButton.disabled = false;
      } finally {
        managing = false;
      }
    });
  }

  async function waitForAttempt(id, accepted, feedback) {
    const deadline = Date.now() + 50000;
    while (Date.now() < deadline) {
      await new Promise(resolve => setTimeout(resolve, 900));
      try {
        const result = await request('/wifi/connection?attempt=' + id);
        if (result.state === 'missing' && !accepted) continue;
        if (result.state !== 'pending') return result;
        accepted = true;
      } catch {
        // An AP channel change or a LAN handoff can interrupt a round trip.
        feedback('暂时连不上设备，正在重新查询。也可查看设备屏幕。', 'pending');
      }
    }
    return null;
  }

  async function connectNetwork(connectionForm, feedback) {
    if (connecting || importing) return;
    if (scanning || managing) {
      feedback(errors.busy, 'pending');
      return;
    }
    const id = attemptId();
    const fields = new URLSearchParams(new FormData(connectionForm));
    fields.set('attempt', id);
    const path = connectionForm.getAttribute('action');
    const actionButton = connectionForm.querySelector('button[type=submit]');
    connecting = true;
    submit.disabled = true;
    actionButton.disabled = true;
    qrFile.disabled = true;
    complete.hidden = true;
    feedback('正在验证 Wi-Fi 连接…', 'pending');
    try {
      let result;
      try {
        result = await request(path, {method: 'POST', body: fields});
      } catch {
        // Find the attempt even if the initial reply was lost.
      }
      const savedMissing = path === '/wifi/connect-saved' && result?.state === 'missing';
      if (!result || result.state === 'pending') {
        result = await waitForAttempt(id, result?.state === 'pending', feedback);
      }
      if (result?.state === 'connected') {
        const validIp = result.ip && /^(?:[0-9]{1,3}\.){3}[0-9]{1,3}$/.test(result.ip);
        if (connectionForm === form) {
          form.reset();
          syncManualInput();
          password.type = 'password';
          reveal.setAttribute('aria-pressed', 'false');
          reveal.textContent = '显示密码';
        }
        feedback('已连接并保存。请查看设备屏幕上的播放地址。', 'ok');
        if (validIp) {
          const network = document.getElementById('wifi-handoff-network');
          network.textContent = result.ssid ? '在手机设置里切回 ' + result.ssid + '。' : '把手机切回同一个 Wi-Fi。';
          continueLink.href = 'http://' + result.ip + '/';
          document.getElementById('wifi-handoff-address').textContent = continueLink.href;
          continueLink.hidden = false;
          complete.hidden = false;
          form.closest('section').hidden = true;
          const heading = complete.querySelector('h2');
          heading.tabIndex = -1;
          heading.focus();
        }
      } else if (savedMissing) {
        feedback('未找到此网络，请刷新后重试。', 'error');
      } else if (result) {
        feedback(errors[result.state] || errors.rejected, 'error');
      } else {
        feedback(connectionForm === form ? '暂未确认连接结果，输入已保留。请查看设备屏幕或重试。'
          : '暂未确认连接结果。请查看设备屏幕或重试。', 'error');
      }
    } finally {
      submit.disabled = false;
      actionButton.disabled = false;
      qrFile.disabled = false;
      connecting = false;
    }
  }

  if (canConnectInline) {
    form.addEventListener('submit', event => {
      event.preventDefault();
      connectNetwork(form, report);
    });
  }

  function wifiShareFields(text) {
    if (!text.startsWith('WIFI:') || !text.endsWith(';;')) return null;
    const fields = Object.create(null);
    let key = '', value = '', separator = false, escaped = false;
    for (const character of text.slice(5)) {
      if (escaped) {
        if (!separator) return null;
        value += character;
        escaped = false;
      } else if (character === '\\') {
        escaped = true;
      } else if (character === ';') {
        if (!key && !separator) break;
        if (!key || !separator || Object.prototype.hasOwnProperty.call(fields, key)) return null;
        fields[key] = value;
        key = '';
        value = '';
        separator = false;
      } else if (character === ':' && !separator) {
        separator = true;
      } else if (separator) {
        value += character;
      } else {
        key += character;
      }
    }
    if (escaped || key || !fields.S) return null;
    const type = (fields.T || 'nopass').toLowerCase();
    if (type === 'nopass' && !fields.P) return { ssid: fields.S, password: '' };
    if (['wpa', 'wpa2', 'wpa3', 'sae'].includes(type) && fields.P) {
      return { ssid: fields.S, password: fields.P };
    }
    return null;
  }

  function loadDecoder() {
    if (!decoder) {
      decoder = new Promise((resolve, reject) => {
        const script = document.createElement('script');
        script.src = '/assets/wifi-qr.js';
        script.onload = () => typeof window.jsQR === 'function' ? resolve(window.jsQR) : reject();
        script.onerror = reject;
        document.head.appendChild(script);
      }).catch(() => {
        decoder = null;
        throw new Error('decoder unavailable');
      });
    }
    return decoder;
  }

  async function pixelsFrom(file) {
    const url = URL.createObjectURL(file);
    try {
      const image = new Image();
      await new Promise((resolve, reject) => {
        image.onload = resolve;
        image.onerror = reject;
        image.src = url;
      });
      const scale = Math.min(1, 1280 / Math.max(image.naturalWidth, image.naturalHeight));
      const canvas = document.createElement('canvas');
      canvas.width = Math.max(1, Math.round(image.naturalWidth * scale));
      canvas.height = Math.max(1, Math.round(image.naturalHeight * scale));
      const context = canvas.getContext('2d');
      context.drawImage(image, 0, 0, canvas.width, canvas.height);
      return context.getImageData(0, 0, canvas.width, canvas.height);
    } finally {
      URL.revokeObjectURL(url);
    }
  }

  if (window.File && window.URL && URL.createObjectURL) {
    qrDetails.hidden = false;
    qrFile.addEventListener('change', async () => {
      const file = qrFile.files[0];
      if (!file || connecting) return;
      qrFile.value = '';
      if (file.size > 12 * 1024 * 1024) {
        report('图片太大，请选择小于 12 MB 的截图。', 'error');
        return;
      }
      qrFile.disabled = true;
      submit.disabled = true;
      importing = true;
      report('正在识别分享码…', 'pending');
      try {
        const [decode, pixels] = await Promise.all([loadDecoder(), pixelsFrom(file)]);
        const result = decode(pixels.data, pixels.width, pixels.height);
        const fields = result && wifiShareFields(result.data);
        if (!fields) {
          report('未识别到可用的 Wi-Fi 分享码，请换张图片或手动输入。', 'error');
          return;
        }
        manualOption.selected = true;
        syncManualInput();
        ssid.value = fields.ssid;
        password.value = fields.password;
        qrDetails.open = false;
        report('已填入网络名称和密码。请核对后连接。', 'ok');
      } catch {
        report('无法读取这张图片，请换张图片或手动输入。', 'error');
      } finally {
        qrFile.disabled = false;
        submit.disabled = false;
        importing = false;
      }
    });
  }
})();
)LANDECKJS";
}  // namespace WebAssets
