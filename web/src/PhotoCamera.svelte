<script>
  // "Take a picture": opens the device camera, shows a live preview, and on
  // "Capture photo" grabs one full-resolution frame as a PNG File and passes
  // it to onCapture (the parent then crops and uploads it like a chosen file).
  import { onDestroy } from 'svelte';
  import { defaultCameraFacing } from './cameraSession.js';

  let { disabled = false, onCapture } = $props();
  // session: aborts everything tied to the open camera; stream: its MediaStream.
  let session, stream;
  let preview = $state();
  let open = $state(false), ready = $state(false), capturing = $state(false), error = $state('');
  let facing = $state(defaultCameraFacing());

  // Close the camera if the parent disables this control (e.g. during an upload).
  $effect(() => { if (disabled) close(); });

  // Stop the camera and reset to the closed state.
  function close() {
    session?.abort();
    session = undefined;
    stream?.getTracks().forEach(track => track.stop());
    stream = undefined;
    if (preview) preview.srcObject = null;
    open = ready = capturing = false;
  }

  // Ask for camera access and start the preview.  getUserMedia only exists
  // on secure origins (HTTPS or localhost).
  async function start() {
    error = '';
    if (!navigator.mediaDevices?.getUserMedia) {
      error = 'Open the site over HTTPS or on localhost to use the camera.';
      return;
    }
    const controller = new AbortController();
    session = controller;
    open = true;
    try {
      const camera = await navigator.mediaDevices.getUserMedia({
        audio: false, video: {
          facingMode: facing ? { exact: facing } : { ideal: 'environment' },
          width: { ideal: 1280 }, height: { ideal: 720 },
        },
      });
      if (controller.signal.aborted) {
        camera.getTracks().forEach(track => track.stop());
        return;
      }
      stream = camera;
      stream.getVideoTracks()[0].addEventListener('ended', () => {
        error = 'The camera disconnected.';
        close();
      }, { signal: controller.signal });
      preview.srcObject = stream;
      await preview.play();
      if (!controller.signal.aborted) ready = true;
    } catch (cause) {
      if (controller.signal.aborted) return;
      error = cause.name === 'NotAllowedError' ? 'Camera access was denied. Allow camera access and try again.' : 'Could not open the camera.';
      if (cause.name === 'OverconstrainedError') error = 'The selected camera is unavailable. Choose Automatic or another camera.';
      close();
    }
  }

  // Draw the current preview frame to a canvas at the camera's native size.
  function capture() {
    if (!ready || capturing || !preview.videoWidth || !preview.videoHeight) return;
    const { signal } = session;
    const canvas = document.createElement('canvas');
    canvas.width = preview.videoWidth;
    canvas.height = preview.videoHeight;
    const context = canvas.getContext('2d');
    if (!context) { error = 'Could not capture the image.'; return; }
    context.drawImage(preview, 0, 0);
    capturing = true;
    canvas.toBlob(blob => {
      if (signal.aborted) return;
      close();
      if (blob) void onCapture(new File([blob], 'camera.png', { type: 'image/png' }));
      else error = 'Could not capture the image.';
    }, 'image/png');
  }

  onDestroy(close);
</script>

{#if open}
  <!-- The preview is muted and has only a camera video track. -->
  <!-- svelte-ignore a11y_media_has_caption -->
  <video bind:this={preview} muted playsinline hidden={!ready} aria-label="Photo camera preview"></video>
  {#if !ready}<p role="status">Waiting for the camera…</p>{/if}
  <button type="button" class="primary" disabled={!ready || capturing} onclick={capture}>Capture photo</button>
  <button type="button" class="secondary" onclick={close}>Cancel camera</button>
{:else}
  <label class="camera-picker">Camera
    <select bind:value={facing} {disabled}>
      <option value="">Automatic</option>
      <option value="user">Front</option>
      <option value="environment">Rear</option>
    </select>
  </label>
  <button type="button" class="secondary camera" {disabled} onclick={start}>Take a picture</button>
{/if}
{#if error}<p class="error" role="alert">{error}</p>{/if}

<style>
  video { display: block; width: 100%; border-radius: .625rem; margin-bottom: .75rem; }
  video[hidden] { display: none; }
  .camera { width: 100%; margin-bottom: .75rem; }
</style>
