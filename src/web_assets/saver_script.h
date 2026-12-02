#pragma once

#include <Arduino.h>

namespace WebAssets {
static constexpr char SaverScript[] PROGMEM = R"LANDECKJS(
(() => {
  'use strict';
  const catalog = document.getElementById('saver-catalog');
  if (!catalog) return;
  const preview = document.getElementById('saver-preview');
  const caption = document.getElementById('saver-preview-caption');
  const closePreview = document.getElementById('saver-preview-close');
  const canvas = preview.querySelector('canvas');
  const context = canvas.getContext('2d');
  const image = context.createImageData(128, 64);
  const list = catalog.querySelector('.saver-list');
  const saverStatus = document.getElementById('saver-status');
  const settings = document.getElementById('display-settings');
  const settingsStatus = document.getElementById('display-settings-status');
  const deleteDialog = document.getElementById('saver-delete-dialog');
  const deleteForm = deleteDialog.querySelector('form');
  const form = document.getElementById('saver-import');
  const submit = form.querySelector('button[type=submit]');
  const localPreview = document.getElementById('saver-import-preview');
  const fileInput = form.elements.package;
  const status = document.getElementById('saver-import-status');
  const motion = window.matchMedia('(prefers-reduced-motion: reduce)');
  const maxBytes = 96 * 1024;
  let timer;
  let generation = 0;
  let previewRequest;
  let previewOpener;
  let catalogBusy = false;

  function stopPreview() {
    clearTimeout(timer);
    if (previewRequest) previewRequest.abort();
    return ++generation;
  }

  function playPreview(token, draw) {
    if (token !== generation) return;
    const delay = draw();
    if (!motion.matches && delay > 0) timer = setTimeout(() => playPreview(token, draw), delay);
  }

  motion.addEventListener('change', () => {
    if (motion.matches) clearTimeout(timer);
  });

  function pixelFrame(pixels) {
    for (let y = 0; y < 64; y++) {
      for (let x = 0; x < 128; x++) {
        const pixel = (pixels[x + (y >> 3) * 128] & (1 << (y & 7))) ? 255 : 0;
        const index = 4 * (y * 128 + x);
        image.data[index] = image.data[index + 1] = image.data[index + 2] = pixel;
        image.data[index + 3] = 255;
      }
    }
    context.putImageData(image, 0, 0);
  }

  function clear() {
    context.fillStyle = 'black';
    context.fillRect(0, 0, 128, 64);
  }

  function polygon(points) {
    context.beginPath();
    context.moveTo(...points[0]);
    for (let i = 1; i < points.length; i++) context.lineTo(...points[i]);
    context.closePath();
    context.fill();
  }

  function fish() {
    const start = performance.now();
    return () => {
      const time = (performance.now() - start) / 1000;
      const phase = time * Math.PI / 4;
      const travel = Math.sin(phase);
      const direction = Math.cos(phase);
      const size = 0.78 + 0.37 * (1 - travel * travel);
      const bend = Math.sin(time * 3) * 2;
      clear();
      context.save();
      context.translate(Math.round(64 + 40 * travel), Math.round(32 + 3 * Math.sin(2 * phase + 0.6)));
      context.scale(Math.sign(direction) * size * (0.55 + 0.45 * Math.min(1, 4 * Math.abs(direction))), size);
      context.fillStyle = 'white';
      context.beginPath();
      context.ellipse(1, 0, 12, 7, 0, 0, Math.PI * 2);
      context.fill();
      polygon([[-9, 0], [-18, -6 + bend], [-15, bend]]);
      polygon([[-9, 0], [-18, 6 + bend], [-15, bend]]);
      polygon([[3, -5], [-3, -10], [-6, -4]]);
      polygon([[-4, 4], [-6, 8], [2, 5]]);
      context.fillStyle = 'black';
      context.fillRect(8, -3, 2, 2);
      for (let x = -6; x < 5; x++) context.fillRect(x, Math.round(Math.sin(x * 0.7 + time * 2)), 1, 1);
      context.restore();
      const frame = context.getImageData(0, 0, 128, 64);
      for (let i = 0; i < frame.data.length; i += 4) {
        const light = frame.data[i] > 127 ? 255 : 0;
        frame.data[i] = frame.data[i + 1] = frame.data[i + 2] = light;
      }
      context.putImageData(frame, 0, 0);
      return 84;
    };
  }

  function life(seed = crypto.getRandomValues(new Uint32Array(1))[0]) {
    const values = name => canvas.dataset[name].trim().split(' ').map(Number);
    const [delay, radius, firstLifetime, lastLifetime] = values('lifeConfig');
    const initialAges = values('lifeAges');
    const fadeRadii = values('lifeFade');
    const seeds = canvas.dataset.lifeSeeds.trim().split(' ');
    const size = 2 * radius + 1;
    const next = new Uint32Array(size);
    let randomState = seed || 1;

    function random(count) {
      randomState ^= randomState << 13;
      randomState ^= randomState >>> 17;
      randomState ^= randomState << 5;
      return (randomState >>> 0) % count;
    }

    const largeOnRight = random(2) !== 0;
    function spawn(flake, index) {
      const large = index === 0;
      const scale = large ? 2 : 1;
      const left = (large === largeOnRight) ? canvas.width / 2 : 0;
      const top = index === 2 ? canvas.height / 2 : 0;
      const height = large ? canvas.height : canvas.height / 2;
      const xCount = canvas.width / 2 - size * scale - 4 + 1;
      const yCount = height - size * scale - 4 + 1;
      const minX = left + radius * scale + 2;
      let x = minX + random(xCount);
      const y = top + radius * scale + 2 + random(yCount);
      if (x === flake.x && y === flake.y) x = minX + (x - minX + 1) % xCount;
      flake.x = x;
      flake.y = y;
      const lifetimeCount = lastLifetime - firstLifetime + 1;
      let lifetime = firstLifetime + random(lifetimeCount);
      if (lifetime === flake.lifetime) lifetime = firstLifetime + (lifetime - firstLifetime + 1) % lifetimeCount;
      flake.lifetime = lifetime;
      flake.age = 0;
      flake.seed = flake.seed < 0 ? random(seeds.length) : (flake.seed + 1 + random(seeds.length - 1)) % seeds.length;
      flake.rows.fill(0);
      const offsets = seeds[flake.seed];
      for (let i = 0; i < offsets.length; i += 2) {
        const dx = Number(offsets[i]);
        const dy = Number(offsets[i + 1]);
        for (const sx of [-1, 1]) for (const sy of [-1, 1]) {
          flake.rows[radius + sy * dy] |= 1 << (radius + sx * dx);
          flake.rows[radius + sy * dx] |= 1 << (radius + sx * dy);
        }
      }
    }

    function evolve(flake) {
      const rows = flake.rows;
      for (let y = 0; y < size; y++) {
        const above = y > 0 ? rows[y - 1] : 0;
        const current = rows[y];
        const below = y + 1 < size ? rows[y + 1] : 0;
        let ones = 0;
        let twos = 0;
        let fourOrMore = 0;
        for (const neighbor of [above << 1, above, above >>> 1, current << 1,
                                current >>> 1, below << 1, below, below >>> 1]) {
          fourOrMore |= ones & twos & neighbor;
          twos ^= ones & neighbor;
          ones ^= neighbor;
        }
        next[y] = twos & ~fourOrMore & (ones | current) & ((1 << size) - 1);
      }
      rows.set(next);
      flake.age++;
    }

    const flakes = initialAges.map((initialAge, index) => {
      const flake = { seed: -1, x: 0, y: 0, lifetime: 0, rows: new Uint32Array(size), scale: index === 0 ? 2 : 1 };
      spawn(flake, index);
      while (flake.age < initialAge) evolve(flake);
      return flake;
    });
    return () => {
      clear();
      context.fillStyle = 'white';
      for (const { x, y, age, lifetime, rows, scale } of flakes) {
        const visible = age > lifetime ? fadeRadii[age - lifetime - 1] : radius;
        for (let dy = -visible; dy <= visible; dy++) {
          const row = rows[radius + dy];
          if (!row) continue;
          for (let dx = -visible; dx <= visible; dx++) {
            if (row & (1 << (radius + dx))) context.fillRect(x + dx * scale, y + dy * scale, scale, scale);
          }
        }
      }
      let fading = flakes.some(flake => flake.age > flake.lifetime);
      flakes.forEach((flake, index) => {
        if (flake.age < flake.lifetime) {
          evolve(flake);
        } else if (flake.age === flake.lifetime && !fading) {
          flake.age++;
          fading = true;
        } else if (flake.age > flake.lifetime && ++flake.age > flake.lifetime + fadeRadii.length) {
          spawn(flake, index);
          fading = false;
        }
      });
      return delay;
    };
  }

  function parsePackage(text) {
    const lines = text.split('\n').map(line => line.trim()).filter(line => line && !line.startsWith('#'));
    const format = /^type\s*=\s*(frames|rule)$/.exec(lines[2] || '');
    if (lines[0] !== 'LD-OLED 1' || !/^name\s*=\s*\S/.test(lines[1] || '') || !format) {
      throw new Error('无法识别 .oled 文件格式。');
    }
    return { type: format[1], lines: lines.slice(3) };
  }

  function frameAnimation(lines) {
    if (!lines.length || lines.length > 60) throw new Error('逐帧动画需要 1 至 60 帧。');
    const frames = lines.map(line => {
      const match = /^frame\s*=\s*(\d+)\s*,\s*([A-Za-z0-9+/]{1366}==)$/.exec(line);
      if (!match) throw new Error('有一帧的格式不正确。');
      const delay = Number(match[1]);
      const data = atob(match[2]);
      if (delay < 84 || delay > 5000 || data.length !== 1024) throw new Error('有一帧的尺寸或时长不正确。');
      return { delay, data: Uint8Array.from(data, char => char.charCodeAt(0)) };
    });
    let index = 0;
    return () => {
      const frame = frames[index];
      pixelFrame(frame.data);
      index = (index + 1) % frames.length;
      return frames.length === 1 ? 0 : frame.delay;
    };
  }

  function compileExpression(source) {
    if (!source || source.length > 768) throw new Error('规则表达式长度无效。');
    const tokenPattern = /[ \t]*([0-9]+|[A-Za-z_][A-Za-z_0-9]*|&&|\|\||[!=<>]=|[+*/%<>()?,:!\-])/gy;
    const tokens = [];
    while (tokenPattern.lastIndex < source.length) {
      const match = tokenPattern.exec(source);
      if (!match) throw new Error('规则表达式包含无效字符。');
      tokens.push(match[1]);
    }
    let index = 0;
    const fail = () => { throw new Error('规则表达式格式不正确。'); };
    const saturate = value => Math.max(-32768, Math.min(32767, value));
    const field = new Set(['x', 'y', 'width', 'height', 'frame', 'state', 'level']);
    const operations = new Map([
      ['||', [2, (left, right, grid) => +(left(grid) !== 0 || right(grid) !== 0)]],
      ['&&', [3, (left, right, grid) => +(left(grid) !== 0 && right(grid) !== 0)]],
      ['==', [4, (left, right, grid) => +(left(grid) === right(grid))]],
      ['!=', [4, (left, right, grid) => +(left(grid) !== right(grid))]],
      ['<', [5, (left, right, grid) => +(left(grid) < right(grid))]],
      ['<=', [5, (left, right, grid) => +(left(grid) <= right(grid))]],
      ['>', [5, (left, right, grid) => +(left(grid) > right(grid))]],
      ['>=', [5, (left, right, grid) => +(left(grid) >= right(grid))]],
      ['+', [6, (left, right, grid) => saturate(left(grid) + right(grid))]],
      ['-', [6, (left, right, grid) => saturate(left(grid) - right(grid))]],
      ['*', [7, (left, right, grid) => saturate(left(grid) * right(grid))]],
      ['/', [7, (left, right, grid) => {
        const divisor = right(grid);
        return divisor ? saturate(Math.trunc(left(grid) / divisor)) : 0;
      }]],
      ['%', [7, (left, right, grid) => {
        const divisor = right(grid);
        return divisor ? left(grid) % divisor + 0 : 0;
      }]]
    ]);

    function requireToken(token) {
      if (tokens[index++] !== token) fail();
    }

    function integer(limit, signed) {
      let sign = 1;
      if (signed && (tokens[index] === '+' || tokens[index] === '-')) sign = tokens[index++] === '-' ? -1 : 1;
      const token = tokens[index++] || '';
      if (!/^\d+$/.test(token) || Number(token) > limit) fail();
      return sign * Number(token);
    }

    function primary(depth) {
      const token = tokens[index++];
      if (token === '(') {
        const inner = expression(1, depth + 1);
        requireToken(')');
        return inner;
      }
      if (token === '!' || token === '+' || token === '-') {
        if (token === '-' && /^0*32768$/.test(tokens[index] || '')) {
          index++;
          return () => -32768;
        }
        const inner = expression(8, depth + 1);
        if (token === '!') return grid => +!inner(grid);
        return token === '+' ? inner : grid => saturate(-inner(grid));
      }
      if (field.has(token)) return grid => grid[token];
      if (token === 'cell') {
        requireToken('(');
        const dx = integer(8, true);
        requireToken(',');
        const dy = integer(8, true);
        requireToken(')');
        return grid => grid.cell(dx, dy);
      }
      if (token === 'countNeighbors') {
        requireToken('(');
        const state = integer(3, false);
        requireToken(')');
        return grid => grid.countNeighbors(state);
      }
      if (token === 'random') {
        requireToken('(');
        const salt = expression(1, depth + 1);
        requireToken(')');
        return grid => grid.random(salt(grid));
      }
      if (!/^\d+$/.test(token || '') || Number(token) > 32767) fail();
      const value = Number(token);
      return () => value;
    }

    function expression(minimum, depth) {
      if (depth > 16) fail();
      let left = primary(depth);
      for (;;) {
        const token = tokens[index];
        if (token === '?' && minimum === 1) {
          index++;
          const test = left;
          const yes = expression(1, depth + 1);
          requireToken(':');
          const no = expression(1, depth + 1);
          left = grid => test(grid) ? yes(grid) : no(grid);
          continue;
        }
        const op = operations.get(token);
        if (!op || op[0] < minimum) return left;
        index++;
        const previous = left;
        const right = expression(op[0] + 1, depth + 1);
        left = grid => op[1](previous, right, grid);
      }
    }

    const result = expression(1, 0);
    if (index !== tokens.length) fail();
    return result;
  }

  function ruleAnimation(lines) {
    const allowed = new Set(['size', 'edge', 'fps', 'seed', 'init', 'next', 'draw']);
    const fields = new Map();
    for (const line of lines) {
      const split = line.indexOf('=');
      if (split < 0) throw new Error('规则字段格式不正确。');
      const field = line.slice(0, split).trim();
      if (!allowed.has(field) || fields.has(field)) throw new Error('规则字段未知或重复。');
      fields.set(field, line.slice(split + 1).trim());
    }
    const size = fields.get('size');
    const edge = fields.get('edge');
    const rate = Number(fields.get('fps'));
    const seed = Number(fields.get('seed'));
    if ((size !== '64x32' && size !== '32x16') || (edge !== 'wrap' && edge !== 'dead') ||
        !/^\d+$/.test(fields.get('fps')) || !/^\d+$/.test(fields.get('seed')) ||
        !Number.isInteger(rate) || rate < 1 || rate > 10 || !Number.isInteger(seed) || seed < 0 || seed > 32767) {
      throw new Error('规则尺寸、速度、边界或种子无效。');
    }
    const [width, height] = size.split('x').map(Number);
    const scale = 128 / width;
    let grid = new Uint8Array(width * height);
    let buffer = new Uint8Array(width * height);
    const state = { x: 0, y: 0, width, height, frame: 0, state: 0, level: 0 };
    const init = compileExpression(fields.get('init'));
    const evolve = compileExpression(fields.get('next'));
    const draw = compileExpression(fields.get('draw'));
    state.cell = (dx, dy) => {
      let x = state.x + dx;
      let y = state.y + dy;
      if (x < 0 || x >= width || y < 0 || y >= height) {
        if (edge === 'dead') return 0;
        x = (x + width) % width;
        y = (y + height) % height;
      }
      return grid[y * width + x];
    };
    state.countNeighbors = target => {
      let count = 0;
      for (let dy = -1; dy <= 1; dy++) for (let dx = -1; dx <= 1; dx++) {
        if ((dx || dy) && state.cell(dx, dy) === target) count++;
      }
      return count;
    };
    state.random = salt => {
      let value = seed ^ Math.imul(state.x, 0x9e3779b9) ^ Math.imul(state.y, 0x85ebca6b);
      value ^= Math.imul(state.frame, 0xc2b2ae35) ^ Math.imul(salt & 0xffff, 0x27d4eb2d);
      value = Math.imul(value ^ value >>> 16, 0x7feb352d);
      value = Math.imul(value ^ value >>> 15, 0x846ca68b);
      return (value ^ value >>> 16) & 255;
    };

    function visit(visitCell) {
      for (state.y = 0; state.y < height; state.y++) for (state.x = 0; state.x < width; state.x++) {
        const index = state.y * width + state.x;
        state.state = grid[index];
        visitCell(index);
      }
    }

    function update(rule) {
      visit(index => { buffer[index] = Math.min(3, Math.max(0, rule(state))); });
      [grid, buffer] = [buffer, grid];
    }

    update(init);
    return () => {
      clear();
      context.fillStyle = 'white';
      visit(() => {
        if (draw(state)) context.fillRect(state.x * scale, state.y * scale, scale, scale);
      });
      state.frame = (state.frame + 1) & 0x7fff;
      update(evolve);
      return Math.ceil(1000 / rate);
    };
  }

  function beginPreview(button, name) {
    const token = stopPreview();
    previewOpener = button;
    preview.hidden = false;
    clear();
    caption.textContent = name;
    preview.scrollIntoView({ block: 'nearest' });
    return token;
  }

  async function previewSaved(button) {
    const { preview: id, name } = button.dataset;
    const token = beginPreview(button, name);
    if (id === 'fish' || id === 'life') {
      playPreview(token, id === 'fish' ? fish() : life());
      return;
    }
    try {
      previewRequest = new AbortController();
      const options = { cache: 'no-store', signal: previewRequest.signal };
      const reply = await fetch('/display/saver-file?id=' + encodeURIComponent(id), options);
      if (!reply.ok || reply.redirected) throw new Error('无法读取屏保文件。');
      const pkg = parsePackage(await reply.text());
      if (token !== generation) return;
      if (pkg.type === 'frames') {
        playPreview(token, frameAnimation(pkg.lines));
        return;
      }
      try {
        playPreview(token, ruleAnimation(pkg.lines));
        return;
      } catch (error) {
        // Fall back to the firmware raster if the browser cannot animate a rule.
      }
      const snapshot = await fetch('/display/saver-preview?id=' + encodeURIComponent(id), options);
      if (!snapshot.ok || snapshot.redirected) throw new Error('无法读取规则预览。');
      const raster = new Uint8Array(await snapshot.arrayBuffer());
      if (token !== generation) return;
      if (raster.length !== 1024) throw new Error('规则预览尺寸不正确。');
      pixelFrame(raster);
      caption.textContent = name + ' · 初始画面';
    } catch (error) {
      if (token === generation) caption.textContent = error.message || '无法预览屏保。';
    }
  }

  function hidePreview(restoreFocus = false) {
    stopPreview();
    preview.hidden = true;
    if (restoreFocus && previewOpener) previewOpener.focus();
    previewOpener = undefined;
  }

  closePreview.addEventListener('click', () => hidePreview(true));

  catalog.addEventListener('click', event => {
    const deleteButton = event.target.closest('[data-saver-delete]');
    if (deleteButton) {
      if (catalogBusy) event.stopPropagation();
      else deleteForm.elements.namedItem('id').value = deleteButton.dataset.saverDelete;
      return;
    }
    const previewButton = event.target.closest('[data-preview]');
    if (previewButton) previewSaved(previewButton);
  });

  function report(target, message, tone) {
    target.textContent = message;
    target.className = tone ? 'status-' + tone : 'muted';
  }

  async function responseText(reply, expectedStatus, expectedType, fallback) {
    if (reply.redirected) throw new Error('请重新登录设备后再试。');
    const type = reply.headers.get('Content-Type') || '';
    if (reply.status === expectedStatus && type.startsWith(expectedType)) return reply.text();
    if (type.startsWith('text/plain')) throw new Error((await reply.text()) || fallback);
    throw new Error(reply.status === 409 ? '固件更新完成后再试。' : fallback);
  }

  async function submitFields(form, fallback) {
    const body = new URLSearchParams(new FormData(form));
    body.set('async', '1');
    const reply = await fetch(form.action, { method: 'POST', body, cache: 'no-store' });
    return responseText(reply, 200, 'text/plain', fallback);
  }

  settings.addEventListener('submit', async event => {
    event.preventDefault();
    const button = settings.querySelector('button');
    if (button.disabled) return;
    button.disabled = true;
    report(settingsStatus, '正在保存…', 'pending');
    try {
      report(settingsStatus, await submitFields(settings, '屏幕设置保存失败。'), 'ok');
    } catch (error) {
      report(settingsStatus, error.message || '屏幕设置保存失败。', 'error');
    } finally {
      button.disabled = false;
    }
  });

  function setSelected(id) {
    for (const row of list.children) {
      const button = row.querySelector('.saver-select button');
      const selected = row.dataset.saverId === id;
      button.disabled = selected;
      button.classList.toggle('secondary', selected);
      button.textContent = selected ? '使用中' : '使用';
    }
  }

  catalog.addEventListener('submit', async event => {
    const action = event.target;
    const remove = action === deleteForm;
    if (!remove && !action.matches('.saver-select')) return;
    event.preventDefault();
    if (catalogBusy) return;
    const id = action.elements.namedItem('id').value;
    const row = Array.from(list.children).find(item => item.dataset.saverId === id);
    if (!row) return;
    const button = event.submitter || action.querySelector('button:not([type=button])');
    const restoreFocus = document.activeElement === button;
    catalogBusy = true;
    button.disabled = true;
    if (remove) deleteDialog.close();
    const fallback = remove ? '删除屏保失败。' : '切换屏保失败。';
    report(saverStatus, remove ? '正在删除…' : '正在切换…', 'pending');
    try {
      const selected = await submitFields(action, fallback);
      if (remove) {
        const focused = row.contains(document.activeElement);
        const adjacent = row.nextElementSibling || row.previousElementSibling;
        if (previewOpener && row.contains(previewOpener)) hidePreview();
        row.remove();
        if (focused && adjacent) adjacent.querySelector('[data-preview]').focus();
        button.disabled = false;
      } else if (restoreFocus) {
        row.querySelector('[data-preview]').focus();
      }
      setSelected(selected);
      report(saverStatus, remove ? '已删除屏保' : '已切换屏保', 'ok');
    } catch (error) {
      button.disabled = false;
      if (!remove && restoreFocus) button.focus();
      report(saverStatus, error.message || fallback, 'error');
    } finally {
      catalogBusy = false;
    }
  });

  fileInput.addEventListener('change', () => {
    const file = fileInput.files[0];
    submit.disabled = !file || !/\.oled$/i.test(file.name) || !file.size || file.size > maxBytes;
    localPreview.disabled = submit.disabled;
    if (previewOpener === localPreview) hidePreview();
    if (file && submit.disabled) report(status, '请选择 96 KiB 以内的 .oled 文件。', 'error');
    else report(status, '');
  });

  localPreview.addEventListener('click', async () => {
    const file = fileInput.files[0];
    if (!file || localPreview.disabled) return;
    const token = beginPreview(localPreview, file.name);
    try {
      const pkg = parsePackage(await file.text());
      if (token !== generation) return;
      if (pkg.type === 'rule' && file.size > 8 * 1024) throw new Error('规则文件不能超过 8 KiB。');
      playPreview(token, pkg.type === 'frames' ? frameAnimation(pkg.lines) : ruleAnimation(pkg.lines));
    } catch (error) {
      if (token === generation) caption.textContent = error.message || '无法预览屏保。';
    }
  });

  form.addEventListener('submit', async event => {
    event.preventDefault();
    const file = fileInput.files[0];
    if (catalogBusy || submit.disabled || !file) return;
    catalogBusy = true;
    submit.disabled = true;
    localPreview.disabled = true;
    fileInput.disabled = true;
    report(status, '正在导入…', 'pending');
    try {
      const reply = await fetch(form.action, {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-lan-deck-oled' },
        body: file,
        cache: 'no-store'
      });
      const row = await responseText(reply, 201, 'text/html', '导入失败，请稍后重试。');
      list.insertAdjacentHTML('beforeend', row);
      if (previewOpener === localPreview) hidePreview();
      form.reset();
      report(status, '已导入屏保', 'ok');
    } catch (error) {
      report(status, error.message || '导入失败，请稍后重试。', 'error');
    } finally {
      catalogBusy = false;
      fileInput.disabled = false;
      submit.disabled = localPreview.disabled = !fileInput.files.length;
    }
  });
})();
)LANDECKJS";
}
