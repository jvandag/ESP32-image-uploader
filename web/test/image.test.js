import { test } from 'node:test';
// These tests run in Node without canvas, Svelte, Wi-Fi, or an ESP32. They
// protect the pure geometry/byte-format contract used by both browser preview
// and SPI reception; DOM/canvas behavior is covered in browser-tests instead.
import assert from 'node:assert/strict';
import { cropRectangle, encodePixels, previewPixels, validateDimensions } from '../src/image.js';

test('minimum applies to each dimension and permits any aspect ratio', () => {
  // Include exact boundaries and extreme portrait/landscape cases. Rejecting
  // one short side prevents accidentally accepting a sufficient total area.
  for (const [w, h] of [[320, 320], [320, 1200], [1600, 320]]) assert.doesNotThrow(() => validateDimensions(w, h));
  for (const [w, h] of [[319, 1000], [1000, 319], [0, 0]]) assert.throws(() => validateDimensions(w, h));
});

test('crop coordinates remain inside portrait and landscape sources with a 320px minimum', () => {
  // Verify both travel endpoints, centering, and clamping of out-of-range input
  // independently of the HTML slider's own min/max enforcement.
  assert.deepEqual(cropRectangle(1000, 500, 400, 100, 100), { size: 400, x: 600, y: 100 });
  assert.deepEqual(cropRectangle(500, 1000, 400, 0, 0), { size: 400, x: 0, y: 0 });
  assert.deepEqual(cropRectangle(640, 480, 20, 50, 50), { size: 320, x: 160, y: 80 });
  assert.deepEqual(cropRectangle(640, 480, 900, -1, 200), { size: 480, x: 0, y: 0 });
});

test('RGB565 uses high-byte-first, top-to-bottom pixel order', () => {
  // Primary colors and white have simple known RGB565 words: F800, 07E0,
  // 001F, FFFF. An incorrect byte order would reverse each expected pair.
  const rgba = Uint8Array.of(255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255);
  assert.deepEqual([...encodePixels(rgba, 16)], [0xf8, 0, 0x07, 0xe0, 0, 0x1f, 0xff, 0xff]);
  assert.deepEqual([...previewPixels(encodePixels(rgba, 16), 16)], [...rgba]);
});

test('RGB888 preserves all eight bits per channel without an alpha byte', () => {
  // Non-primary values expose accidental 5/6-bit quantization. Round-tripping
  // should retain these exact RGB bytes and restore an opaque alpha channel.
  const rgba = Uint8Array.of(19, 37, 71, 255, 129, 233, 11, 255);
  assert.deepEqual([...encodePixels(rgba, 24)], [19, 37, 71, 129, 233, 11]);
  assert.deepEqual([...previewPixels(encodePixels(rgba, 24), 24)], [...rgba]);
});

test('transparent pixels are composited onto white', () => {
  // Transparent black becomes white; half-opaque red becomes pale red using
  // the encoder's straight-alpha blend and rounding convention.
  assert.deepEqual([...encodePixels(Uint8Array.of(0, 0, 0, 0, 255, 0, 0, 128), 24)], [255, 255, 255, 255, 127, 127]);
});

test('payload lengths match the receiver contracts', () => {
  // The receiver has no embedded image-file header describing dimensions.
  // It relies on exactly 320*320*(depth/8) bytes and a supported depth.
  const rgba = new Uint8Array(320 * 320 * 4).fill(255);
  assert.equal(encodePixels(rgba, 16).length, 204800);
  assert.equal(encodePixels(rgba, 24).length, 307200);
  assert.throws(() => encodePixels(rgba, 8));
  assert.throws(() => encodePixels(Uint8Array.of(1, 2, 3), 16));
});
