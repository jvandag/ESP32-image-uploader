<script>
  import { onDestroy, onMount } from 'svelte';
  import { CAMERA_SESSION_MS, CAMERA_TIMEOUT_MESSAGE } from './cameraSession.js';
  import { encodePixels, OUTPUT_SIZE } from './image.js';
  import { connectCloudCamera } from './cloudCamera.js';

  let { hosted = false } = $props();
  let accessKey = $state('');
  let requiresAccessKey = $state(null);

  let video;
  let camera;
  let session;
  let cancelPendingFrame;
  let sessionTimer;
  let starting = $state(false);
  let running = $state(false);
  let frames = $state(0);
  let acceptedFps = $state(0);
  let displayed = $state(0);
  let displayedFps = $state(0);
  let hasDisplayCounter = $state(false);
  let error = $state('');
  let lastFrameClass = $state('');

  onMount(() => {
    if (!hosted) return;
    const controller = new AbortController();
    fetch('/api/camera-config', {
      cache: 'no-store', signal: AbortSignal.any([controller.signal, AbortSignal.timeout(5000)]),
    }).then(async response => {
      if (!response.ok) throw new Error();
      const config = await response.json();
      if (typeof config?.requiresAccessKey !== 'boolean') throw new Error();
      requiresAccessKey = config.requiresAccessKey;
    }).catch(() => {
      if (!controller.signal.aborted) error = 'Camera settings are unavailable. Reload the page to try again.';
    });
    return () => controller.abort();
  });

  function stop() {
    clearTimeout(sessionTimer);
    session?.abort();
    session = undefined;
    cancelPendingFrame?.();
    cancelPendingFrame = undefined;
    camera?.getTracks().forEach(track => track.stop());
    camera = undefined;
    if (video) video.srcObject = null;
    starting = running = false;
  }

  async function start() {
    if (hosted && requiresAccessKey === null) return;
    if (!navigator.mediaDevices?.getUserMedia) {
      error = 'Open the camera page over HTTPS or on localhost to use the camera.';
      return;
    }
    const token = requiresAccessKey ? accessKey.trim() : '';
    if (requiresAccessKey && !/^[a-f0-9]{64}$/.test(token)) {
      error = 'Enter the camera access key.';
      return;
    }
    const controller = new AbortController();
    const { signal } = controller;
    session = controller;
    starting = true;
    error = '';
    frames = acceptedFps = displayed = displayedFps = 0;
    lastFrameClass = '';
    hasDisplayCounter = false;

    try {
      const stream = await navigator.mediaDevices.getUserMedia({ audio: false, video: {
        width: { ideal: 640 }, height: { ideal: 480 },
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
      await video.play();
      if (signal.aborted) return;

      const canvas = document.createElement('canvas');
      canvas.width = canvas.height = OUTPUT_SIZE;
      const context = canvas.getContext('2d', { willReadFrequently: true, alpha: false });
      if (!context) throw new Error('Your browser does not support video frame processing.');
      const sendCloud = hosted ? await connectCloudCamera(token, signal) : null;
      const status = hosted ? null : await fetch('/api/status', {
        signal: AbortSignal.any([signal, AbortSignal.timeout(5000)]), cache: 'no-store',
      }).then(response => response.json()).catch(() => null);
      if (signal.aborted) return;
      let displayCounter = status?.videoDisplayed;
      starting = false;
      running = true;
      const started = performance.now();
      let lastFrameTime = -1;

      async function sendFrame() {
        if (signal.aborted) return;
        if (Date.now() >= expiresAt) { expireSession(); return; }
        if (video.readyState < 2 || video.currentTime === lastFrameTime) {
          if (video.requestVideoFrameCallback) {
            const preview = video;
            const callback = preview.requestVideoFrameCallback(sendFrame);
            cancelPendingFrame = () => preview.cancelVideoFrameCallback(callback);
          } else {
            const callback = requestAnimationFrame(sendFrame);
            cancelPendingFrame = () => cancelAnimationFrame(callback);
          }
          return;
        }
        cancelPendingFrame = undefined;
        lastFrameTime = video.currentTime;
        try {
          const { videoWidth: width, videoHeight: height } = video;
          const side = Math.min(width, height);
          context.drawImage(video, (width - side) / 2, (height - side) / 2, side, side,
            0, 0, OUTPUT_SIZE, OUTPUT_SIZE);
          const bytes = encodePixels(context.getImageData(0, 0, OUTPUT_SIZE, OUTPUT_SIZE).data, 16);
          let result;
          if (sendCloud) {
            result = await sendCloud(bytes);
          } else {
            const form = new FormData();
            form.append('image', new Blob([bytes], { type: 'application/octet-stream' }), 'frame.rgb');
            const response = await fetch('/api/image?mode=video&depth=16', {
              method: 'POST', body: form, signal: AbortSignal.any([signal, AbortSignal.timeout(25000)]),
            });
            result = await response.json().catch(() => null);
            if (!response.ok) throw new Error(result?.error || 'The ESP32 could not deliver the video frame.');
          }
          if (!result?.ok) {
            throw new Error(result?.error || 'The ESP32 could not deliver the video frame.');
          }
          if (signal.aborted) return;
          frames += 1;
          lastFrameClass = result.classification ?? 'Unavailable';
          const elapsed = performance.now() - started;
          acceptedFps = frames * 1000 / elapsed;
          const count = result.videoDisplayed;
          if (Number.isInteger(count) && count >= 0 && count <= 255) {
            if (Number.isInteger(displayCounter) && displayCounter >= 0) {
              const completed = (count - displayCounter + 256) % 256;
              // A reset can look like a rollover. Only two queued frames plus
              // the current upload can finish between consecutive samples.
              if (completed <= 3) displayed = Math.min(frames, displayed + completed);
            }
            displayCounter = count;
            hasDisplayCounter = true;
            displayedFps = displayed * 1000 / elapsed;
          }
          // Sample the newest camera frame as soon as the sender is available.
          void sendFrame();
        } catch (e) {
          if (signal.aborted) return;
          error = e.name === 'TimeoutError' ? 'The video frame timed out. Check the ESP32 and FPGA.' : e.message;
          stop();
        }
      }

      void sendFrame();
    } catch (e) {
      if (signal.aborted) return;
      error = e.name === 'NotAllowedError' ? 'Camera access was denied. Allow it in your browser and try again.' : e.message;
      stop();
    }
  }

  onDestroy(stop);
</script>

<div class="workspace">
  <section class="panel" aria-label="Video controls">
    <h2>Live video</h2>
    <p class="hint">Center your subject in the camera preview. The FPGA will show the video and predicted class on the LCD.</p>
    {#if requiresAccessKey && !starting && !running}
      <label>Camera access key <input type="password" autocomplete="off" bind:value={accessKey} /></label>
    {/if}
    {#if starting || running}
      <button type="button" class="secondary" onclick={stop}>{starting ? 'Cancel camera' : 'Stop video'}</button>
    {:else}
      <button type="button" class="primary" disabled={hosted && requiresAccessKey === null} onclick={start}>Start video</button>
    {/if}
    {#if starting}<p class="status" role="status">Waiting for the camera…</p>{/if}
    {#if running && !frames}<p class="status" role="status">Sending the first frame…</p>{/if}
    {#if lastFrameClass}<p class="status">Latest frame <strong class="prediction">{lastFrameClass}</strong></p>{/if}
    {#if frames}
      <p class="status">
        FPGA accepted {frames} · {acceptedFps.toFixed(1)} FPS average<br />
        {#if hasDisplayCounter}LCD displayed {displayed} · {displayedFps.toFixed(1)} FPS average{/if}
      </p>
    {/if}
    {#if error}<p class="error" role="alert">{error}</p>{/if}
  </section>

  <section class="panel" aria-label="Camera preview">
    <h2>Camera preview</h2>
    <!-- The preview is muted and contains only a camera video track. -->
    <!-- svelte-ignore a11y_media_has_caption -->
    <video bind:this={video} muted playsinline hidden={!running}></video>
    {#if !running}<p class="hint">Start video to show your camera here.</p>{/if}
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
