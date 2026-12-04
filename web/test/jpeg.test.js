import { test } from 'node:test';
// Unit tests for the browser JPEG encoder (src/jpeg.js). Pixel accuracy is
// checked against Pillow and the FPGA's bit-exact decoder model outside Node
// (sim/jpeg); these protect the file structure the FPGA decoder depends on.
import assert from 'node:assert/strict';
import { encodeJpeg, inspectJpeg, quantTable } from '../src/jpeg.js';

function gradient(width, height) {
  const rgba = new Uint8Array(width * height * 4);
  for (let y = 0, i = 0; y < height; y++) {
    for (let x = 0; x < width; x++, i += 4) {
      rgba[i] = x * 255 / width; rgba[i + 1] = y * 255 / height; rgba[i + 2] = (x ^ y) & 255; rgba[i + 3] = 255;
    }
  }
  return rgba;
}

test('quality scaling follows the IJG formula', () => {
  const base = [16, 11, 10, 255, 1];
  assert.deepEqual(quantTable(base, 50), [16, 11, 10, 255, 1]);
  assert.deepEqual(quantTable(base, 100), [1, 1, 1, 1, 1]);
  assert.deepEqual(quantTable(base, 95), [2, 1, 1, 26, 1]);
  assert.deepEqual(quantTable(base, 10), [80, 55, 50, 255, 5]);
});

test('320x320 output is baseline 4:2:0 without restart markers', () => {
  for (const quality of [10, 50, 95, 100]) {
    const jpg = encodeJpeg(gradient(320, 320), 320, 320, quality);
    assert.deepEqual(inspectJpeg(jpg), {
      width: 320, height: 320, baseline: true, components: 3, subsampling: '4:2:0', restart: false,
    });
    assert.deepEqual([jpg[0], jpg[1], jpg.at(-2), jpg.at(-1)], [0xff, 0xd8, 0xff, 0xd9]);
  }
});

test('entropy-coded data contains no markers (every FF is stuffed)', () => {
  // Random pixels at quality 100 give long codes and many FF data bytes.
  const rgba = new Uint8Array(320 * 320 * 4);
  let seed = 1;
  for (let i = 0; i < rgba.length; i++) { seed = (seed * 1103515245 + 12345) >>> 0; rgba[i] = seed >>> 24; }
  const jpg = encodeJpeg(rgba, 320, 320, 100);
  let sos = 2;
  while (!(jpg[sos] === 0xff && jpg[sos + 1] === 0xda)) sos += 2 + ((jpg[sos + 2] << 8) | jpg[sos + 3]);
  const data = jpg.subarray(sos + 2 + ((jpg[sos + 2] << 8) | jpg[sos + 3]), jpg.length - 2);
  let stuffed = 0;
  for (let i = 0; i < data.length; i++) {
    if (data[i] === 0xff) { assert.equal(data[i + 1], 0, `unstuffed FF at ${i}`); stuffed++; i++; }
  }
  assert.ok(stuffed > 100, 'test data should contain many FF bytes');
});

test('higher quality gives a larger file; transparent pixels become white', () => {
  const rgba = gradient(320, 320);
  assert.ok(encodeJpeg(rgba, 320, 320, 50).length < encodeJpeg(rgba, 320, 320, 95).length);
  const clear = new Uint8Array(16 * 16 * 4);               // transparent black
  const white = new Uint8Array(16 * 16 * 4).fill(255);
  assert.deepEqual(encodeJpeg(clear, 16, 16, 90), encodeJpeg(white, 16, 16, 90));
});

test('sizes must be whole 16x16 MCUs and the buffer must match', () => {
  assert.throws(() => encodeJpeg(new Uint8Array(20 * 16 * 4), 20, 16, 90));
  assert.throws(() => encodeJpeg(new Uint8Array(10), 16, 16, 90));
  assert.throws(() => inspectJpeg(Uint8Array.of(0, 1, 2, 3)));
});
