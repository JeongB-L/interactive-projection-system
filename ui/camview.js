// ui/camview.js
// ---------------------------------------------------------------------------
// WHAT THIS FILE DOES
//   The "camera view": what the camera sees right now (the agent's small preview image, hands drawn on it), with the
//   outline of the projected screen drawn on top in yellow, so the team can aim the camera. Used by the projected
//   page (display.html, as a corner panel) and by the status page.
//   The outline comes from the calibration: GET /api/camera gives, per camera, `h_inv` (fraction of the screen ->
//   normalized camera point, the inverse of the calibration). Each screen edge is sampled and mapped into the camera
//   image, so edges are drawn correctly even when the screen's corners lie far outside the camera image.
//   The camera image is drawn inside a margin (its own border in white), so the parts of the screen the camera
//   cannot see show up as yellow lines outside that white frame.
// ---------------------------------------------------------------------------
'use strict';

// Usage: const v = new CamView(element, { cam: 0, fps: 5, dim: false }); v.start(); ... v.stop();
// opts.dim draws the photo darker and nearly grey (used on the projector, see display.html).
// opts.onInfo(camInfo) is called whenever new geometry arrives (display.html uses it to pick a corner).
class CamView {
  constructor(el, opts) {
    this.o = Object.assign({ cam: 0, fps: 5, dim: false, margin: 0.12, onInfo: null }, opts || {});
    this.el = el;
    this.canvas = document.createElement('canvas');
    // Natural size or smaller (the page can cap it with max-width / max-height), never stretched out of shape.
    Object.assign(this.canvas.style, { display: 'block', margin: '0 auto', maxWidth: '100%', width: 'auto', height: 'auto' });
    this.caption = document.createElement('div');
    this.caption.className = 'camview-caption';
    el.appendChild(this.canvas);
    el.appendChild(this.caption);
    this.img = null;       // the newest decoded preview
    this.imgOk = false;
    this.info = null;      // this camera's entry from /api/camera
    this.err = '';
    this.running = false;
    this.timers = {};      // pending timeouts: info, image
  }

  start() {
    if (this.running) return;
    this.running = true;
    this.pollInfo();
    this.pollImage();
  }

  stop() {
    this.running = false;
    Object.values(this.timers).forEach(clearTimeout);
    this.timers = {};
  }

  later(name, fn, ms) { clearTimeout(this.timers[name]); this.timers[name] = setTimeout(fn, ms); }

  // Geometry and summary, once a second (they only change when the calibration or the display size does).
  async pollInfo() {
    if (!this.running) return;
    try {
      const all = await (await fetch('/api/camera', { cache: 'no-store' })).json();
      this.info = (all.cams || {})[String(this.o.cam)] || null;
      if (this.o.onInfo) this.o.onInfo(this.info, all);
    } catch (e) { this.info = null; }
    if (!this.running) return;  // stopped while waiting for the answer
    this.draw();
    this.later('info', () => this.pollInfo(), 1000);
  }

  // The picture: fetch the next one only after the previous one arrived, so a slow link never piles up requests.
  pollImage() {
    if (!this.running) return;
    const im = new Image();
    const next = ms => { if (this.running) this.later('img', () => this.pollImage(), ms); };
    im.onload = () => { this.img = im; this.imgOk = true; this.err = ''; this.draw(); next(1000 / this.o.fps); };
    im.onerror = () => {
      this.imgOk = false;
      // 404: the agent sends no previews (not running, a source without images, or --preview-fps 0).
      // 403: this page is on another machine without the token; the picture of the room is protected.
      fetch('/api/camera/' + this.o.cam + '.jpg', { method: 'HEAD', cache: 'no-store' })
        .then(r => { this.err = r.status === 403 ? 'camera picture only available on the hub computer'
                                                 : 'no live camera image (is the camera agent running?)'; })
        .catch(() => { this.err = 'hub not reachable'; })
        .finally(() => { this.draw(); next(1000); });
    };
    im.src = '/api/camera/' + this.o.cam + '.jpg?t=' + Date.now();
  }

  draw() {
    const c = this.canvas, g = c.getContext('2d');
    const iw = this.imgOk ? this.img.naturalWidth : 424, ih = this.imgOk ? this.img.naturalHeight : 240;
    const m = this.o.margin, mx = Math.round(iw * m), my = Math.round(ih * m);
    if (c.width !== iw + 2 * mx || c.height !== ih + 2 * my) { c.width = iw + 2 * mx; c.height = ih + 2 * my; }
    g.fillStyle = '#000';
    g.fillRect(0, 0, c.width, c.height);
    if (this.imgOk) {
      g.filter = this.o.dim ? 'brightness(0.55) saturate(0.3)' : 'none';
      g.drawImage(this.img, mx, my, iw, ih);
      g.filter = 'none';
    } else {
      g.fillStyle = '#1f2937';
      g.fillRect(mx, my, iw, ih);
    }
    // The camera image's own border.
    g.strokeStyle = 'rgba(255,255,255,.8)';
    g.lineWidth = 1;
    g.strokeRect(mx + 0.5, my + 0.5, iw - 1, ih - 1);
    // The projected screen's outline, in camera coordinates.
    const inf = this.info;
    if (inf && inf.calibrated && inf.h_inv) {
      g.strokeStyle = '#facc15';
      g.lineWidth = 2;
      g.beginPath();
      for (const seg of CamView.outline(inf.h_inv, 48)) {
        seg.forEach(([x, y], i) => {
          const px = mx + x * iw, py = my + y * ih;
          if (i === 0) g.moveTo(px, py); else g.lineTo(px, py);
        });
      }
      g.stroke();
    }
    let text = inf ? inf.summary : 'no camera known to the hub yet';
    if (this.err) text = this.err + (inf && inf.calibrated ? ' | ' + inf.summary : '');
    this.caption.textContent = text;
  }

  // The 4 screen edges as polylines in normalized camera coordinates. A run is broken where the mapping passes
  // through infinity (the camera's horizon), and far-away points are clamped so the canvas can draw them.
  static outline(hinv, n) {
    const h = hinv, segs = [];
    const edges = [[[0, 0], [1, 0]], [[1, 0], [1, 1]], [[1, 1], [0, 1]], [[0, 1], [0, 0]]];
    for (const [a, b] of edges) {
      let run = [], lastSign = 0;
      for (let i = 0; i <= n; i++) {
        const t = i / n, sx = a[0] + (b[0] - a[0]) * t, sy = a[1] + (b[1] - a[1]) * t;
        const w = h[6] * sx + h[7] * sy + h[8];
        const sign = Math.sign(w);
        if (!sign || (lastSign && sign !== lastSign)) { if (run.length > 1) segs.push(run); run = []; }
        lastSign = sign;
        if (!sign) continue;
        const x = (h[0] * sx + h[1] * sy + h[2]) / w, y = (h[3] * sx + h[4] * sy + h[5]) / w;
        if (!isFinite(x) || !isFinite(y)) continue;
        run.push([Math.max(-50, Math.min(50, x)), Math.max(-50, Math.min(50, y))]);
      }
      if (run.length > 1) segs.push(run);
    }
    return segs;
  }
}
