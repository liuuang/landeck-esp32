#pragma once

#include <Arduino.h>

namespace WebAssets {
static const char DialogScript[] PROGMEM = R"JS(
'use strict';
document.addEventListener('click', event => {
  const trigger = event.target.closest('[data-open-dialog]');
  if (trigger) {
    const dialog = document.getElementById(trigger.dataset.openDialog);
    if (dialog && typeof dialog.showModal === 'function' && !dialog.open) dialog.showModal();
    return;
  }
  const cancel = event.target.closest('[data-close-dialog]');
  if (cancel) cancel.closest('dialog').close();
});
)JS";
}  // namespace WebAssets
