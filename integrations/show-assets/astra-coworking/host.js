// Keep the current frame visible until its replacement has drawn successfully.
// Only the local Pulse Weaver background uses this loader.
(() => {
  let shown = '', loading = '', rejected = '';
  let pending;
  const render = ({id, html}) => {
    if (!id || !html || id === shown || id === loading || id === rejected || pending) return;
    loading = id;
    const frame = pending = document.createElement('iframe');
    frame.setAttribute('sandbox', 'allow-scripts');
    frame.style.opacity = '0';
    const timeout = setTimeout(() => finish(false), 4000);
    function finish(ok) {
      window.removeEventListener('message', receive);
      clearTimeout(timeout);
      if (ok) {
        const old = document.querySelector('iframe.active');
        frame.className = 'active';
        frame.style.opacity = '1';
        if (old) old.remove();
        shown = document.body.dataset.version = id;
        rejected = '';
      } else {
        frame.remove();
        rejected = id;
      }
      pending = undefined;
      loading = '';
    }
    function receive(event) {
      if (event.source === frame.contentWindow && event.data === 'astra-ready') finish(true);
    }
    window.addEventListener('message', receive);
    frame.srcdoc = html;
    document.body.append(frame);
  };
  window.astraFrame = render;
  let polling = false;
  function poll() {
    if (polling || pending) return;
    polling = true;
    const script = document.createElement('script');
    script.src = 'astra-coworking/live/current.js?v=' + Date.now();
    script.onload = script.onerror = () => { script.remove(); polling = false; };
    document.head.append(script);
  }
  const fallback = BOOTSTRAP;
  poll();
  const start = setInterval(() => {
    if (shown) clearInterval(start);
    else if (!pending) render(fallback);
  }, 250);
  setInterval(poll, 1800);
})();
