// This module also runs inside Pulse Weaver's isolated custom-code document.
(() => {
  const root = document.getElementById('astra-frame');
  if (!root) throw Error('Missing Astra HTML');
  const get = selector => root.querySelector(selector);
  const options = typeof Overlay !== 'undefined' ? Overlay.data || {} : {};
  const text = (selector, key) => {
    if (typeof options[key] === 'string') get(selector).textContent = options[key];
  };
  text('.word span', 'title');
  text('.word em', 'byline');
  text('.topic small', 'topicLabel');
  text('.topic span', 'topic');
  text('.time small', 'clockLabel');
  for (const key of ['accent', 'clockAccent']) {
    if (/^#[0-9a-f]{6}$/i.test(options[key]))
      root.style.setProperty(key === 'accent' ? '--accent' : '--clock-accent', options[key]);
  }
  const seconds = Math.max(4, Math.min(120, Number(options.orbitSeconds) || 15));
  root.style.setProperty('--orbit-time', seconds + 's');
  if (options.animate === false) get('.orbital').style.animation = 'none';
  const clock = get('.time');
  clock.hidden = options.showClock === false;
  function tick() {
    const now = new Date();
    const pad = n => String(n).padStart(2, '0');
    get('.time span').innerHTML = pad(now.getHours()) + '<b>:</b>' + pad(now.getMinutes());
  }
  tick();
  const timer = clock.hidden ? null : setInterval(tick, 2000);
  const canvas = get('canvas');
  const ctx = canvas.getContext('2d');
  function layout() {
    const w = root.clientWidth, h = root.clientHeight;
    if (!w || !h) return;
    root.classList.toggle('portrait', w < h);
    // Keep long replacement labels inside their own columns.
    for (const selector of ['.word', '.topic', '.time']) {
      const label = get(selector);
      label.style.fontSize = '';
      const max = (w < h ? {'.word': 690, '.topic': 670, '.time': 180}
                        : {'.word': 740, '.topic': 660, '.time': 210})[selector];
      const size = parseFloat(getComputedStyle(label).fontSize);
      if (label.scrollWidth > max) label.style.fontSize = Math.floor(size * max / label.scrollWidth) + 'px';
    }
    if (canvas.width === w && canvas.height === h && root.dataset.ready) return;
    canvas.width = w;
    canvas.height = h;
    let seed = Number(options.starSeed) || 842;
    const random = () => ((seed = (seed * 16807) % 2147483647) / 2147483647);
    for (let i = 0; i < 2050; i++) {
      const x = random() * w, y = random() * h;
      if (w > h && (x < 1600 && y < 914 || y > 920 && random() < .86)) continue;
      if (w < h && y < 1420) continue;
      const size = random();
      ctx.fillStyle = i % 3 ? '#d4caff' : '#ffc9a7';
      ctx.globalAlpha = .12 + .8 * random();
      ctx.beginPath();
      ctx.arc(x, y, .25 + size ** 4 * 1.48, 0, Math.PI * 2);
      ctx.fill();
      if (size > .986) {
        ctx.fillRect(x - 6, y - .6, 12, 1.2);
        ctx.fillRect(x - .6, y - 6, 1.2, 12);
      }
    }
    root.dataset.ready = 'true';
  }
  const observer = new ResizeObserver(layout);
  observer.observe(root);
  layout();
  const cleanup = () => { clearInterval(timer); observer.disconnect(); };
  window.addEventListener('pagehide', cleanup, { once: true });
})();
