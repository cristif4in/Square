/* Embedded settings page served at browser:settings */
#ifndef SQUARE_BROWSER_SETTINGS_HTML_H
#define SQUARE_BROWSER_SETTINGS_HTML_H

static const char kBrowserSettingsHtml[] = R"SETTINGSHTML(
<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Settings</title>
<style>
html, body { margin: 0; padding: 0; background: #121418; color: #e6edf3; }
body { font-family: Inter, sans-serif; font-size: 15px; line-height: 1.5; }
.wrap { max-width: 640px; margin: 0 auto; padding: 56px 28px; }
h1 { font-size: 28px; font-weight: 600; margin: 0 0 4px 0; }
.sub { color: #8b98a5; font-size: 14px; margin: 0 0 32px 0; }
.card { background: #1a1f26; border: 1px solid #2a313a; border-radius: 14px; padding: 24px; }
.row { display: flex; align-items: center; justify-content: space-between; margin-bottom: 16px; }
.label { font-weight: 500; }
.value { color: #9fc3ff; }
.track { position: relative; height: 22px; cursor: pointer; }
.rail { position: absolute; left: 0; right: 0; top: 6px; height: 10px; background: #2a313a; border-radius: 5px; }
.fill { position: absolute; left: 0; top: 6px; height: 10px; width: 0%; background: #3b82f6; border-radius: 5px; }
.thumb { position: absolute; top: 0; left: 0%; width: 22px; height: 22px; margin-left: -11px; background: #e6edf3; border-radius: 11px; }
.ticks { display: flex; justify-content: space-between; color: #6b7784; font-size: 12px; margin-top: 8px; }
.hint { color: #8b98a5; font-size: 13px; line-height: 1.6; margin-top: 22px; }
button { background: #242b34; color: #e6edf3; border: 1px solid #333c47; border-radius: 8px; padding: 8px 14px; font-size: 13px; cursor: pointer; }
button:hover { background: #2d3641; }
</style>
</head>
<body>
<div class="wrap">
  <h1>Settings</h1>
  <p class="sub">Browser appearance</p>
  <div class="card">
    <div class="row">
      <div class="label">Interface scale</div>
      <div class="value" id="value">100%</div>
    </div>
    <div class="track" id="track">
      <div class="rail"></div>
      <div class="fill" id="fill"></div>
      <div class="thumb" id="thumb"></div>
    </div>
    <div class="ticks"><span>100%</span><span>200%</span><span>300%</span><span>400%</span><span>500%</span></div>
    <div class="hint">Scales tabs, the toolbar and the address bar. Page content reflows to fit the remaining space.</div>
  </div>
  <div style="margin-top:16px"><button id="reset">Reset to 100%</button></div>
</div>
<script>
(function () {
  var MIN = 100, MAX = 500, STEP = 10;
  var track = document.getElementById('track');
  var fill = document.getElementById('fill');
  var thumb = document.getElementById('thumb');
  var label = document.getElementById('value');
  var reset = document.getElementById('reset');
  var pct = 100;

  function read() {
    var raw = 1;
    try { raw = parseFloat(__sq_get_setting('ui.scale')); } catch (e) {}
    if (!isFinite(raw) || raw < 1) raw = 1;
    if (raw > 5) raw = 5;
    return Math.round(raw * 100);
  }

  function render() {
    var f = (pct - MIN) / (MAX - MIN) * 100;
    label.textContent = pct + '%';
    fill.style.setProperty('width', f + '%');
    thumb.style.setProperty('left', f + '%');
  }

  function apply(next) {
    next = Math.round(next / STEP) * STEP;
    if (next < MIN) next = MIN;
    if (next > MAX) next = MAX;
    pct = next;
    render();
    try { __sq_set_setting('ui.scale', String(pct / 100)); } catch (e) {}
  }

  track.addEventListener('click', function (ev) {
    var r = track.getBoundingClientRect();
    if (r.width <= 0) return;
    var x = (ev.clientX - r.left) / r.width;
    if (x < 0) x = 0;
    if (x > 1) x = 1;
    apply(MIN + x * (MAX - MIN));
  });
  reset.addEventListener('click', function () { apply(100); });

  pct = read();
  render();
})();
</script>
</body>
</html>
)SETTINGSHTML";

#endif
