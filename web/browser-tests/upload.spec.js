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

// Capture the single multipart file part of the next /api/image POST and
// answer with `reply`. Returns an object that is filled in when it arrives.
async function capture(page, reply) {
  const payload = {};
  await page.route('**/api/image?**', async route => {
    const request = route.request();
    const body = request.postDataBuffer();
    const headerEnd = body.indexOf('\r\n\r\n') + 4;
    // Our production form has exactly one file part. Locate its header/body
    // separator and following multipart boundary to isolate the file bytes;
    // the whole HTTP request is larger because it also contains MIME framing.
    const boundary = request.headers()['content-type'].split('boundary=')[1];
    const end = body.indexOf(Buffer.from(`\r\n--${boundary}`), headerEnd);
    payload.bytes = body.subarray(headerEnd, end);
    payload.url = request.url();
    await route.fulfill({ json: reply });
    // This simulates the device's verified receipt; it does not emulate SPI.
  });
  return payload;
}

test.beforeEach(async ({ page }) => {
  // Intercept before navigation so the onMount status check never requires
  // physical hardware. Tests add their own upload responses where needed.
  await page.route('**/api/status', route => route.fulfill({ json: { fpgaReady: true, fpgaJpeg: true } }));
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

for (const depth of [16, 24]) {
  // Reuse the complete UI flow for both raw formats on desktop and mobile (the
  // two projects in playwright.config.js). The assertions inspect outgoing
  // bytes, not merely whether the browser rendered a success label.
  test(`crops a portrait and uploads exact ${depth}-bit raw pixels`, async ({ page }) => {
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    const payload = await capture(page, { ok: true, spiBytes: 320 * 320 * (depth / 8), crcVerified: true });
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
    await page.getByText(`Raw ${depth}-bit`, { exact: true }).click();
    await expect(page.locator('.caption')).toContainText(`Raw ${depth}-bit`);
    await expect(page.locator('#quality')).toHaveCount(0);
    const dimensions = await page.locator('.output img').evaluate(img => ({ width: img.naturalWidth, height: img.naturalHeight }));
    expect(dimensions).toEqual({ width: 320, height: 320 });
    await page.getByText('Horse', { exact: true }).click();
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.locator('.success')).toContainText('verified by CRC-32');
    const size = 320 * 320 * depth / 8;
    expect(payload.url).toContain(`format=raw${depth}&size=${size}&animal=3&depth=${depth}`);
    expect(payload.bytes.length).toBe(size);
    // The known [19,37,71] source packs to 0x1128 at RGB565 precision, or the
    // identical three channel bytes at RGB888 precision. No alpha/file header.
    expect([...payload.bytes.subarray(0, depth / 8)]).toEqual(depth === 16 ? [0x11, 0x28] : [19, 37, 71]);
    // An older device reply has no timing fields: only browser times show.
    await expect(page.locator('.timing')).toContainText('Upload to ESP32');
    await expect(page.locator('.timing')).not.toContainText('ESP32 → FPGA');
    expect(errors).toEqual([]);
    expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
    // Long controls and the preview must stay within the viewport width.
  });
}

test('JPEG is the default: baseline 4:2:0 at quality 95, with timings shown', async ({ page }) => {
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  const payload = await capture(page, {
    ok: true, format: 'jpeg', spiBytes: 4096, crcVerified: true,
    receiveMs: 41.2, fpgaMs: 12.5, spiMs: 3.4, displaySpiMs: 3.3, espTotalMs: 54.1, quad: true,
  });
  await upload(page, 640, 480);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.locator('#quality')).toHaveValue('95');
  await expect(page.locator('.caption')).toContainText('JPEG q95 (4:2:0)');
  // The preview is the JPEG file itself, decoded by the browser.
  expect(await page.locator('.output img').getAttribute('src')).toMatch(/^data:image\/jpeg;base64,/);
  await page.getByRole('button', { name: 'Submit image' }).click();
  await expect(page.locator('.success')).toContainText('verified by CRC-32');
  const bytes = payload.bytes;
  expect(payload.url).toContain(`format=jpeg&size=${bytes.length}&animal=1&quality=95`);
  expect(payload.url).not.toContain('depth=');
  // SOI ... EOI, and a baseline SOF0 for 320x320 with Y 2x2, Cb/Cr 1x1.
  expect([bytes[0], bytes[1]]).toEqual([0xff, 0xd8]);
  expect([bytes.at(-2), bytes.at(-1)]).toEqual([0xff, 0xd9]);
  const sof = bytes.indexOf(Buffer.from([0xff, 0xc0]));
  expect([...bytes.subarray(sof + 5, sof + 19)]).toEqual([0x01, 0x40, 0x01, 0x40, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1]);
  expect(bytes.indexOf(Buffer.from([0xff, 0xdd]))).toBe(-1);
  // A solid color compresses to a small file.
  expect(bytes.length).toBeLessThan(4000);
  const timing = page.locator('.timing');
  await expect(timing).toContainText('JPEG q95 on this device');
  await expect(timing).toContainText('41.2 ms');
  await expect(timing).toContainText('ESP32 total');
  await expect(timing).toContainText('54.1 ms');
  await expect(timing).toContainText('SPI 3.4 ms + display pass 3.3 ms');
  expect(errors).toEqual([]);
});

test('quality slider changes the JPEG that is sent', async ({ page }) => {
  // A photo-like gradient so quality makes a visible size difference.
  const payload = await capture(page, { ok: true, spiBytes: 1, crcVerified: true });
  const encoded = await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = 320;
    const context = canvas.getContext('2d');
    for (let y = 0; y < 320; y += 4) for (let x = 0; x < 320; x += 4) {
      context.fillStyle = `rgb(${x * 7 % 256}, ${y * 5 % 256}, ${(x * y) % 256})`;
      context.fillRect(x, y, 4, 4);
    }
    return canvas.toDataURL('image/png').split(',')[1];
  });
  await page.locator('input[type=file]').setInputFiles({ name: 'noise.png', mimeType: 'image/png', buffer: Buffer.from(encoded, 'base64') });
  await page.getByRole('button', { name: 'Use this crop' }).click();
  const kib = async () => Number((await page.locator('.caption').textContent()).match(/([\d.]+) KiB/)[1]);
  const high = await kib();
  await page.locator('#quality').fill('40');
  await expect(page.locator('.caption')).toContainText('JPEG q40');
  const low = await kib();
  expect(low).toBeLessThan(high);
  await page.getByRole('button', { name: 'Submit image' }).click();
  await expect(page.locator('.success')).toBeVisible();
  expect(payload.url).toContain('quality=40');
  expect(Math.abs(payload.bytes.length / 1024 - low)).toBeLessThan(0.1);
});

test('keeps JPEG selected when the uploader cannot reach the FPGA', async ({ page }) => {
  await page.route('**/api/status', route => route.fulfill({
    json: { fpgaReady: false, fpgaJpeg: false, directUpload: true },
  }));
  await page.reload();
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.getByRole('radio', { name: 'JPEG' })).toBeChecked();
  await expect(page.locator('#quality')).toHaveValue('95');
  await expect(page.getByRole('checkbox', { name: 'Use direct HTTP POST' })).toBeChecked();
});

test('falls back to raw 16-bit for a raw-only device without a JPEG status field', async ({ page }) => {
  await page.route('**/api/status', route => route.fulfill({ json: { fpgaReady: true } }));
  await page.goto('/');
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.locator('.caption')).toContainText('Raw 16-bit');
  // Picking JPEG anyway explains why it will not work.
  await page.getByText('JPEG', { exact: true }).click();
  await expect(page.locator('.protocol-note')).toContainText('no JPEG decoder');
});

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

test('direct POST sends the same JPEG bytes as multipart', async ({ page }) => {
  await page.route('**/api/status', route => route.fulfill({
    json: { fpgaReady: true, fpgaJpeg: true, directUpload: true },
  }));
  await page.reload();
  const receipt = { ok: true, spiBytes: 4096, crcVerified: true };
  const multipart = await capture(page, receipt);
  let direct;
  await page.route('**/api/image/direct', async route => {
    direct = route.request().postDataBuffer();
    expect(route.request().headers()).toMatchObject({
      'content-type': 'image/jpeg',
      'x-image-format': 'jpeg',
      'x-image-animal': '1',
      'x-jpeg-quality': '95',
    });
    await route.fulfill({ json: receipt });
  });
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  const option = page.getByRole('checkbox', { name: 'Use direct HTTP POST' });
  await expect(option).toBeChecked();
  await expect(page.locator("#quality")).toHaveValue("95");
  const submit = page.getByRole('button', { name: 'Submit image' });
  await submit.click();
  await expect(page.locator('.timing')).toContainText('Upload to ESP32 (direct POST)');
  await option.uncheck();
  await submit.click();
  await expect(page.locator('.timing')).toContainText('Upload to ESP32 (multipart)');
  expect(multipart.bytes.length).toBeGreaterThan(0);
  expect(direct).toEqual(multipart.bytes);
});

test('submit stays disabled until the ESP32 replies', async ({ page }) => {
  let requestCount = 0;
  let finish;
  const receipt = new Promise(resolve => { finish = resolve; });
  await page.route('**/api/image?**', async route => {
    ++requestCount;
    await receipt;
    await route.fulfill({ json: { ok: true, spiBytes: 4096, crcVerified: true } });
  });
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  const submit = page.getByRole('button', { name: 'Submit image', exact: true });
  try {
    await submit.evaluate(button => {
      for (let i = 0; i < 8; ++i) button.click();
    });
    await expect.poll(() => requestCount).toBe(1);
    await expect(page.getByRole('button', { name: 'Sending image...' })).toBeDisabled();
  } finally {
    finish();
  }
  await expect(page.locator('.success')).toBeVisible();
  await expect(submit).toBeEnabled();
  expect(requestCount).toBe(1);
});
