import { test, expect } from '@playwright/test';

// Manufacture a solid-color PNG in the same browser used by the test. Known
// RGB channels make the raw upload bytes predictable without shipping photo
// fixtures. Base64 here is only for moving a TEST fixture to Node; production
// uploads remain binary multipart data, not Base64.
async function upload(page, width, height, color = 'rgb(19, 37, 71)') {
  const encoded = await page.evaluate(({ width, height, color }) => {
    const canvas = document.createElement('canvas');
    canvas.width = width; canvas.height = height;
    const context = canvas.getContext('2d');
    context.fillStyle = color; context.fillRect(0, 0, width, height);
    return canvas.toDataURL('image/png').split(',')[1];
  }, { width, height, color });
  await page.locator('input[type=file]').setInputFiles({ name: 'animal.png', mimeType: 'image/png', buffer: Buffer.from(encoded, 'base64') });
  // Playwright injects the fixture into the native input, exercising the real
  // change handler, browser decode, validation, and Svelte state transitions.
}

test.beforeEach(async ({ page }) => {
  // Intercept before navigation so the onMount status check never requires
  // physical hardware. Tests add their own upload responses where needed.
  await page.route('**/api/status', route => route.fulfill({ json: { fpgaReady: true, jpegUpload: true, videoDisplayed: 255 } }));
  await page.goto('/');
});

test('rejects either dimension below 320', async ({ page }) => {
  // A rejected source must not expose crop confirmation. Testing both axes
  // catches checks that accidentally validate only width or only height.
  await upload(page, 800, 319);
  await expect(page.getByRole('alert')).toContainText('at least 320');
  await expect(page.getByRole('button', { name: 'Use this crop' })).toHaveCount(0);
  await upload(page, 319, 800);
  await expect(page.getByRole('alert')).toContainText('at least 320');
});

test('video sends after acceptance and counts LCD completions separately across rollover', async ({ page }) => {
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = 640;
    canvas.height = 480;
    const context = canvas.getContext('2d');
    window.testCamera = canvas.captureStream(30);
    let shade = 0;
    function draw() {
      context.fillStyle = `rgb(${shade++ % 256}, 37, 71)`;
      context.fillRect(0, 0, canvas.width, canvas.height);
      if (window.testCamera.active) requestAnimationFrame(draw);
    }
    draw();
    navigator.mediaDevices.getUserMedia = async () => window.testCamera;
  });

  let requests = 0;
  let releaseFirst;
  const firstReceipt = new Promise(resolve => { releaseFirst = resolve; });
  let releaseSecond;
  const secondReceipt = new Promise(resolve => { releaseSecond = resolve; });
  let releaseThird;
  const thirdReceipt = new Promise(resolve => { releaseThird = resolve; });
  await page.route('**/api/image?**', async route => {
    const request = route.request();
    const url = new URL(request.url());
    expect(url.searchParams.get('mode')).toBe('video');
    expect(url.searchParams.get('depth')).toBe('16');
    const body = request.postDataBuffer();
    const boundary = request.headers()['content-type'].split('boundary=')[1];
    const start = body.indexOf('\r\n\r\n') + 4;
    const end = body.indexOf(Buffer.from(`\r\n--${boundary}`), start);
    expect(end - start).toBe(320 * 320 * 2);
    const frame = ++requests;
    if (frame === 1) await firstReceipt;
    if (frame === 2) await secondReceipt;
    if (frame === 3) await thirdReceipt;
    await route.fulfill({ json: { ok: true, spiBytes: 204800, crcVerified: true, videoDisplayed: frame < 3 ? 255 : 0,
      classification: frame === 1 ? 'bird' : 'cat' } });
  });

  await page.getByText('Video mode', { exact: true }).click();
  await page.getByRole('checkbox', { name: 'JPEG compression' }).uncheck();
  await page.getByRole('button', { name: 'Start video' }).click();
  await expect.poll(() => requests).toBe(1);
  // Keep the receipt pending while fresh camera frames become available.
  await page.waitForTimeout(300);
  expect(requests).toBe(1);
  releaseFirst();
  await expect.poll(() => requests).toBeGreaterThan(1);
  await expect(page.getByText(/LCD displayed 0/)).toBeVisible();
  await expect(page.getByText(/Latest frame/)).toContainText('bird');
  releaseSecond();
  await expect.poll(() => requests).toBe(3);
  await expect(page.getByText(/FPGA accepted 2/)).toBeVisible();
  await expect(page.getByText(/Latest frame/)).toContainText('cat');
  await expect(page.getByText(/LCD displayed 0/)).toBeVisible();
  releaseThird();
  await expect(page.getByText(/LCD displayed 1/)).toBeVisible();
  await page.getByText('Picture mode', { exact: true }).click();
  expect(await page.evaluate(() => window.testCamera.getVideoTracks()[0].readyState)).toBe('ended');
  await expect(page.locator('input[type=file]:not([capture])')).toBeVisible();
});

test('taking a picture opens the device camera and releases it after capture', async ({ page }, testInfo) => {
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = 400;
    navigator.mediaDevices.getUserMedia = async ({ video }) => {
      window.testFacing = video.facingMode;
      window.testPhotoCamera = canvas.captureStream();
      canvas.getContext('2d').fillRect(0, 0, 400, 400);
      return window.testPhotoCamera;
    };
  });
  const camera = page.getByRole('combobox', { name: 'Camera' });
  await expect(camera).toHaveValue(testInfo.project.use.isMobile ? 'environment' : '');
  if (!testInfo.project.use.isMobile) await camera.selectOption('user');
  await page.getByRole('button', { name: 'Take a picture' }).click();
  await expect(page.locator('video[aria-label="Photo camera preview"]')).toBeVisible();
  expect(await page.evaluate(() => window.testFacing)).toEqual({ exact: testInfo.project.use.isMobile ? 'environment' : 'user' });
  await page.getByRole('button', { name: 'Capture photo' }).click();
  await expect(page.getByRole('button', { name: 'Use this crop' })).toBeVisible();
  expect(await page.evaluate(() => window.testPhotoCamera.getVideoTracks()[0].readyState)).toBe('ended');
});

test('video releases the camera after 15 minutes', async ({ page }, testInfo) => {
  await page.clock.install();
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    window.testCamera = canvas.captureStream();
    canvas.getContext('2d').fillRect(0, 0, 1, 1);
    navigator.mediaDevices.getUserMedia = async ({ video }) => {
      window.testFacing = video.facingMode;
      return window.testCamera;
    };
  });
  await page.route('**/api/image?**', route => route.fulfill({ json: { ok: true } }));
  await page.getByText('Video mode', { exact: true }).click();
  const camera = page.getByRole('combobox', { name: 'Camera' });
  await expect(camera).toHaveValue(testInfo.project.use.isMobile ? 'environment' : '');
  if (!testInfo.project.use.isMobile) await camera.selectOption('user');
  await page.getByRole('button', { name: 'Start video' }).click();
  await expect(page.getByRole('button', { name: 'Stop video' })).toBeVisible();
  expect(await page.evaluate(() => window.testFacing)).toEqual({ exact: testInfo.project.use.isMobile ? 'environment' : 'user' });
  await page.clock.fastForward(15 * 60 * 1000);
  await expect(page.getByRole('alert')).toContainText('Video stopped after 15 minutes');
  await expect(page.getByRole('button', { name: 'Start video' })).toBeEnabled();
  expect(await page.evaluate(() => window.testCamera.getVideoTracks()[0].readyState)).toBe('ended');
});

test('video sends JPEG at selectable quality and can switch back to RGB565', async ({ page }) => {
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = 320;
    const context = canvas.getContext('2d');
    const stream = canvas.captureStream(30);
    navigator.mediaDevices.getUserMedia = async () => stream;
    let shade = 0;
    function draw() {
      context.fillStyle = `rgb(${shade++ % 256}, 37, 71)`;
      context.fillRect(0, 0, 320, 320);
      if (stream.active) requestAnimationFrame(draw);
    }
    draw();
  });
  const formats = new Set();
  await page.route('**/api/image?**', async route => {
    const request = route.request();
    const params = new URL(request.url()).searchParams;
    expect(params.get('mode')).toBe('video');
    if (params.get('format') === 'jpeg') {
      const body = request.postDataBuffer();
      const start = body.indexOf('\r\n\r\n') + 4;
      const size = Number(params.get('bytes'));
      expect(body.subarray(start, start + 2)).toEqual(Buffer.from([255, 216]));
      expect(body.subarray(start + size - 2, start + size)).toEqual(Buffer.from([255, 217]));
      formats.add('jpeg');
    } else {
      expect(params.get('depth')).toBe('16');
      formats.add('raw');
    }
    await route.fulfill({ json: { ok: true, classification: 'cat' } });
  });
  await page.getByText('Video mode', { exact: true }).click();
  const compression = page.getByRole('checkbox', { name: 'JPEG compression' });
  await expect(compression).toBeChecked();
  await page.getByRole('slider', { name: /JPEG quality/ }).fill('45');
  await page.getByRole('button', { name: 'Start video' }).click();
  await expect.poll(() => formats.has('jpeg')).toBe(true);
  await compression.uncheck();
  await expect.poll(() => formats.has('raw')).toBe(true);
  await page.getByRole('button', { name: 'Stop video' }).click();
});

test('video falls back to RGB565 when the FPGA only supports raw video', async ({ page }) => {
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = 320;
    const context = canvas.getContext('2d');
    const stream = canvas.captureStream(30);
    navigator.mediaDevices.getUserMedia = async () => stream;
    let shade = 0;
    function draw() {
      context.fillStyle = `rgb(${shade++ % 256}, 37, 71)`;
      context.fillRect(0, 0, 320, 320);
      if (stream.active) requestAnimationFrame(draw);
    }
    draw();
  });
  const formats = [];
  await page.route('**/api/image?**', route => {
    const params = new URL(route.request().url()).searchParams;
    if (params.get('format') === 'jpeg') {
      formats.push('jpeg');
      return route.fulfill({ status: 502, json: { ok: false, code: 'jpeg-video-unsupported' } });
    }
    formats.push(params.get('depth'));
    return route.fulfill({ json: { ok: true, classification: 'cat' } });
  });
  await page.getByRole('radio', { name: 'Video mode' }).check();
  await page.getByRole('button', { name: 'Start video' }).click();
  await expect.poll(() => formats.slice(0, 2)).toEqual(['jpeg', '16']);
  await expect(page.getByText('The FPGA supports RGB565 video only.')).toBeVisible();
  const compression = page.getByRole('checkbox', { name: 'JPEG compression' });
  await expect(compression).not.toBeChecked();
  await expect(compression).toBeDisabled();
  await expect(page.getByRole('alert')).toHaveCount(0);
  await page.getByRole('button', { name: 'Stop video' }).click();
});

test('a failed video upload leaves the camera preview active', async ({ page }) => {
  await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    window.testCamera = canvas.captureStream();
    canvas.getContext('2d').fillRect(0, 0, 1, 1);
    navigator.mediaDevices.getUserMedia = async () => window.testCamera;
  });
  await page.route('**/api/image?**', route => route.fulfill({ status: 503, json: { error: 'ESP32 is offline.' } }));
  await page.getByText('Video mode', { exact: true }).click();
  await page.getByRole('button', { name: 'Start video' }).click();
  await expect(page.getByRole('alert')).toHaveText('ESP32 is offline.');
  await expect(page.locator('video')).toBeVisible();
  await expect(page.getByRole('button', { name: 'Retry ESP32 connection' })).toBeEnabled();
  expect(await page.evaluate(() => window.testCamera.getVideoTracks()[0].readyState)).toBe('live');
  await page.getByRole('button', { name: 'Stop video' }).click();
  expect(await page.evaluate(() => window.testCamera.getVideoTracks()[0].readyState)).toBe('ended');
});

for (const depth of [16, 24]) {
  // Reuse the complete UI flow for both formats on desktop and mobile (the two
  // projects in playwright.config.js). The assertions inspect outgoing bytes,
  // not merely whether the browser rendered a success label.
  test(`crops a portrait and uploads exact ${depth}-bit raw pixels`, async ({ page }) => {
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    let payload;
    await page.route('**/api/image?**', async route => {
      const request = route.request();
      const body = request.postDataBuffer();
      const headerEnd = body.indexOf('\r\n\r\n') + 4;
      // Our production form has exactly one file part. Locate its header/body
      // separator and following multipart boundary to isolate the raw pixels;
      // the whole HTTP request is larger because it also contains MIME framing.
      const boundary = request.headers()['content-type'].split('boundary=')[1];
      const end = body.indexOf(Buffer.from(`\r\n--${boundary}`), headerEnd);
      payload = { bytes: body.subarray(headerEnd, end), url: request.url() };
      await route.fulfill({ json: { ok: true, spiBytes: 320 * 320 * (depth / 8), crcVerified: true, classification: 'dog' } });
      // This simulates the device's verified receipt; it does not emulate SPI.
    });
    await upload(page, 480, 1000);
    await expect(page.getByRole('button', { name: 'Use this crop' })).toBeVisible();
    const stage = await page.locator('.crop-stage').boundingBox();
    // A tall source must retain its aspect ratio so overlay percentages match
    // the source rectangle. Stretching it could make the crop look misleading.
    expect(stage.width / stage.height).toBeCloseTo(480 / 1000, 2);
    await page.locator('#size').fill('320');
    await page.locator('#horizontal').fill('100');
    await page.locator('#vertical').fill('100');
    // Exercise the smallest legal square at the far end of both travel ranges.
    await page.getByRole('button', { name: 'Use this crop' }).click();
    await page.getByRole('checkbox', { name: 'JPEG compression' }).uncheck();
    await page.locator('#depth').fill(String(depth));
    await expect(page.locator('.caption')).toContainText(`${depth}-bit`);
    const dimensions = await page.locator('.output img').evaluate(img => ({ width: img.naturalWidth, height: img.naturalHeight }));
    expect(dimensions).toEqual({ width: 320, height: 320 });
    await page.getByText('Horse', { exact: true }).click();
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.locator('.success')).toContainText('verified by CRC-32');
    await expect(page.getByText(/Last submitted photo/)).toContainText('dog');
    expect(payload.url).toContain(`depth=${depth}&animal=3`);
    expect(payload.bytes.length).toBe(320 * 320 * depth / 8);
    // The known [19,37,71] source packs to 0x1128 at RGB565 precision, or the
    // identical three channel bytes at RGB888 precision. No alpha/file header.
    expect([...payload.bytes.subarray(0, depth / 8)]).toEqual(depth === 16 ? [0x11, 0x28] : [19, 37, 71]);
    expect(errors).toEqual([]);
    expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
    // Long controls and the preview must stay within the viewport width.
  });
}

test('landscape crop respects its minimum and can be adjusted after preview', async ({ page }) => {
  // One axis is exactly 320: the square cannot become smaller, but the user can
  // still move it along the wide axis and return from preview to edit mode.
  await upload(page, 800, 320, 'red');
  await expect(page.locator('#size')).toHaveAttribute('min', '320');
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.locator('.output img')).toBeVisible();
  await page.getByRole('button', { name: 'Adjust crop' }).click();
  await expect(page.locator('.crop-stage')).toBeVisible();
});

test('dragging the crop box keeps both position sliders in sync', async ({ page }, testInfo) => {
  await upload(page, 640, 480);
  await page.locator('#size').fill('320');
  const stage = page.locator('.crop-stage');
  await stage.scrollIntoViewIfNeeded();
  const bounds = await stage.boundingBox();
  const start = { x: bounds.x + bounds.width / 2, y: bounds.y + bounds.height / 2 };
  const end = { x: start.x + bounds.width * 0.4, y: start.y - bounds.height * 0.25 };

  if (testInfo.project.name === 'mobile') {
    const touch = await page.context().newCDPSession(page);
    await touch.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [start] });
    await touch.send('Input.dispatchTouchEvent', { type: 'touchMove', touchPoints: [end] });
    await touch.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
    await touch.detach();
  } else {
    await page.mouse.move(start.x, start.y);
    await page.mouse.down();
    await page.mouse.move(end.x, end.y);
    await page.mouse.up();
  }

  await expect(page.locator('#horizontal')).toHaveValue('100');
  await expect(page.locator('#vertical')).toHaveValue('0');
  await expect(page.locator('.crop-box')).not.toHaveClass(/panning/);
  await expect(page.locator('#size')).toHaveValue('320');
});

test('device failures do not show success and allow retry', async ({ page }) => {
  // HTTP onload still fires for status 502. The UI must recognize the JSON
  // failure, avoid claiming delivery, and clear busy so retry remains possible.
  await page.route('**/api/image?**', route => route.fulfill({ status: 502, json: { ok: false, error: 'No IMAGE receipt from FPGA.' } }));
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await page.getByRole('button', { name: 'Submit image' }).click();
  await expect(page.getByRole('alert')).toHaveText('No IMAGE receipt from FPGA.');
  await expect(page.locator('.success')).toHaveCount(0);
  await expect(page.getByRole('button', { name: 'Submit image' })).toBeEnabled();
});

test('uploads baseline 4:2:0 JPEG with the selected quality and shows delivery timing', async ({ page }) => {
  const payloads = [];
  await page.route('**/api/image?**', async route => {
    const request = route.request();
    const body = request.postDataBuffer();
    const begin = body.indexOf('\r\n\r\n') + 4;
    const boundary = request.headers()['content-type'].split('boundary=')[1];
    const end = body.indexOf(Buffer.from(`\r\n--${boundary}`), begin);
    const bytes = body.subarray(begin, end);
    const params = new URL(request.url()).searchParams;
    expect(params.get('format')).toBe('jpeg');
    expect(Number(params.get('bytes'))).toBe(bytes.length);
    expect(body.subarray(0, begin).toString()).toContain('Content-Type: image/jpeg');
    payloads.push(bytes);
    await route.fulfill({ json: { ok: true, spiBytes: bytes.length, crcVerified: true, spiPayloadMs: 5.4 } });
  });

  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.getByRole('checkbox', { name: 'JPEG compression' })).toBeChecked();
  const quality = page.getByLabel('JPEG quality');
  await expect(quality).toHaveValue('95');
  for (const value of [95, 30]) {
    await quality.fill(String(value));
    await expect(page.locator('.caption')).toContainText(`JPEG at ${value}%`);
    const sample = await page.locator('.output img').evaluate(async img => {
      await img.decode();
      const canvas = document.createElement('canvas');
      canvas.width = canvas.height = 320;
      const context = canvas.getContext('2d');
      context.drawImage(img, 0, 0);
      return [...context.getImageData(160, 160, 1, 1).data].slice(0, 3);
    });
    for (const [channel, expected] of [19, 37, 71].entries()) {
      expect(Math.abs(sample[channel] - expected)).toBeLessThan(15);
    }
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.locator('.success')).toContainText(/FPGA responded in [\d.]+ ms/);
    await expect(page.locator('.success')).toContainText('SPI payload: 5.4 ms.');
  }
  const quantizers = [];
  for (const bytes of payloads) {
    expect([...bytes.subarray(0, 2)]).toEqual([0xff, 0xd8]);
    expect([...bytes.subarray(-2)]).toEqual([0xff, 0xd9]);
    const segments = new Map();
    const quantTables = [];
    for (let offset = 2; offset + 4 <= bytes.length && bytes[offset + 1] !== 0xda;) {
      expect(bytes[offset]).toBe(0xff);
      const length = bytes.readUInt16BE(offset + 2);
      const marker = bytes[offset + 1];
      const payload = bytes.subarray(offset + 4, offset + 2 + length);
      if (marker === 0xdb) quantTables.push(payload);
      segments.set(marker, payload);
      offset += 2 + length;
    }
    const frame = segments.get(0xc0);
    expect(frame).toBeDefined();
    expect([...frame.subarray(0, 6)]).toEqual([8, 1, 64, 1, 64, 3]);
    expect([frame[7], frame[10], frame[13]]).toEqual([0x22, 0x11, 0x11]);
    // The FPGA loads only one 8-bit quantization table per DQT segment.
    expect(quantTables.map(table => [table[0], table.length])).toEqual([[0, 65], [1, 65]]);
    quantizers.push(quantTables[0][1]);
  }
  expect(quantizers[0]).toBeLessThan(quantizers[1]);
});
