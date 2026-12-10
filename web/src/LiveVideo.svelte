<script>
  // "Live video": stream this device's camera to the FPGA, which shows each
  // frame on its LCD and classifies it.  Two transports:
  //   hosted (public website): WebSocket via the Cloudflare relay
  //     (cloudCamera.js), several frames in flight;
  //   local (page served by the ESP32 itself): one HTTP POST /api/image per frame.
  // Each frame is centre-cropped to 320x320 and sent as JPEG (if the FPGA app
  // supports it) or raw RGB565.  A session ends after CAMERA_SESSION_MS.
  import { onDestroy } from 'svelte';
  import TransferTiming from './TransferTiming.svelte';
  import { CAMERA_SESSION_MS, CAMERA_TIMEOUT_MESSAGE, defaultCameraFacing } from './cameraSession.js';
  import { encodePixels, OUTPUT_SIZE } from './image.js';
  import { connectCloudCamera } from './cloudCamera.js';

  const FPS_WINDOW_FRAMES = 30;

  // hosted: use the relay; requiresAccessKey: null = unknown yet (config not loaded).
  let { hosted = false, requiresAccessKey = null, accessKey = '' } = $props();

  let video;
  let camera;
  let session;
  let connection;
  let retryTransmission;
  let cancelPendingFrame;
  let sessionTimer;
  let starting = $state(false);
  let running = $state(false);
  let previewing = $state(false);
  let frames = $state(0);
  let acceptedFps = $state(0);
  let displayed = $state(0);
  let displayedFps = $state(0);
  let hasDisplayCounter = $state(false);
  let error = $state('');
  let lastFrameClass = $state('');
  let timing = $state(null);
  let jpeg = $state(true);
  let rgbOnly = $state(false);
  let quality = $state(75);
  let facing = $state(defaultCameraFacing());

  // Drop the transport (the camera keeps running so "retry" can reconnect).
  function disconnect(errorMessage) {
    connection?.abort();
    connection = undefined;
    starting = running = false;
    error = errorMessage;
  }

  // End everything: transport, pending frame callback, camera and preview.
  function stop() {
    clearTimeout(sessionTimer);
    session?.abort();
    session = undefined;
    connection?.abort();
    connection = retryTransmission = undefined;
    cancelPendingFrame?.();
    cancelPendingFrame = undefined;
    camera?.getTracks().forEach(track => track.stop());
    camera = undefined;
    if (video) video.srcObject = null;
    starting = running = previewing = false;
  }

  // Open the camera, start the session timer and the preview, then begin
  // transmitting.
  async function start() {
    if (!navigator.mediaDevices?.getUserMedia) {
      error = 'Open the camera page over HTTPS or on localhost to use the camera.';
      return;
    }
    const controller = new AbortController();
    const { signal } = controller;
    session = controller;
    starting = true;
    error = '';
    frames = acceptedFps = displayed = displayedFps = 0;
    lastFrameClass = '';
    timing = null;
    rgbOnly = false;
    hasDisplayCounter = false;

    try {
      const stream = await navigator.mediaDevices.getUserMedia({ audio: false, video: {
        width: { ideal: 640 }, height: { ideal: 480 },
        ...(facing ? { facingMode: { exact: facing } } : {}),
      } });
      if (signal.aborted) {
        stream.getTracks().forEach(track => track.stop());
        return;
      }
      camera = stream;
      const expiresAt = Date.now() + CAMERA_SESSION_MS;
      function expireSession() {
        if (signal.aborted) return;
        error = CAMERA_TIMEOUT_MESSAGE;
        stop();
      }
      sessionTimer = setTimeout(expireSession, CAMERA_SESSION_MS);
      stream.getVideoTracks()[0].addEventListener('ended', () => {
        if (signal.aborted) return;
        error = 'The camera disconnected.';
        stop();
      });
      video.srcObject = stream;
      previewing = true;
      await video.play();
      if (signal.aborted) return;

      const canvas = document.createElement('canvas');
      canvas.width = canvas.height = OUTPUT_SIZE;
      const context = canvas.getContext('2d', { willReadFrequently: true, alpha: false });
      if (!context) throw new Error('Your browser does not support video frame processing.');
      retryTransmission = () => transmit(canvas, context, controller.signal, expiresAt, expireSession);
      void retryTransmission();
    } catch (e) {
      if (signal.aborted) return;
      error = e.name === 'NotAllowedError' ? 'Camera access was denied. Allow it in your browser and try again.' : e.message;
      if (e.name === 'OverconstrainedError') error = 'The selected camera is unavailable. Choose Automatic or another camera.';
      stop();
    }
  }

  // Connect the transport and run the send loop until stopped or an error.
  async function transmit(canvas, context, cameraSignal, expiresAt, expireSession) {
    const token = requiresAccessKey ? accessKey.trim() : '';
    if (hosted && (requiresAccessKey === null || (requiresAccessKey && !/^[a-f0-9]{64}$/.test(token)))) {
      disconnect(requiresAccessKey === null ? 'Relay settings are unavailable. Reload the page to try again.' : 'Enter the camera access key.');
      return;
    }
    connection = new AbortController();
    const signal = AbortSignal.any([cameraSignal, connection.signal]);
    starting = true;
    error = '';
    frames = acceptedFps = displayed = displayedFps = 0;
    hasDisplayCounter = false;
    lastFrameClass = '';
    try {
      const sendCloud = hosted ? await connectCloudCamera(token, signal) : null;
      const status = hosted ? null : await fetch('/api/status', {
        signal: AbortSignal.any([signal, AbortSignal.timeout(5000)]), cache: 'no-store',
      }).then(response => response.json()).catch(() => null);
      if (signal.aborted) return;
      let displayCounter = status?.videoDisplayed;
      starting = false;
      running = true;
      let lastReceiptAt = performance.now();
      const frameTimings = [];
      let lastFrameTime = -1;

      // Frames allowed in flight: the cloud relay reports how many the ESP32
      // can buffer; the local HTTP server takes one request at a time.
      const maxInFlight = sendCloud?.window ?? 1;
      let inFlight = 0, capturing = false, waitingForFrame = false;

      // Send on a clock, not whenever a place frees up (that sends in bursts,
      // and the FPGA shows the frames as unevenly as they were taken). The
      // interval is the average receipt interval, times a scale steered by the
      // frames in flight toward one under the window: a slow route (a 300 ms
      // round trip) needs most of the window to keep the ESP32's queue from
      // running dry. Captures still fall on camera frames: the nearest one to
      // each tick.
      const paceInFlight = Math.max(1, maxInFlight - 1);
      const receipts = [];
      let paceScale = 1, nextSendAt = 0, lastCameraFrameAt = 0, cameraFrameMs = 1000 / 30;
      function paceMs() {
        if (maxInFlight <= 1 || receipts.length < 4) return 0;
        return (receipts.at(-1) - receipts[0]) / (receipts.length - 1) * paceScale;
      }
      function paceReceipt(now) {
        if (receipts.length && now - receipts.at(-1) > 1000) receipts.length = 0;   // a pause
        receipts.push(now);
        if (receipts.length > 16) receipts.shift();
        paceScale = Math.min(1.5, Math.max(0.7, paceScale * (1 + 0.02 * (inFlight - paceInFlight))));
      }

      // Call sendFrame on the next new camera frame (or display refresh).
      function nextFrame() {
        if (waitingForFrame) return;
        waitingForFrame = true;
        const run = now => {
          if (lastCameraFrameAt && now - lastCameraFrameAt < 200) cameraFrameMs += (now - lastCameraFrameAt - cameraFrameMs) / 8;
          lastCameraFrameAt = now;
          waitingForFrame = false; cancelPendingFrame = undefined; void sendFrame();
        };
        if (video.requestVideoFrameCallback) {
          const preview = video;
          const callback = preview.requestVideoFrameCallback(run);
          cancelPendingFrame = () => preview.cancelVideoFrameCallback(callback);
        } else {
          const callback = requestAnimationFrame(run);
          cancelPendingFrame = () => cancelAnimationFrame(callback);
        }
      }

      // Capture, encode and send one frame if the window and the pacing clock
      // allow; it re-arms itself so the next frame is prepared while this one
      // travels.
      async function sendFrame() {
        if (signal.aborted || capturing || inFlight >= maxInFlight) return;
        if (Date.now() >= expiresAt) { expireSession(); return; }
        if (video.readyState < 2 || video.currentTime === lastFrameTime) { nextFrame(); return; }
        const interval = paceMs();
        const now = performance.now();
        // Not due yet: wait for a later camera frame (due within half a camera frame counts).
        if (interval && now < nextSendAt - cameraFrameMs / 2) { nextFrame(); return; }
        // Late by more than a whole interval (a stall): the clock starts again here.
        nextSendAt = (interval && now - nextSendAt < interval ? nextSendAt : now) + interval;
        lastFrameTime = video.currentTime;
        capturing = true;
        let compressionMs;
        try {
          const { videoWidth: width, videoHeight: height } = video;
          const side = Math.min(width, height);
          context.drawImage(video, (width - side) / 2, (height - side) / 2, side, side,
            0, 0, OUTPUT_SIZE, OUTPUT_SIZE);
          const frame = context.getImageData(0, 0, OUTPUT_SIZE, OUTPUT_SIZE);
          const compressed = jpeg && !rgbOnly;
          const frameQuality = quality;
          let body;
          if (compressed) {
            const { encodeJpegFrame } = await import('./jpeg.js');
            const encoded = await encodeJpegFrame(frame, frameQuality);
            body = encoded.blob;
            compressionMs = encoded.compressionMs;
          } else {
            body = new Blob([encodePixels(frame.data, 16)], { type: 'application/octet-stream' });
          }
          if (signal.aborted) return;
          if (Date.now() >= expiresAt) { expireSession(); return; }
          const frameStarted = performance.now();
          let delivery;
          if (sendCloud) {
            delivery = sendCloud(new Uint8Array(await body.arrayBuffer()), compressed ? 0 : 16);
          } else {
            const form = new FormData();
            form.append('image', body, compressed ? 'frame.jpg' : 'frame.rgb');
            const format = compressed ? `format=jpeg&bytes=${body.size}` : 'depth=16';
            delivery = fetch(`/api/image?mode=video&${format}`, {
              method: 'POST', body: form, signal: AbortSignal.any([signal, AbortSignal.timeout(25000)]),
            }).then(async response => {
              const result = await response.json().catch(() => null);
              if (!response.ok && !result) throw new Error('The ESP32 could not deliver the video frame.');
              return result;
            });
          }
          inFlight += 1;
          capturing = false;
          // Capture and encode the next camera frame while this one travels.
          void sendFrame();
          let result;
          try { result = await delivery; }
          finally { inFlight -= 1; }
          if (signal.aborted) return;
          timing = { ...(result?.timing ?? { ...result, totalMs: performance.now() - frameStarted }), compressionMs };
          // The FPGA app cannot decode JPEG video: fall back to RGB565 for good.
          if (compressed && !result?.ok && result?.code === 'jpeg-video-unsupported') {
            rgbOnly = true;
            void sendFrame();
            return;
          }
          if (!result?.ok) {
            throw new Error(result?.error || 'The ESP32 could not deliver the video frame.');
          }
          frames += 1;
          lastFrameClass = result.classification ?? 'Unavailable';
          const receivedAt = performance.now();
          paceReceipt(receivedAt);
          const previouslyDisplayed = displayed;
          const count = result.videoDisplayed;
          if (Number.isInteger(count) && count >= 0 && count <= 255) {
            if (Number.isInteger(displayCounter) && displayCounter >= 0) {
              const completed = (count - displayCounter + 256) % 256;
              // A reset can look like a rollover. Only two queued frames plus
              // the uploads in flight can finish between consecutive samples.
              if (completed <= 2 + maxInFlight) displayed = Math.min(frames, displayed + completed);
            }
            displayCounter = count;
            hasDisplayCounter = true;
          }
          frameTimings.push({ elapsed: receivedAt - lastReceiptAt, displayed: displayed - previouslyDisplayed });
          lastReceiptAt = receivedAt;
          if (frameTimings.length > FPS_WINDOW_FRAMES) frameTimings.shift();
          let windowMs = 0, windowDisplayed = 0;
          for (const frameTiming of frameTimings) {
            windowMs += frameTiming.elapsed;
            windowDisplayed += frameTiming.displayed;
          }
          acceptedFps = windowMs > 0 ? frameTimings.length * 1000 / windowMs : 0;
          displayedFps = windowMs > 0 ? windowDisplayed * 1000 / windowMs : 0;
          // Sample the newest camera frame as soon as the sender is available.
          void sendFrame();
        } catch (e) {
          capturing = false;
          if (signal.aborted) return;
          if (e.timing) timing = { ...e.timing, compressionMs };
          else if (Number.isFinite(compressionMs)) timing = { ...timing, compressionMs };
          disconnect(e.name === 'TimeoutError' ? 'The video frame timed out. Check the ESP32 and FPGA.' : e.message);
        }
      }

      void sendFrame();
    } catch (e) {
      if (signal.aborted) return;
      disconnect(e.message);
    }
  }

  onDestroy(stop);
</script>

<div class="workspace">
  <section class="panel" aria-label="Video controls">
    <h2>Live video</h2>
    <p class="hint">Center your subject in the camera preview. The FPGA will show the video and predicted class on the LCD.</p>
    <fieldset>
      <legend>Video format</legend>
      <label><input type="checkbox" checked={jpeg && !rgbOnly} onchange={event => jpeg = event.currentTarget.checked} disabled={rgbOnly} /> JPEG compression</label>
      {#if jpeg && !rgbOnly}
        <label for="video-quality">JPEG quality <span>{quality}%</span></label>
        <input id="video-quality" type="range" min="1" max="100" step="1" bind:value={quality} />
      {:else}
        <p class="hint">{rgbOnly ? 'The FPGA supports RGB565 video only.' : 'RGB565 · 200 KiB per frame'}</p>
      {/if}
    </fieldset>
    {#if starting || previewing}
      <button type="button" class="secondary" onclick={stop}>{previewing ? 'Stop video' : 'Cancel camera'}</button>
      {#if previewing && !starting && !running}
        <button type="button" class="primary" onclick={() => retryTransmission?.()}>Retry ESP32 connection</button>
      {/if}
    {:else}
      <label class="camera-picker">Camera
        <select bind:value={facing}>
          <option value="">Automatic</option>
          <option value="user">Front</option>
          <option value="environment">Rear</option>
        </select>
      </label>
      <button type="button" class="primary" onclick={start}>Start video</button>
    {/if}
    {#if starting}<p class="status" role="status">{previewing ? 'Connecting to the ESP32…' : 'Waiting for the camera…'}</p>{/if}
    {#if running && !frames}<p class="status" role="status">Sending the first frame…</p>{/if}
    <TransferTiming {timing} />
    {#if frames}
      <p class="status">
        FPGA accepted {frames} · {acceptedFps.toFixed(1)} last 30 frame FPS average<br />
        {#if hasDisplayCounter}LCD displayed {displayed} · {displayedFps.toFixed(1)} last 30 frame FPS average{/if}
      </p>
    {/if}
    {#if error}<p class="error" role="alert">{error}</p>{/if}
  </section>

  <section class="panel" aria-label="Camera preview">
    <h2>Camera preview</h2>
    <!-- The preview is muted and contains only a camera video track. -->
    <!-- svelte-ignore a11y_media_has_caption -->
    <video bind:this={video} muted playsinline hidden={!previewing}></video>
    {#if !previewing}<p class="hint">Start video to show your camera here.</p>{/if}
    <!-- Shown beside the preview so the result stays in view on narrow screens. -->
    {#if lastFrameClass}<p class="status preview-result">Latest frame classification<strong class="prediction">{lastFrameClass}</strong></p>{/if}
  </section>
</div>

<style>
  video {
    width: min(100%, 420px);
    aspect-ratio: 1;
    object-fit: cover;
    border-radius: 10px;
    background: #0c141c;
  }
</style>
