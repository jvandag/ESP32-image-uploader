<script>
  // This component owns the editing workflow and HTTP lifecycle. image.js owns
  // the pixel math, while the ESP32 owns SPI delivery and receipt verification.
  import { onMount } from 'svelte';
  import LiveVideo from './LiveVideo.svelte';
  import CameraStream from './CameraStream.svelte';
  import PhotoCamera from './PhotoCamera.svelte';
  import TransferTiming from './TransferTiming.svelte';
  import { connectCloudCamera } from './cloudCamera.js';
  import { MAX_FILE_BYTES, cropRectangle, prepareImage, validateDimensions } from './image.js';

  // These IDs are protocol values, not UI positions. Keep them synchronized
  // with the FPGA's class_names array even if the labels are reordered later.
  const animals = [{ name: 'Bird', id: 0 }, { name: 'Cat', id: 1 }, { name: 'Dog', id: 2 }, { name: 'Horse', id: 3 }];
  // Svelte 5 $state tracks changes and updates bound controls/the preview.
  // image is the decoded browser object; source is its temporary blob URL.
  let image = $state(null), source = $state(''), filename = $state('');
  // width/height/side are ORIGINAL pixels. Slider x/y are percentages, not
  // pixels; cropRectangle translates them into legal top-left coordinates.
  let width = $state(0), height = $state(0), side = $state(320);
  let jpeg = $state(true), quality = $state(95), jpegAvailable = $state(true);
  let preparing = $state(false);
  const hosted = import.meta.env.MODE === 'cloud';
  let requiresAccessKey = $state(null), accessKey = $state('');
  let inputMode = $state(hosted ? 'video' : 'photo');
  let x = $state(50), y = $state(50), depth = $state(16), animal = $state(1);
  // cropped selects edit vs preview mode; prepared holds {bytes,preview}.
  // loading covers local file decode; busy covers upload plus the SPI receipt.
  let cropped = $state(false), prepared = $state(null), busy = $state(false), loading = $state(false);
  let error = $state(''), message = $state(''), progress = $state(0), device = $state('Checking device…');
  let lastPhotoClass = $state('');
  let timing = $state(null);
  // Incrementing this token prevents an older asynchronous decode from winning
  // if another selection is started before it finishes.
  let generation = 0;
  // $derived recalculates only from its reactive dependencies. Avoid invoking
  // the dimension validator before a valid image has supplied width/height.
  const crop = $derived(width >= 320 ? cropRectangle(width, height, side, x, y) : null);
  const canPan = $derived(crop && !busy && !loading && (crop.size < width || crop.size < height));
  let pan = $state(null);

  // Drag-to-pan the crop square over the preview (pointer events, so mouse,
  // touch and pen all work).  travelX/Y: how far, in screen pixels, the crop
  // can move, which converts a drag distance into the x/y percentage.
  function startPan(event) {
    if (!canPan || !event.isPrimary || event.button !== 0) return;
    const stage = event.currentTarget.parentElement.getBoundingClientRect();
    pan = {
      id: event.pointerId,
      clientX: event.clientX,
      clientY: event.clientY,
      x,
      y,
      travelX: stage.width * (width - crop.size) / width,
      travelY: stage.height * (height - crop.size) / height,
    };
    event.currentTarget.setPointerCapture(event.pointerId);
  }

  function movePan(event) {
    if (!canPan || pan?.id !== event.pointerId) return;
    if (pan.travelX > 0) x = panPosition(pan.x, event.clientX - pan.clientX, pan.travelX);
    if (pan.travelY > 0) y = panPosition(pan.y, event.clientY - pan.clientY, pan.travelY);
  }

  // New x or y percentage after a drag, clamped to 0..100, 0.1% steps.
  function panPosition(start, delta, travel) {
    return Math.round(Math.max(0, Math.min(100, start + 100 * delta / travel)) * 10) / 10;
  }

  function endPan(event) {
    if (pan?.id === event.pointerId) pan = null;
  }

  // Whenever the crop, format or quality changes in preview mode, rebuild the
  // bytes to upload: raw RGB565/RGB888 at once, or JPEG asynchronously (the
  // cleanup function cancels a stale encode and frees its preview URL).
  $effect(() => {
    prepared = null;
    preparing = false;
    if (!cropped || !image || !crop) return;
    const sourceImage = image, sourceCrop = crop;
    if (!jpeg || !jpegAvailable) {
      try { prepared = prepareImage(sourceImage, sourceCrop, depth); }
      catch (e) { error = e.message; }
      return;
    }
    const selectedQuality = quality;
    if (!Number.isInteger(selectedQuality)) return;
    preparing = true;
    let active = true, previewUrl;
    import('./jpeg.js').then(({ prepareJpeg }) => {
      if (active) return prepareJpeg(sourceImage, sourceCrop, selectedQuality);
    }).then(result => {
      if (!active || !result) return;
      const { blob, compressionMs } = result;
      previewUrl = URL.createObjectURL(blob);
      prepared = { blob, compressionMs, preview: previewUrl };
    }).catch(e => {
      if (active) error = e.message || 'JPEG compression failed.';
    }).finally(() => {
      if (active) preparing = false;
    });
    return () => {
      active = false;
      if (previewUrl) URL.revokeObjectURL(previewUrl);
    };
  });

  onMount(() => {
    if (hosted) {
      jpegAvailable = true;
      const controller = new AbortController();
      fetch('/api/camera-config', { cache: 'no-store', signal: AbortSignal.any([controller.signal, AbortSignal.timeout(5000)]) })
        .then(async response => {
          if (!response.ok) throw new Error();
          const config = await response.json();
          if (typeof config?.requiresAccessKey === 'boolean') requiresAccessKey = config.requiresAccessKey;
        }).catch(() => {});
      return () => { controller.abort(); if (source) URL.revokeObjectURL(source); };
    }
    // A one-time, best-effort status probe. Failure does not disable local
    // editing: users can crop offline and connect to the ESP32 before Submit.
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 5000);
    fetch('/api/status', { signal: controller.signal }).then(async (r) => {
      if (!r.ok) throw new Error();
      const status = await r.json();
      jpegAvailable = status.jpegUpload === true;
      device = status.fpgaReady ? 'ESP32 connected · FPGA ready' : 'ESP32 connected · FPGA unavailable';
    }).catch(() => { device = 'Device unavailable · editing works offline'; }).finally(() => clearTimeout(timeout));
    // Cleanup when the component is removed: stop the probe and release the
    // latest blob URL so its underlying file need not remain pinned in memory.
    return () => { controller.abort(); if (source) URL.revokeObjectURL(source); };
  });

  // Decode a chosen/captured image file and reset the crop to its centre.
  async function loadImage(file) {
    if (!file) return;
    const token = ++generation;
    error = ''; message = ''; loading = true;
    let url = '';
    try {
      // The file input's accept attribute only filters the picker; validate
      // again because drag/drop, browser behavior, or code can bypass it.
      if (!['image/jpeg', 'image/png', 'image/webp', 'image/avif', 'image/bmp'].includes(file.type)) {
        throw new Error('Choose a JPEG, PNG, WebP, AVIF, or BMP image supported by your browser.');
      }
      if (file.size > MAX_FILE_BYTES) throw new Error('Choose an image smaller than 30 MB.');
      url = URL.createObjectURL(file);
      // A blob URL references the local File without embedding its compressed
      // contents as a large Base64 string. decode waits for actual image data.
      const next = new Image();
      next.src = url;
      await next.decode();
      if (token !== generation) { URL.revokeObjectURL(url); return; }
      validateDimensions(next.naturalWidth, next.naturalHeight);
      // Compressed file size does not bound decoded size. This post-decode
      // pixel-count check limits accepted image sizes; decode itself already
      // happened and can still require substantial memory for a large source.
      if (next.naturalWidth * next.naturalHeight > 40_000_000) throw new Error('Choose an image with fewer than 40 million pixels.');
      if (source) URL.revokeObjectURL(source);
      // Commit the new image only after it passes every check. On a failure,
      // the existing valid image remains available for editing/submission.
      source = url; image = next; filename = file.name;
      width = next.naturalWidth; height = next.naturalHeight;
      side = Math.min(width, height); x = y = 50;
      // Start with the largest centered square; no axis is ever enlarged.
      cropped = false; prepared = null; lastPhotoClass = '';
    } catch (e) {
      // Revoke only the rejected candidate URL. Token checks prevent a stale
      // decode from overwriting a more recent file's error/loading state.
      if (url) URL.revokeObjectURL(url);
      if (token === generation) error = e.message || 'This image could not be opened.';
    } finally { if (token === generation) loading = false; }
  }

  // Upload the prepared image.  Hosted: one frame through the cloud relay.
  // Local: POST /api/image to the ESP32 (XMLHttpRequest for upload progress),
  // then poll /api/lcd-timing for the FPGA's LCD drawing time.
  function submit() {
    if (!prepared || busy) return;
    busy = true; error = ''; message = ''; progress = 0;
    const compressionMs = prepared.compressionMs;
    timing = Number.isFinite(compressionMs) ? { compressionMs } : null;
    const form = new FormData();
    const jpegBlob = prepared.blob;
    const body = jpegBlob ?? new Blob([prepared.bytes], { type: 'application/octet-stream' });
    if (hosted) {
      const token = requiresAccessKey ? accessKey.trim() : '';
      if (requiresAccessKey === null || (requiresAccessKey && !/^[a-f0-9]{64}$/.test(token))) {
        busy = false;
        error = requiresAccessKey === null ? 'Relay settings are unavailable. Reload the page to try again.' : 'Enter the camera access key.';
        return;
      }
      const controller = new AbortController();
      connectCloudCamera(token, controller.signal).then(async send => {
        const result = await send(new Uint8Array(await body.arrayBuffer()), jpegBlob ? 0 : depth, animal);
        timing = { ...result.timing, compressionMs, displayPending: !!result.display };
        if (!result.ok) throw new Error(result.error || 'The device could not forward the image.');
        lastPhotoClass = result.classification ?? 'Unavailable';
        message = `All ${result.spiBytes.toLocaleString()} SPI bytes verified by CRC-32.`;
        if (result.display) timing = { ...timing, lcdMs: await result.display, displayPending: false };
      }).catch(e => {
        if (e.timing) timing = { ...timing, ...e.timing, compressionMs };
        error = e.message || 'Unexpected response from the ESP32.';
      })
        .finally(() => { controller.abort(); busy = false; });
      return;
    }
    form.append('image', body, jpegBlob ? 'image.jpg' : 'image.rgb');
    const format = jpegBlob ? `format=jpeg&bytes=${body.size}` : `depth=${depth}`;
    const request = new XMLHttpRequest();
    let uploadFinished;
    request.open('POST', `/api/image?${format}&animal=${animal}`);
    request.timeout = 90000;
    // Allow time for Wi-Fi plus the FPGA readiness/transfer/receipt stages.
    request.upload.onprogress = (event) => {
      // 100% means the HTTP BODY was sent, not that the FPGA verified delivery.
      // The busy state persists until the final response/error/timeout arrives.
      if (event.lengthComputable) progress = Math.round(event.loaded / event.total * 100);
    };
    request.upload.onload = () => { uploadFinished = performance.now(); };
    request.onload = async () => {
      busy = false;
      try {
        const result = JSON.parse(request.responseText);
        const finished = performance.now();
        const elapsed = finished - started;
        const uploadMs = uploadFinished == null ? null : uploadFinished - started;
        const returnMs = uploadMs == null ? null : elapsed - uploadMs - result.deviceResponseMs;
        timing = { ...result, compressionMs, uploadMs, returnMs: returnMs >= 0 ? returnMs : null, totalMs: elapsed };
        // An HTTP response can still represent failure. Only the explicit
        // successful device result reports that the FPGA's count/CRC matched.
        if (request.status !== 200 || !result.ok) throw new Error(result.error || 'The device could not forward the image.');
        lastPhotoClass = result.classification ?? 'Unavailable';
        const spiTime = Number.isFinite(result.spiPayloadMs) ? ` SPI payload: ${result.spiPayloadMs.toFixed(1)} ms.` : '';
        message = `FPGA responded in ${elapsed.toFixed(1)} ms. All ${result.spiBytes.toLocaleString()} SPI bytes verified by CRC-32.${spiTime}`;
        if (Number.isInteger(result.displayId)) {
          const record = timing;
          timing.displayPending = true;
          const deadline = performance.now() + 5000;
          try {
            while (timing === record && performance.now() < deadline) {
              const response = await fetch(`/api/lcd-timing?id=${result.displayId}`, { cache: 'no-store', signal: AbortSignal.timeout(1000) });
              if (response.status !== 202) {
                if (response.ok) record.lcdMs = (await response.json()).lcdMs;
                break;
              }
              await new Promise(resolve => setTimeout(resolve, 100));
            }
          } catch { /* The prediction and its timings are already displayed. */ }
          finally { record.displayPending = false; }
        }
      } catch (e) { error = e.message || 'Unexpected response from the ESP32.'; }
    };
    request.onerror = () => { busy = false; timing = { compressionMs, totalMs: performance.now() - started }; error = 'Connection lost. Reconnect to the ESP32 and try again.'; };
    // Network errors/timeouts are distinct from a well-formed HTTP error JSON.
    request.ontimeout = () => { busy = false; timing = { compressionMs, totalMs: performance.now() - started }; error = 'The device timed out. Check the FPGA and its SPI wiring before retrying.'; };
    const started = performance.now();
    request.send(form);
  }
</script>

<svelte:head><title>MobileNetV1 Hardware Accelerator</title></svelte:head>

<!-- The document shell is deliberately static/offline-friendly. All assets are
     bundled into LittleFS; no online font or image service is needed. -->
<main>
  <header>
    <div class="brand"><span class="mark" aria-hidden="true">◈</span> MobileNetV1 0.25 Width</div>
    {#if !hosted}<p class="connection">{device}</p>{/if}
  </header>
  <section class="intro">
    <p class="eyebrow">Hardware Accelerated</p>
    <h1>Animal Classifier</h1>
    <p>Upload a photo or send live video of a cat, dog, bird, or horse to the FPGA{hosted ? ', or watch the FPGA board\'s camera' : ''}.</p>
  </section>

  <fieldset class="input-modes" disabled={busy}>
    <legend>Input mode</legend>
    <div class="animals">
      <label class:chosen={inputMode === 'photo'}><input type="radio" name="input-mode" value="photo" bind:group={inputMode} />Picture mode</label>
      <label class:chosen={inputMode === 'video'}><input type="radio" name="input-mode" value="video" bind:group={inputMode} />Video mode</label>
      {#if hosted}<label class:chosen={inputMode === 'watch'}><input type="radio" name="input-mode" value="watch" bind:group={inputMode} />Watch FPGA camera</label>{/if}
    </div>
  </fieldset>
  {#if requiresAccessKey && inputMode !== 'watch'}
    <label>Camera access key <input type="password" autocomplete="off" bind:value={accessKey} /></label>
  {/if}

  {#if inputMode === 'watch'}
    <CameraStream />
  {:else if inputMode === 'video'}
    <LiveVideo {hosted} {requiresAccessKey} {accessKey} />
  {:else}
  <div class="workspace">
    <!-- The left panel follows three states: choose a file, adjust the square,
         then preview/submit. Disabled controls prevent mutation during upload. -->
    <section class="panel controls" aria-label="Image controls">
      <h2>Your image</h2>
      <PhotoCamera disabled={busy || loading} onCapture={loadImage} />
      <label class="upload" class:disabled={busy || loading}>
        <!-- Keep a native file input for mobile pickers and keyboard access.
             CSS stretches the transparent input across the styled label. -->
        <span class="upload-icon" aria-hidden="true">＋</span>
        <strong>{loading ? 'Opening image…' : 'Upload an image'}</strong>
        <span>JPEG, PNG, WebP, AVIF, or BMP · up to 30 MB</span>
        <input type="file" accept="image/jpeg,image/png,image/webp,image/avif,image/bmp" onchange={event => loadImage(event.currentTarget.files?.[0])} disabled={busy || loading} />
      </label>
      <p class="hint">Minimum 320 × 320 pixels. Any starting aspect ratio.</p>
      <fieldset disabled={busy}>
        <!-- Radio group values are numeric protocol class IDs. The chosen
             class is an expected label for evaluation, not a browser inference. -->
        <legend>What's in the photo?</legend>
        <div class="animals">
          {#each animals as item}
            <label class:chosen={animal === item.id}>
              <input type="radio" name="animal" value={item.id} bind:group={animal} />{item.name}
            </label>
          {/each}
        </div>
        <p class="hint">Your label is sent as the expected class; the photo is classified on the FPGA.</p>
      </fieldset>

      {#if image && !cropped}
        <!-- Size is constrained in source pixels. A position slider is disabled
             when the square fills that axis, since there is no space to move. -->
        <fieldset disabled={busy || loading} class="crop-controls">
          <legend>Frame a square</legend>
          <label for="size">Crop size <span>{crop.size} × {crop.size} px</span></label>
          <input id="size" type="range" min="320" max={Math.min(width, height)} step="1" bind:value={side} />
          <label for="horizontal">Horizontal position</label>
          <input id="horizontal" type="range" min="0" max="100" step="0.1" bind:value={x} disabled={crop.size === width} />
          <label for="vertical">Vertical position</label>
          <input id="vertical" type="range" min="0" max="100" step="0.1" bind:value={y} disabled={crop.size === height} />
          <button class="primary" onclick={() => { cropped = true; error = ''; message = ''; }}>Use this crop</button>
        </fieldset>
      {:else if cropped}
        <fieldset disabled={busy || loading}>
          <legend>Upload format</legend>
          {#if jpegAvailable}
            <label><input type="checkbox" bind:checked={jpeg} onchange={() => { error = ''; message = ''; }} /> JPEG compression</label>
          {/if}
          {#if jpeg && jpegAvailable}
            <label for="quality">JPEG quality <span>{quality}%</span></label>
            <input id="quality" type="range" min="1" max="100" step="1" bind:value={quality} />
          {:else}
            <label for="depth">{depth}-bit <span>{depth === 16 ? 'RGB565' : 'RGB888'}</span></label>
            <input id="depth" type="range" min="16" max="24" step="8" bind:value={depth} />
            <div class="range-labels"><span>16-bit · 200 KiB</span><span>24-bit · 300 KiB</span></div>
          {/if}
          <button class="secondary" onclick={() => { cropped = false; message = ''; error = ''; }}>Adjust crop</button>
          <button class="primary" onclick={submit} disabled={!prepared || preparing}>{preparing ? 'Compressing…' : 'Submit image'}</button>
        </fieldset>
      {/if}
      <div aria-live="polite" aria-atomic="true">
        <!-- Announce status updates accessibly without moving keyboard focus.
             Upload progress and downstream SPI verification are separate phases. -->
        {#if busy}
          {#if hosted}<p class="status">Waiting for the FPGA receipt…</p>
          {:else}<p class="status">{progress < 100 ? `Uploading… ${progress}%` : 'Upload complete. Sending over SPI and checking receipt…'}</p><progress value={progress} max="100" aria-label="Upload progress"></progress>{/if}
        {/if}
        {#if error}<p class="error" role="alert">{error}</p>{/if}
        {#if message}<p class="success">{message}</p>{/if}
        <TransferTiming {timing} />
      </div>
    </section>

    <section class="panel preview" aria-label="Image preview">
      <!-- Preview mode shows the small, encoded-then-decoded output. Edit mode
           shows the original image with an editable crop overlay. -->
      <div class="preview-heading"><h2>{cropped ? 'Ready to send' : 'Find your frame'}</h2><span class="badge">{cropped ? '320 × 320' : '1 : 1 CROP'}</span></div>
      {#if image && crop}
        {#if cropped && prepared}
          <div class="output"><img src={prepared.preview} alt="Cropped 320 by 320 upload preview" /></div>
          <p class="caption">{prepared.blob ? `JPEG at ${quality}%` : `${depth}-bit`} upload preview · {((prepared.blob?.size ?? prepared.bytes.length) / 1024).toFixed(1)} KiB</p>
        {:else}
          <!-- Keep the displayed source aspect ratio and cap its height through
               a proportional max-width. Overlay percentages then stay aligned
               even for a tall portrait in a narrow mobile panel. -->
          <div class="crop-stage" style:aspect-ratio={`${width} / ${height}`} style:max-width={`min(100%, ${500 * width / height}px)`}>
            <img src={source} alt="Original upload with a square crop outline" draggable="false" />
            <div
              class="crop-box"
              class:pannable={canPan}
              class:panning={pan !== null}
              aria-hidden="true"
              onpointerdown={startPan}
              onpointermove={movePan}
              onpointerup={endPan}
              onpointercancel={endPan}
              onlostpointercapture={endPan}
              style:left={`${crop.x / width * 100}%`}
              style:top={`${crop.y / height * 100}%`}
              style:width={`${crop.size / width * 100}%`}
              style:height={`${crop.size / height * 100}%`}
            ></div>
            <!-- The overlay does not crop the source DOM image; the identical
                 pixel rectangle is passed to canvas when the crop is confirmed. -->
          </div>
          <p class="caption">{filename} · {width} × {height} px<br />Drag the crop box to move it, or use the sliders to position and resize it.</p>
        {/if}
      {:else}
        <div class="empty"><div class="frame" aria-hidden="true">◈</div><h3>Room for your subject.</h3><p>Your photo and square crop preview<br />will appear here.</p></div>
      {/if}
      <!-- Shown beside the photo so the result stays in view on narrow screens. -->
      <div aria-live="polite" aria-atomic="true">
        {#if busy}<p class="status preview-result">Sending to the FPGA…</p>
        {:else if lastPhotoClass}<p class="status preview-result">Last submitted photo classification<strong class="prediction">{lastPhotoClass}</strong></p>{/if}
      </div>
      <div class="preview-footer"><span>PROCESSED IN YOUR BROWSER</span><span>320 × 320 PX OUTPUT</span></div>
    </section>
  </div>
  {/if}
  <footer>Browser → HTTP upload → ESP32 → SPI → FPGA</footer>
</main>

<style>
  .input-modes {
    max-width: 360px;
    margin: 0 0 24px;
  }

  .input-modes .animals {
    grid-template-columns: repeat(2, 1fr);
  }
</style>
