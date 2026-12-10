<script>
  // "FPGA camera" page: watch the live stream from the board's OV5640 camera.
  // Frames arrive over the relay's /api/watch WebSocket (see cameraStream.js
  // for the format), are decoded, paced by Playout, and drawn inside an SVG
  // copy of the board's 320x480 LCD, including the text the FPGA shows
  // around the picture.  Reconnects every 3 s if the socket closes.
  import { onDestroy, onMount } from 'svelte';
  import { CAMERA_STATES, CLASSES, Playout, STREAM_QUALITY, parseCameraFrame, qualityMessage, watchUrl } from './cameraStream.js';

  let socket;
  let retry;   // reconnect timer
  let image = $state('');
  let label = $state('');
  let lcd = $state(null);
  let viewers = $state(0);
  let camera = $state('connecting');
  let error = $state('');
  let fps = $state(0);
  // JPEG quality: the ESP32's setting (null: fixed by older firmware), the
  // slider's value, and the quality of the frame on screen (the FPGA's own).
  let quality = $state(null);
  let chosen = $state(STREAM_QUALITY.default);
  let frameQuality = $state(null);
  let frames = 0;
  let queuedSeq = 0;
  let windowStart = performance.now();
  let closed = false;
  // Decoded frames wait here and go on screen on the playout clock.
  const playout = new Playout();
  let animation;
  let lastRefresh = 0, refreshMs = 1000 / 60;

  // Put a frame on screen and update the frames-per-second estimate (1 s windows).
  function show(frame) {
    if (image) URL.revokeObjectURL(image);
    image = frame.url;
    label = frame.label ?? '';
    lcd = frame.lcd;
    frameQuality = frame.quality;
    frames++;
    const now = performance.now();
    if (now - windowStart >= 1000) {
      fps = frames * 1000 / (now - windowStart);
      frames = 0;
      windowStart = now;
    }
  }

  // Runs every display refresh: show the next frame when Playout says it is due.
  function refresh(now) {
    animation = requestAnimationFrame(refresh);
    // the screen's refresh interval (60, 120 Hz ...), for the clock's rounding
    if (lastRefresh && now - lastRefresh < 100) refreshMs += (now - lastRefresh - refreshMs) / 16;
    lastRefresh = now;
    const frame = playout.take(now, refreshMs);
    if (frame) show(frame);
  }

  function clearPlayout() {
    for (const frame of playout.queue) URL.revokeObjectURL(frame.url);
    playout.reset();
  }

  function connect() {
    error = '';
    camera = 'connecting';
    socket = new WebSocket(watchUrl(location));
    socket.binaryType = 'arraybuffer';
    socket.onmessage = event => {
      if (typeof event.data === 'string') {
        const message = JSON.parse(event.data);
        if (message.error) error = message.error;
        if (message.viewers !== undefined) viewers = message.viewers;
        if (message.quality !== undefined) {
          quality = message.quality;
          if (quality) chosen = quality;   // someone (maybe another viewer) changed it
        }
        if (message.camera) {
          camera = message.camera;
          if (camera !== 'live') {
            clearPlayout();
            if (image) URL.revokeObjectURL(image);
            image = ''; label = ''; lcd = null; fps = 0;
          }
        }
        return;
      }
      const frame = parseCameraFrame(event.data);
      if (!frame) return;
      const url = URL.createObjectURL(new Blob([frame.jpeg], { type: 'image/jpeg' }));
      const loaded = new Image();
      // Acknowledge once the frame can be shown: the relay sends a viewer at
      // most VIEWER_WINDOW (cloud/worker.js) unacknowledged frames, so a slow
      // connection skips frames.
      loaded.onload = loaded.onerror = () => {
        if (socket?.readyState === WebSocket.OPEN) socket.send('ACK');
        // The ESP32 compresses two frames at once, so one can overtake the
        // other; a sequence number below the last queued is an older frame.
        // (A much lower one means the FPGA started counting again.)
        if (frame.seq <= queuedSeq && queuedSeq - frame.seq < 100) { URL.revokeObjectURL(url); return; }
        queuedSeq = frame.seq;
        const dropped = playout.push({ url, label: frame.label, lcd: frame.lcd, quality: frame.quality }, performance.now());
        for (const old of dropped) URL.revokeObjectURL(old.url);
      };
      loaded.src = url;
    };
    socket.onclose = () => {
      if (closed) return;
      camera = 'connecting';
      retry = setTimeout(connect, 3000);
    };
  }

  // Sent when the slider is released (or moved with the keyboard); the ESP32
  // confirms by reporting the new quality to every viewer.
  function sendQuality() {
    const message = qualityMessage(chosen);
    if (message && socket?.readyState === WebSocket.OPEN) socket.send(message);
  }

  // The FPGA's LCD around the picture (320x480: 80 px bands above and below
  // the 320x320 image), from the frame header. Text as lcd_box() draws it:
  // 8x16 font at scale 1-3, shrunk to fit, centred in its box.
  const LCD = { text: '#ffffff', dim: '#00ffff', busy: '#ffff00', good: '#00ff00', bad: '#ff0000' };
  function box(x, y, w, h, text, color, scale = 1) {
    while (scale > 1 && 8 * scale * text.length > w) scale--;
    const shown = text.slice(0, Math.floor(w / (8 * scale)));
    return { x: x + w / 2, y: y + h / 2, text: shown, width: 8 * scale * shown.length, color, size: 14 * scale };
  }
  // Text drawn in the LCD bands above (y 0-80) and below (y 400-480) the
  // picture, mirroring final_application's camera-mode screen.
  const bands = $derived.by(() => {
    if (!image) return [];
    const top = 0, bottom = 400, half = 160;
    const out = [
      box(0, top + 6, half, 20, lcd?.cpuPath ? 'CAMERA (CPU path)' : 'CAMERA (hw path)', LCD.dim),
      box(0, top + 26, half, 50, 'LIVE', LCD.text, 3),
    ];
    if (lcd?.testBars) {
      out.push(box(half, top + 6, half, 20, 'no camera', LCD.dim), box(half, top + 30, half, 40, 'test bars', LCD.busy, 2));
    } else if (lcd) {
      out.push(box(half, top + 6, half, 20, 'zoom', LCD.dim),
               box(half, top + 30, half, 40, `${lcd.zoom} of ${lcd.zooms}`, LCD.text, 2));
    }
    if (lcd && !lcd.cnn) {
      out.push(box(0, bottom, 320, 32, 'no CNN in this bitstream', LCD.bad));
      return out;
    }
    const verdict = lcd ? lcd.verdict : CLASSES.indexOf(label) >= 0 ? CLASSES.indexOf(label) : label ? -1 : -2;
    out.push(verdict === -2 ? box(0, bottom, 320, 32, 'classifying...', LCD.busy, 2)
           : verdict < 0 ? box(0, bottom, 320, 32, 'No animal detected', LCD.busy, 2)
           : box(0, bottom, 320, 32, CLASSES[verdict], LCD.good, 2));
    if (lcd && verdict !== -2) {
      out.push(box(0, bottom + 32, 320, 16, CLASSES.map((name, i) => `${name} ${lcd.scores[i]}`).join(' '), LCD.text),
               box(0, bottom + 48, 320, 16, `CNN ${lcd.cnnMs.toFixed(1)} ms   ${lcd.resultsPerSecond.toFixed(1)} results/s`, LCD.dim));
    }
    out.push(box(0, bottom + 64, 320, 16,
                 lcd?.testBars ? 'BTNC freeze  BTND info' : 'BTNC freeze  BTNL/R zoom  BTND info', LCD.dim));
    return out;
  });

  onMount(() => {
    connect();
    animation = requestAnimationFrame(refresh);
  });
  onDestroy(() => {
    closed = true;
    clearTimeout(retry);
    cancelAnimationFrame(animation);
    socket?.close();
    clearPlayout();
    if (image) URL.revokeObjectURL(image);
  });
</script>

<div class="workspace">
  <section class="panel" aria-label="FPGA camera status">
    <h2>FPGA camera</h2>
    <p class="hint">Live view from the OV5640 camera on the FPGA board, classified by the FPGA's CNN.</p>
    {#if camera === 'connecting'}<p class="status" role="status">Connecting…</p>{/if}
    {#if CAMERA_STATES[camera]}<p class="status" role="status">{CAMERA_STATES[camera]}</p>{/if}
    {#if camera === 'live' && !image}<p class="status" role="status">Waiting for the first frame…</p>{/if}
    {#if image && label}<p class="status">FPGA sees <strong class="prediction">{label}</strong></p>{/if}
    {#if image}<p class="status">{fps.toFixed(1)} frames per second{#if frameQuality} · JPEG quality {frameQuality}%{/if}</p>{/if}
    {#if viewers}<p class="hint">{viewers} {viewers === 1 ? 'person' : 'people'} watching</p>{/if}
    {#if quality}
      <label for="stream-quality">Stream JPEG quality <span>{chosen}%</span></label>
      <input id="stream-quality" type="range" min={STREAM_QUALITY.min} max={STREAM_QUALITY.max}
             step={STREAM_QUALITY.step} bind:value={chosen} onchange={sendQuality} />
      <p class="hint">Lower quality makes each frame smaller, so more frames per second get through a slow
        connection. The setting applies to everyone watching.</p>
    {:else if camera === 'live'}
      <p class="hint">This ESP32 firmware streams at a fixed JPEG quality.</p>
    {/if}
    {#if error}<p class="error" role="alert">{error}</p>{/if}
  </section>

  <section class="panel" aria-label="FPGA camera view">
    <h2>Camera view</h2>
    {#if image}
      <svg class="lcd" viewBox="0 0 320 480" role="img" aria-label="Live view from the FPGA camera, as on the board's screen">
        <rect width="320" height="480" fill="#000" />
        <image href={image} x="0" y="80" width="320" height="320" />
        {#each bands as t, i (i)}
          <text x={t.x} y={t.y} fill={t.color} font-size={t.size} textLength={t.width}
                lengthAdjust="spacingAndGlyphs">{t.text}</text>
        {/each}
      </svg>
    {:else}
      <p class="hint">The camera view appears here while the FPGA is streaming.</p>
    {/if}
  </section>
</div>

<style>
  .lcd {
    display: block;
    width: min(100%, 420px);
    aspect-ratio: 2 / 3;
    border-radius: 10px;
    background: #000;
  }
  .lcd text {
    font-family: ui-monospace, 'Cascadia Mono', Consolas, 'Courier New', monospace;
    text-anchor: middle;
    dominant-baseline: central;
    white-space: pre;
  }
</style>
