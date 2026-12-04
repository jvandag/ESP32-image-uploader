<script>
  // This component owns the editing workflow and HTTP lifecycle. image.js owns
  // the pixel math, while the ESP32 owns SPI delivery and receipt verification.
  import { onMount } from 'svelte';
  import { DEFAULT_QUALITY, FORMATS, MAX_FILE_BYTES, cropRectangle, prepareImage, validateDimensions } from './image.js';

  // These IDs are protocol values, not UI positions. Keep them synchronized
  // with the FPGA's class_names array even if the labels are reordered later.
  const animals = [{ name: 'Bird', id: 0 }, { name: 'Cat', id: 1 }, { name: 'Dog', id: 2 }, { name: 'Horse', id: 3 }];
  // Svelte 5 $state tracks changes and updates bound controls/the preview.
  // image is the decoded browser object; source is its temporary blob URL.
  let image = $state(null), source = $state(''), filename = $state('');
  // width/height/side are ORIGINAL pixels. Slider x/y are percentages, not
  // pixels; cropRectangle translates them into legal top-left coordinates.
  let width = $state(0), height = $state(0), side = $state(320);
  let x = $state(50), y = $state(50), animal = $state(1);
  // Upload format (a FORMATS key) and JPEG quality. JPEG is the default; if the
  // FPGA reports no JPEG decoder, the page falls back to raw 16-bit unless the
  // user has already picked a format themselves.
  let format = $state('jpeg'), quality = $state(DEFAULT_QUALITY), formatPicked = false;
  let fpgaJpeg = $state(null);
  // Timings of the last successful upload, for the report under the message.
  let timing = $state(null);
  let directAvailable = $state(false), directPost = $state(true);
  // cropped selects edit vs preview mode; prepared holds {bytes,preview}.
  // loading covers local file decode; busy covers upload plus the SPI receipt.
  let cropped = $state(false), prepared = $state(null), busy = $state(false), loading = $state(false);
  let error = $state(''), message = $state(''), progress = $state(0), device = $state('Checking device…');
  // Incrementing this token prevents an older asynchronous decode from winning
  // if another selection is started before it finishes.
  let generation = 0;
  // $derived recalculates only from its reactive dependencies. Avoid invoking
  // the dimension validator before a valid image has supplied width/height.
  const crop = $derived(width >= 320 ? cropRectangle(width, height, side, x, y) : null);

  $effect(() => {
    // Once the crop is confirmed, changing the format or JPEG quality
    // regenerates BOTH the upload bytes and the visible preview, here on the
    // phone or computer. There is no server-side conversion. Leaving preview
    // mode drops prepared data so Submit cannot use an old crop.
    if (cropped && image && crop) {
      try { prepared = prepareImage(image, crop, format, quality); }
      catch (e) { error = e.message; prepared = null; }
    } else prepared = null;
  });

  onMount(() => {
    // A one-time, best-effort status probe. Failure does not disable local
    // editing: users can crop offline and connect to the ESP32 before Submit.
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 5000);
    fetch('/api/status', { signal: controller.signal }).then(async (r) => {
      if (!r.ok) throw new Error();
      const status = await r.json();
      device = status.fpgaReady ? 'ESP32 connected · FPGA ready' : 'ESP32 connected · FPGA unavailable';
      // The uploader reports false when the FPGA is busy or disconnected.
      // Keep JPEG selected on this firmware and treat capability as unknown
      // until the FPGA responds as ready.
      const reportsJpeg = typeof status.fpgaJpeg === 'boolean';
      fpgaJpeg = reportsJpeg ? (status.fpgaReady ? status.fpgaJpeg : null) : false;
      directAvailable = status.directUpload === true;
      if (!reportsJpeg && !formatPicked) format = 'raw16';
    }).catch(() => { device = 'Device unavailable · editing works offline'; }).finally(() => clearTimeout(timeout));
    // Cleanup when the component is removed: stop the probe and release the
    // latest blob URL so its underlying file need not remain pinned in memory.
    return () => { controller.abort(); if (source) URL.revokeObjectURL(source); };
  });

  async function loadFile(event) {
    const file = event.currentTarget.files?.[0];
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
      cropped = false; prepared = null;
    } catch (e) {
      // Revoke only the rejected candidate URL. Token checks prevent a stale
      // decode from overwriting a more recent file's error/loading state.
      if (url) URL.revokeObjectURL(url);
      if (token === generation) error = e.message || 'This image could not be opened.';
    } finally { if (token === generation) loading = false; }
  }

  function pickFormat(value) { format = value; formatPicked = true; }

  // ms with one decimal; Mbit/s from bytes and ms.
  const ms = (t) => `${t.toFixed(1)} ms`;
  const rate = (bytes, t) => (t > 0 ? `${(bytes * 8 / t / 1000).toFixed(1)} Mbit/s` : '');

  function submit() {
    if (!prepared || busy) return;
    busy = true; error = ''; message = ''; progress = 0; timing = null;
    const direct = directAvailable && directPost;
    const sent = { format, quality, bytes: prepared.bytes.length, encodeMs: prepared.encodeMs, direct };
    const jpeg = format === 'jpeg';
    const file = new Blob([prepared.bytes], { type: jpeg ? 'image/jpeg' : 'application/octet-stream' });
    const body = direct ? file : new FormData();
    if (body instanceof FormData) {
      body.append('image', file, jpeg ? 'image.jpg' : 'image.rgb');
    }
    const request = new XMLHttpRequest();
    // XMLHttpRequest exposes upload progress consistently. This one-shot HTTP
    // request needs no WebSocket session. Metadata stays in URL query params
    // so the ESP32 knows the allocation size at the first upload callback.
    // depth= is kept for raw formats so older ESP32 firmware still works.
    const depthArg = jpeg ? '' : `&depth=${FORMATS[format].depth}`;
    const qualityArg = jpeg ? `&quality=${quality}` : '';
    if (direct) {
      request.open('POST', '/api/image/direct');
      request.setRequestHeader('Content-Type', file.type);
      request.setRequestHeader('X-Image-Format', format);
      request.setRequestHeader('X-Image-Animal', String(animal));
      if (jpeg) request.setRequestHeader('X-Jpeg-Quality', String(quality));
    } else {
      request.open('POST', `/api/image?format=${format}&size=${prepared.bytes.length}&animal=${animal}${depthArg}${qualityArg}`);
    }
    request.timeout = 90000;
    // Allow time for Wi-Fi plus the FPGA readiness/transfer/receipt stages.
    // Time from send() until the browser has handed the whole body to the
    // network (upload.onload) = this device's transmit time to the ESP32.
    let start = 0, uploaded = 0;
    request.upload.onload = () => { uploaded = performance.now(); };
    request.upload.onprogress = (event) => {
      // 100% means the HTTP BODY was sent, not that the FPGA verified delivery.
      // The busy state persists until the final response/error/timeout arrives.
      if (event.lengthComputable) progress = Math.round(event.loaded / event.total * 100);
    };
    request.onload = () => {
      try {
        const result = JSON.parse(request.responseText);
        // An HTTP response can still represent failure. Only the explicit
        // successful device result reports that the FPGA's count/CRC matched.
        if (request.status !== 200 || !result.ok) throw new Error(result.error || 'The device could not forward the image.');
        const done = performance.now();
        message = `Image received by the FPGA. All ${result.spiBytes.toLocaleString()} SPI bytes verified by CRC-32.`;
        timing = { ...sent, uploadMs: (uploaded || done) - start, totalMs: done - start, device: result };
      } catch (e) { error = e.message || 'Unexpected response from the ESP32.'; }
    };
    request.onerror = () => { error = 'Connection lost. Reconnect to the ESP32 and try again.'; };
    // Network errors/timeouts are distinct from a well-formed HTTP error JSON.
    request.ontimeout = () => { error = 'The device timed out. Check the FPGA and its SPI wiring before retrying.'; };
    request.onloadend = () => { busy = false; };
    start = performance.now();
    request.send(body);
  }
</script>

<svelte:head><title>Animal Image Uploader</title></svelte:head>

<!-- The document shell is deliberately static/offline-friendly. All assets are
     bundled into LittleFS; no online font or image service is needed. -->
<main>
  <header>
    <div class="brand"><span class="mark" aria-hidden="true">◈</span> FIELD / IMAGE LINK</div>
    <p class="connection">{device}</p>
  </header>
  <section class="intro">
    <p class="eyebrow">ESP32 ANIMAL CLASSIFIER</p>
    <h1>A photo, ready<br />for the next step.</h1>
    <p>Choose a bird, cat, dog, or horse. Frame your image, choose how to send it, and send it to your device.</p>
  </section>

  <div class="workspace">
    <!-- The left panel follows three states: choose a file, adjust the square,
         then preview/submit. Disabled controls prevent mutation during upload. -->
    <section class="panel controls" aria-label="Image controls">
      <h2>Your image</h2>
      <label class="upload" class:disabled={busy || loading}>
        <!-- Keep a native file input for mobile pickers and keyboard access.
             CSS stretches the transparent input across the styled label. -->
        <span class="upload-icon" aria-hidden="true">＋</span>
        <strong>{loading ? 'Opening image…' : image ? 'Choose another photo' : 'Choose a photo'}</strong>
        <span>JPEG, PNG, WebP, AVIF, or BMP · up to 30 MB</span>
        <input type="file" accept="image/jpeg,image/png,image/webp,image/avif,image/bmp" onchange={loadFile} disabled={busy || loading} />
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
        <!-- Format radio group: values are protocol names (format=...). Any
             change re-runs the preparation effect above, on this device. -->
        <fieldset disabled={busy || loading}>
          <legend>Upload format</legend>
          <div class="choices">
            {#each Object.entries(FORMATS) as [value, item]}
              <label class:chosen={format === value}>
                <input type="radio" name="format" {value} checked={format === value} onchange={() => pickFormat(value)} />{item.label}
              </label>
            {/each}
          </div>
          {#if format === 'jpeg'}
            <label for="quality">JPEG quality <span>{quality}</span></label>
            <input id="quality" type="range" min="10" max="100" step="1" bind:value={quality} />
            <div class="range-labels"><span>10 · smallest</span><span>100 · sharpest</span></div>
            <p class="hint">Compressed on your phone or computer as a baseline 4:2:0 JPEG; the FPGA decodes it in hardware. Raise the quality, or send raw pixels, if accuracy suffers.</p>
            {#if fpgaJpeg === false}<p class="protocol-note">The FPGA reports no JPEG decoder. Load the JPEG-capable bitstream and app, or choose a raw format.</p>{/if}
          {:else}
            <p class="hint">Resizing and color conversion happen on your phone or computer. {FORMATS[format].detail}.</p>
            {#if format === 'raw24'}<p class="protocol-note">The ESP32 forwards 24-bit pixels over SPI unchanged. The FPGA receiver must support RGB888.</p>{/if}
          {/if}
          {#if directAvailable}
            <label><input type="checkbox" bind:checked={directPost} /> Use direct HTTP POST</label>
          {/if}
          <button class="secondary" onclick={() => { cropped = false; message = ''; error = ''; }}>Adjust crop</button>
          <button class="primary" onclick={submit} disabled={!prepared || busy || loading}>{busy ? 'Sending image...' : 'Submit image'}</button>
        </fieldset>
      {/if}
      <div aria-live="polite" aria-atomic="true">
        <!-- Announce status updates accessibly without moving keyboard focus.
             Upload progress and downstream SPI verification are separate phases. -->
        {#if busy}<p class="status">{progress < 100 ? `Uploading… ${progress}%` : 'Upload complete. Sending over SPI and checking receipt…'}</p><progress value={progress} max="100" aria-label="Upload progress"></progress>{/if}
        {#if error}<p class="error" role="alert">{error}</p>{/if}
        {#if message}<p class="success">{message}</p>{/if}
        {#if timing}
          <!-- Browser-side times are measured here; device times come from the
               ESP32's reply (it also prints them on its serial port). -->
          <dl class="timing">
            <dt>{timing.format === 'jpeg' ? `JPEG q${timing.quality} on this device` : 'Pixels on this device'}</dt>
            <dd>{ms(timing.encodeMs)} · {(timing.bytes / 1024).toFixed(1)} KiB</dd>
            <dt>Upload to ESP32 ({timing.direct ? 'direct POST' : 'multipart'})</dt>
            <dd>{ms(timing.uploadMs)} · {rate(timing.bytes, timing.uploadMs)}</dd>
            {#if timing.device.receiveMs !== undefined}
              <dt>ESP32 receive</dt><dd>{ms(timing.device.receiveMs)}</dd>
              <dt>ESP32 → FPGA</dt>
              <dd>{ms(timing.device.fpgaMs)} · SPI {ms(timing.device.spiMs)}{timing.device.displaySpiMs ? ` + display pass ${ms(timing.device.displaySpiMs)}` : ''}</dd>
            {/if}
            {#if Number.isFinite(timing.device.espTotalMs)}
              <dt>ESP32 total</dt><dd>{ms(timing.device.espTotalMs)}</dd>
            {/if}
            <dt>Round trip</dt><dd>{ms(timing.totalMs)}</dd>
          </dl>
        {/if}
      </div>
    </section>

    <section class="panel preview" aria-label="Image preview">
      <!-- Preview mode shows the small, encoded-then-decoded output. Edit mode
           shows the original image with a purely visual crop overlay. -->
      <div class="preview-heading"><h2>{cropped ? 'Ready to send' : 'Find your frame'}</h2><span class="badge">{cropped ? '320 × 320' : '1 : 1 CROP'}</span></div>
      {#if image && crop}
        {#if cropped && prepared}
          <div class="output"><img src={prepared.preview} alt="Cropped 320 by 320 preview in the selected upload format" /></div>
          <p class="caption">{format === 'jpeg' ? `JPEG q${quality} (4:2:0)` : FORMATS[format].label} upload preview · {(prepared.bytes.length / 1024).toFixed(1)} KiB</p>
        {:else}
          <!-- Keep the displayed source aspect ratio and cap its height through
               a proportional max-width. Overlay percentages then stay aligned
               even for a tall portrait in a narrow mobile panel. -->
          <div class="crop-stage" style:aspect-ratio={`${width} / ${height}`} style:max-width={`min(100%, ${500 * width / height}px)`}>
            <img src={source} alt="Original upload with a square crop outline" />
            <div class="crop-box" style:left={`${crop.x / width * 100}%`} style:top={`${crop.y / height * 100}%`} style:width={`${crop.size / width * 100}%`} style:height={`${crop.size / height * 100}%`}><span></span></div>
            <!-- The overlay does not crop the source DOM image; the identical
                 pixel rectangle is passed to canvas when the crop is confirmed. -->
          </div>
          <p class="caption">{filename} · {width} × {height} px<br />Use the sliders to position and size your crop.</p>
        {/if}
      {:else}
        <div class="empty"><div class="frame" aria-hidden="true">◈</div><h3>Room for your subject.</h3><p>Your photo and square crop preview<br />will appear here.</p></div>
      {/if}
      <div class="preview-footer"><span>PROCESSED IN YOUR BROWSER</span><span>320 × 320 PX OUTPUT</span></div>
    </section>
  </div>
  <footer>Browser → HTTP upload → ESP32 → SPI → FPGA</footer>
</main>
