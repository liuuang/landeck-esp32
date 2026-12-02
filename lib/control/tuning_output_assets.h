#pragma once

#include <Arduino.h>

namespace LanDeckTuningOutput {

static constexpr char Style[] PROGMEM = R"HTML(<style>
.output-wave{margin:.5rem 0 0;padding-top:.75rem;border-top:1px solid var(--border)}
.output-wave figcaption{font-weight:620}
.output-wave svg{display:block;width:100%;height:clamp(6.75rem,24vw,9rem);margin:.25rem 0}
.output-wave line,.output-wave .wave-line{fill:none;vector-effect:non-scaling-stroke}
.wave-zero{stroke:var(--border)}
.wave-input{stroke:var(--field);stroke-dasharray:4 3}
.wave-gain-area{fill:var(--accent);fill-opacity:.17}
.wave-limit-area{fill:var(--good);fill-opacity:.23}
.wave-gain{stroke:var(--accent);stroke-width:1.65}
.wave-limit{stroke:var(--good);stroke-width:2}
.wave-threshold{stroke:var(--warning);stroke-width:1.2;stroke-dasharray:5 3}
.output-wave:not([data-limited]) .wave-limit-result{visibility:hidden}
.output-wave[data-limited] .wave-gain{stroke-dasharray:3 3}
.output-wave-keys{display:flex;flex-wrap:wrap;gap:.2rem .8rem;color:var(--muted);font-size:.875rem}
.output-wave-keys>span{display:inline-flex;align-items:center;gap:.25rem;white-space:nowrap}
.output-wave-keys>span::before{content:'';inline-size:.85rem;border-top:2px solid var(--key-color)}
.output-wave-keys b{min-inline-size:5ch;font-weight:600;font-variant-numeric:tabular-nums}
.wave-key-input{--key-color:var(--field)}
.wave-key-gain{--key-color:var(--accent)}
.wave-key-limit{--key-color:var(--good)}
.wave-key-threshold{--key-color:var(--warning)}
.output-wave-keys :is(.wave-key-input,.wave-key-threshold)::before{border-top-style:dashed}
</style>)HTML";

static constexpr char Script[] PROGMEM = R"JS(
(() => {
  'use strict';
  const figure = document.querySelector('#tuning-output-wave');
  const form = document.querySelector('#tuning-form');
  if (!figure || !form) return;
  const gain = form.elements.gain;
  const threshold = form.elements.limit;
  if (!gain || !threshold) return;

  figure.innerHTML = '<figcaption>输出示意（音量 100%）</figcaption>' +
    '<svg viewBox="0 0 512 132" preserveAspectRatio="none" role="img" ' +
    'aria-label="满幅示意信号经过增益和限幅后的波形">' +
    '<line class="wave-zero" x1="3" x2="509" y1="66" y2="66"/>' +
    '<path class="wave-gain-area"/><path class="wave-limit-area wave-limit-result"/>' +
    '<path class="wave-line wave-input"/><path class="wave-line wave-gain"/>' +
    '<line class="wave-threshold" x1="3" x2="509"/><line class="wave-threshold" x1="3" x2="509"/>' +
    '<path class="wave-line wave-limit wave-limit-result"/></svg>' +
    '<div class="output-wave-keys">' +
    '<span class="wave-key-input">输入</span>' +
    '<span class="wave-key-gain">增益后 <b></b></span>' +
    '<span class="wave-key-threshold">门限 <b></b></span>' +
    '<span class="wave-key-limit">限幅后 <b></b></span></div>';

  const gainShape = figure.querySelector('.wave-gain');
  const gainArea = figure.querySelector('.wave-gain-area');
  const limitShape = figure.querySelector('.wave-limit');
  const limitArea = figure.querySelector('.wave-limit-area');
  const [upper, lower] = figure.querySelectorAll('.wave-threshold');
  const gainText = figure.querySelector('.wave-key-gain b');
  const thresholdText = figure.querySelector('.wave-key-threshold b');
  const limitText = figure.querySelector('.wave-key-limit b');
  const yFor = sample => 66 - sample * 56;
  const samples = Array.from({length: 97}, (_, i) => {
    const t = i / 96;
    return { x: (3 + t * 506).toFixed(2), y: Math.sin(t * 4 * Math.PI) * (t <= .5 ? 1 : .65) };
  });
  const pathFor = amplitude => samples.map(({x, y}, i) =>
    (i === 0 ? 'M' : 'L') + x + ' ' + yFor(y * amplitude).toFixed(2)).join('');
  const toArea = path => path + 'L509 66H3Z';
  const percentage = value => Math.round(value * 1000) / 10 + '%';
  figure.querySelector('.wave-input').setAttribute('d', pathFor(1));

  function render() {
    if (!gain.validity.valid || !threshold.validity.valid) return;
    const gainScale = Math.pow(10, gain.valueAsNumber / 20);
    const thresholdScale = threshold.valueAsNumber / 100;
    // The limiter scales the whole block according to its loudest sample.
    const outputScale = Math.min(gainScale, thresholdScale);
    const gainPath = pathFor(gainScale);
    const limitedPath = pathFor(outputScale);
    gainShape.setAttribute('d', gainPath);
    gainArea.setAttribute('d', toArea(gainPath));
    limitShape.setAttribute('d', limitedPath);
    limitArea.setAttribute('d', toArea(limitedPath));
    [[upper, thresholdScale], [lower, -thresholdScale]].forEach(([line, level]) => {
      line.setAttribute('y1', yFor(level));
      line.setAttribute('y2', yFor(level));
    });
    gainText.textContent = percentage(gainScale);
    thresholdText.textContent = '±' + percentage(thresholdScale);
    limitText.textContent = percentage(outputScale);
    figure.toggleAttribute('data-limited', outputScale < gainScale);
    figure.hidden = false;
  }

  gain.addEventListener('input', render);
  threshold.addEventListener('input', render);
  render();
})();
)JS";

}  // namespace LanDeckTuningOutput
