#pragma once

#include <pgmspace.h>

namespace WebAssets {
static const char FirmwareUploadScript[] PROGMEM = R"LANDECKJS(
(() => {
  const form = document.getElementById('firmware-upload');
  if (!form) return;
  const inputs = ['manifest', 'signature', 'firmware'].map(name => form.elements.namedItem(name));
  const submit = form.querySelector('button[type=submit]');
  const progress = document.getElementById('firmware-upload-progress');
  const status = document.getElementById('firmware-upload-status');
  const result = document.getElementById('firmware-upload-result');
  const contentType = 'application/octet-stream';
  let busy = false;

  function report(message, tone) {
    status.textContent = message;
    status.className = tone ? 'status-' + tone : '';
  }

  function selectedFiles() {
    const files = inputs.map(input => input.files[0]);
    const invalid = files.findIndex((file, index) => file &&
      (!file.size || file.size > Number(inputs[index].dataset.maxBytes)));
    if (invalid !== -1) {
      const { fileName, limit } = inputs[invalid].dataset;
      report(`${fileName} 不能为空，大小不能超过 ${limit}。`, 'error');
      return null;
    }
    report('');
    return files.every(Boolean) ? files : null;
  }

  for (const input of inputs) {
    input.addEventListener('change', () => {
      if (!busy) submit.disabled = !selectedFiles();
    });
  }
  submit.disabled = !selectedFiles();

  form.addEventListener('submit', event => {
    event.preventDefault();
    if (busy) return;
    const files = selectedFiles();
    if (!files) return;

    // The first four bytes contain the two metadata lengths in network order.
    const prefix = new DataView(new ArrayBuffer(4));
    prefix.setUint16(0, files[0].size, false);
    prefix.setUint16(2, files[1].size, false);
    const payload = new Blob([prefix.buffer, ...files], { type: contentType });
    busy = true;
    submit.disabled = true;
    for (const input of inputs) input.disabled = true;
    progress.hidden = false;
    progress.value = 0;
    result.hidden = true;
    report('正在上传固件文件…', 'pending');

    function finish(message, accepted = false) {
      report(message, accepted ? 'ok' : 'error');
      progress.hidden = true;
      result.hidden = false;
      if (accepted) {
        form.reset();
      } else {
        busy = false;
        submit.disabled = false;
        for (const input of inputs) input.disabled = false;
      }
    }

    const request = new XMLHttpRequest();
    request.upload.addEventListener('progress', event => {
      progress.value = Math.round(100 * event.loaded / payload.size);
    });
    request.upload.addEventListener('load', () => {
      progress.value = 100;
      report('文件已发送，正在等待设备确认…', 'pending');
    });
    request.addEventListener('load', () => {
      const plainText = (request.getResponseHeader('Content-Type') || '').startsWith('text/plain');
      const response = plainText ? request.responseText : '';
      if (request.status === 202 && plainText) {
        finish(response || '已接收固件更新，请查看更新状态。', true);
      } else if (new URL(request.responseURL || form.action).pathname === '/login') {
        finish('请重新登录设备后再上传。');
      } else {
        finish(response || `设备未接收固件更新（HTTP ${request.status}）。`);
      }
    });
    request.addEventListener('error', () => finish('连接中断，请先查看设备的更新状态再重试。'));
    request.addEventListener('timeout', () => finish('上传超时，请先查看设备的更新状态再重试。'));
    request.addEventListener('abort', () => finish('上传已中断，请查看设备的更新状态。'));
    request.open('POST', form.action);
    request.timeout = 125000;
    request.setRequestHeader('Content-Type', contentType);
    request.send(payload);
  });
})();
)LANDECKJS";
}
