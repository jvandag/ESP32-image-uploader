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
  await page.route('**/api/status', route => route.fulfill({ json: { fpgaReady: true } }));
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
      await route.fulfill({ json: { ok: true, spiBytes: 320 * 320 * (depth / 8), crcVerified: true } });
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
    await page.locator('#depth').fill(String(depth));
    await expect(page.locator('.caption')).toContainText(`${depth}-bit`);
    const dimensions = await page.locator('.output img').evaluate(img => ({ width: img.naturalWidth, height: img.naturalHeight }));
    expect(dimensions).toEqual({ width: 320, height: 320 });
    await page.getByText('Horse', { exact: true }).click();
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.locator('.success')).toContainText('verified by CRC-32');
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
