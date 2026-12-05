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
  await page.route('**/api/status', route => route.fulfill({ json: { fpgaReady: true, jpegUpload: true } }));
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

test('companion routes each submission through exactly one selected transport', async ({ page }) => {
  const directOrigin = 'http://192.168.4.1';
  await page.route('**/api/companion', route => route.fulfill({ json: { deviceOrigin: directOrigin } }));
  const requests = [];
  await page.route(/\/api\/(?:relay\/|udp\/)?image\?/, async route => {
    const headers = {
      'access-control-allow-origin': 'http://127.0.0.1:5173',
      'access-control-allow-methods': 'POST, OPTIONS',
      'access-control-allow-headers': 'content-type',
    };
    if (route.request().method() === 'OPTIONS') return route.fulfill({ status: 204, headers });
    const request = route.request();
    requests.push({ url: request.url(), body: request.postDataBuffer(), type: request.headers()['content-type'] });
    await route.fulfill({ headers, json: { ok: true, spiBytes: 204800, crcVerified: true } });
  });
  await page.reload();
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  const direct = page.getByRole('radio', { name: 'HTTP direct POST' });
  await expect(page.getByRole('radio', { name: 'UDP' })).toBeChecked();
  await page.getByRole('checkbox', { name: 'JPEG compression' }).uncheck();
  for (const [label, path] of [
    ['HTTP direct POST', `${directOrigin}/api/image`],
    ['HTTP via relay', 'http://127.0.0.1:5173/api/relay/image'],
    ['UDP', 'http://127.0.0.1:5173/api/udp/image'],
  ]) {
    const mode = page.getByRole('radio', { name: label });
    await mode.check();
    await expect(mode).toBeChecked();
    await expect(page.locator('input[name=transport]:checked')).toHaveCount(1);
    const count = requests.length;
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.getByText('Image received by the FPGA', { exact: false })).toBeVisible();
    expect(requests).toHaveLength(count + 1);
    const request = requests.at(-1);
    expect(request.url).toBe(`${path}?depth=16&animal=1`);
    if (label === 'UDP') {
      expect(request.type).toBe('application/octet-stream');
      expect(request.body.length).toBe(204800);
      await expect(direct).not.toBeChecked();
    } else {
      expect(request.type).toMatch(/^multipart\/form-data;/);
    }
  }
});

test('ESP32-hosted page uses the registered companion and reports verified FPGA receipts', async ({ page }) => {
  const companion = 'http://127.0.0.2:8080';
  await page.route('**/api/companion', route => route.fulfill({
    json: { companionOrigin: companion, udpUpload: true },
  }));
  const sent = [];
  await page.route(/\/api\/(?:relay\/|udp\/)?image\?/, async route => {
    const headers = {
      'access-control-allow-origin': 'http://127.0.0.1:5173',
      'access-control-allow-methods': 'POST, OPTIONS',
      'access-control-allow-headers': 'content-type',
    };
    if (route.request().method() === 'OPTIONS') return route.fulfill({ status: 204, headers });
    sent.push(route.request().url());
    await route.fulfill({
      headers,
      json: { ok: true, spiBytes: 204800, crcVerified: true },
    });
  });
  await page.reload();
  await expect(page.getByText('ESP32 connected · FPGA ready')).toBeVisible();
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await page.getByRole('checkbox', { name: 'JPEG compression' }).uncheck();
  for (const mode of ['HTTP direct POST', 'HTTP via relay', 'UDP']) {
    await page.getByRole('radio', { name: mode }).check();
    await page.getByRole('button', { name: 'Submit image' }).click();
    await expect(page.getByText('All 204,800 SPI bytes verified by CRC-32.', { exact: false })).toBeVisible();
  }
  expect(sent).toEqual([
    'http://127.0.0.1:5173/api/image?depth=16&animal=1',
    `${companion}/api/relay/image?depth=16&animal=1`,
    `${companion}/api/udp/image?depth=16&animal=1`,
  ]);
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
    await page.getByRole('radio', { name: 'HTTP direct POST' }).check();
    await page.getByRole('checkbox', { name: 'JPEG compression' }).uncheck();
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
  await expect(page.getByRole('radio', { name: 'UDP' })).toBeChecked();
  await expect(page.getByRole('button', { name: 'Submit image' })).toBeDisabled();
  await page.getByRole('radio', { name: 'HTTP direct POST' }).check();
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
  await page.getByRole('radio', { name: 'HTTP direct POST' }).check();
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
    await expect(page.locator('.success')).toContainText(/FPGA in [\d.]+ ms/);
    await expect(page.locator('.success')).toContainText('SPI payload: 5.4 ms.');
  }
  const quantizers = [];
  for (const bytes of payloads) {
    expect([...bytes.subarray(0, 2)]).toEqual([0xff, 0xd8]);
    expect([...bytes.subarray(-2)]).toEqual([0xff, 0xd9]);
    const segments = new Map();
    for (let offset = 2; offset + 4 <= bytes.length && bytes[offset + 1] !== 0xda;) {
      expect(bytes[offset]).toBe(0xff);
      const length = bytes.readUInt16BE(offset + 2);
      segments.set(bytes[offset + 1], bytes.subarray(offset + 4, offset + 2 + length));
      offset += 2 + length;
    }
    const frame = segments.get(0xc0);
    expect(frame).toBeDefined();
    expect([...frame.subarray(0, 6)]).toEqual([8, 1, 64, 1, 64, 3]);
    expect([frame[7], frame[10], frame[13]]).toEqual([0x22, 0x11, 0x11]);
    quantizers.push(segments.get(0xdb)[1]);
  }
  expect(quantizers[0]).toBeLessThan(quantizers[1]);
});

test('defaults to sending a 95% JPEG over UDP', async ({ page }) => {
  await page.route('**/api/companion', route => route.fulfill({ json: {
    companionOrigin: 'http://127.0.0.1:5173', udpUpload: true,
  } }));
  let sent;
  await page.route('**/api/udp/image?**', async route => {
    const request = route.request();
    sent = { body: request.postDataBuffer(), url: new URL(request.url()), type: request.headers()['content-type'] };
    await route.fulfill({ json: { ok: true, spiBytes: sent.body.length, crcVerified: true } });
  });
  await page.reload();
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await expect(page.getByRole('radio', { name: 'UDP' })).toBeChecked();
  await expect(page.getByRole('checkbox', { name: 'JPEG compression' })).toBeChecked();
  await expect(page.getByLabel('JPEG quality')).toHaveValue('95');
  await page.getByRole('button', { name: 'Submit image' }).click();
  await expect(page.locator('.success')).toContainText('Image received by the FPGA');
  expect(sent.type).toBe('image/jpeg');
  expect(sent.url.searchParams.get('format')).toBe('jpeg');
  expect(Number(sent.url.searchParams.get('bytes'))).toBe(sent.body.length);
  expect([...sent.body.subarray(0, 2)]).toEqual([0xff, 0xd8]);
  expect([...sent.body.subarray(-2)]).toEqual([0xff, 0xd9]);
});

test('compares one HTTP JPEG with two transfers on the same WebRTC channel', async ({ page }) => {
  await page.route('**/api/status', route => route.fulfill({ json: {
    fpgaReady: false, jpegUpload: true, webRtcPrototype: true,
  } }));
  let httpBytes;
  await page.route('**/api/webrtc/http?**', route => {
    httpBytes = Number(new URL(route.request().url()).searchParams.get('bytes'));
    return route.fulfill({ json: { ok: true, bytes: httpBytes, crc32: '0123abcd' } });
  });
  await page.route('**/api/webrtc/address', route => route.fulfill({ body: '192.168.1.25' }));
  await page.route('**/api/webrtc/offer', async route => {
    expect(route.request().postData()).toContain('udp 1 192.168.1.25 1234 typ host');
    await route.fulfill({ status: 202, body: '42' });
  });
  await page.route('**/api/webrtc/signal?id=42', route => route.fulfill({ body: 'Sv=0' }));
  await page.route('**/api/webrtc/close?id=42', route => route.fulfill({ status: 204 }));
  await page.addInitScript(() => {
    window.comparedWebRtcSizes = [];
    window.RTCPeerConnection = class {
      iceGatheringState = 'complete';
      createDataChannel() {
        const channel = new EventTarget();
        channel.readyState = 'connecting';
        channel.bufferedAmount = 0;
        let expected = 0, received = 0;
        channel.send = data => {
          if (!expected) {
            expected = data.getUint32(0);
            received = 0;
          } else received += data.byteLength;
          if (received === expected) {
            window.comparedWebRtcSizes.push(received);
            const data = JSON.stringify({ ok: true, bytes: received, crc32: '0123abcd' });
            expected = 0;
            queueMicrotask(() => channel.dispatchEvent(new MessageEvent('message', { data })));
          }
        };
        this.channel = channel;
        return channel;
      }
      createOffer() {
        return { sdp: 'v=0\r\na=candidate:123 1 udp 1 abc.local 1234 typ host\r\n' };
      }
      setLocalDescription(offer) { this.localDescription = offer; }
      setRemoteDescription(answer) {
        this.remoteDescription = answer;
        this.channel.readyState = 'open';
        this.channel.dispatchEvent(new Event('open'));
      }
      close() {}
    };
  });
  await page.reload();
  await upload(page, 320, 320);
  await page.getByRole('button', { name: 'Use this crop' }).click();
  await page.getByRole('button', { name: 'Compare HTTP and WebRTC' }).click();
  await expect(page.getByText('Repeat WebRTC upload', { exact: false })).toBeVisible();
  expect(await page.evaluate(() => window.comparedWebRtcSizes)).toEqual([httpBytes, httpBytes]);
});
