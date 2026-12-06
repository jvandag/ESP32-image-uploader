<script>
  import { onDestroy, onMount } from 'svelte';
  import { CAMERA_STATES, parseCameraFrame, watchUrl } from './cameraStream.js';

  let socket;
  let retry;
  let image = $state('');
  let label = $state('');
  let viewers = $state(0);
  let camera = $state('connecting');
  let error = $state('');
  let fps = $state(0);
  let frames = 0;
  let shownSeq = 0;
  let windowStart = performance.now();
  let closed = false;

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
        if (message.camera) {
          camera = message.camera;
          if (camera !== 'live') { image = ''; label = ''; fps = 0; }
        }
        return;
      }
      const frame = parseCameraFrame(event.data);
      if (!frame) return;
      const url = URL.createObjectURL(new Blob([frame.jpeg], { type: 'image/jpeg' }));
      const loaded = new Image();
      // Acknowledge once the frame can be shown: the relay sends a viewer at
      // most two unacknowledged frames, so a slow connection skips frames.
      loaded.onload = loaded.onerror = () => {
        if (socket?.readyState === WebSocket.OPEN) socket.send('ACK');
        // The ESP32 compresses two frames at once, so one can overtake the
        // other; a sequence number below the last shown is an older frame.
        // (A much lower one means the FPGA started counting again.)
        if (frame.seq <= shownSeq && shownSeq - frame.seq < 100) { URL.revokeObjectURL(url); return; }
        shownSeq = frame.seq;
        if (image) URL.revokeObjectURL(image);
        image = url;
        label = frame.label ?? '';
        frames++;
        const now = performance.now();
        if (now - windowStart >= 1000) {
          fps = frames * 1000 / (now - windowStart);
          frames = 0;
          windowStart = now;
        }
      };
      loaded.src = url;
    };
    socket.onclose = () => {
      if (closed) return;
      camera = 'connecting';
      retry = setTimeout(connect, 3000);
    };
  }

  onMount(connect);
  onDestroy(() => {
    closed = true;
    clearTimeout(retry);
    socket?.close();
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
    {#if image}<p class="status">{fps.toFixed(1)} frames per second</p>{/if}
    {#if viewers}<p class="hint">{viewers} {viewers === 1 ? 'person' : 'people'} watching</p>{/if}
    {#if error}<p class="error" role="alert">{error}</p>{/if}
  </section>

  <section class="panel" aria-label="FPGA camera view">
    <h2>Camera view</h2>
    {#if image}
      <img src={image} alt="Live view from the FPGA camera" width="320" height="320" />
    {:else}
      <p class="hint">The camera view appears here while the FPGA is streaming.</p>
    {/if}
  </section>
</div>

<style>
  img {
    width: min(100%, 420px);
    aspect-ratio: 1;
    border-radius: 10px;
    background: #0c141c;
    image-rendering: auto;
  }
</style>
