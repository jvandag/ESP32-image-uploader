import test from 'node:test';
import assert from 'node:assert/strict';
import { parseCameraFrame, watchUrl } from '../src/cameraStream.js';

function frame(label, jpeg = [0xff, 0xd8, 1, 2, 0xff, 0xd9]) {
  const bytes = new Uint8Array(12 + jpeg.length);
  bytes.set([67, 65, 77, 49, 0, 0, 1, 2, label, 60, 0, 0]);
  bytes.set(jpeg, 12);
  return bytes.buffer;
}

test('parses a camera frame', () => {
  const parsed = parseCameraFrame(frame(1));
  assert.equal(parsed.seq, 258);
  assert.equal(parsed.label, 'cat');
  assert.equal(parsed.quality, 60);
  assert.deepEqual([...parsed.jpeg], [0xff, 0xd8, 1, 2, 0xff, 0xd9]);
  assert.equal(parseCameraFrame(frame(0xfe)).label, 'no animal');
});

test('parses the LCD info in front of the JPEG', () => {
  const jpeg = [0xff, 0xd8, 1, 2, 0xff, 0xd9];
  const bytes = new Uint8Array(24 + jpeg.length);
  bytes.set([67, 65, 77, 49, 0, 0, 0, 7, 2, 60, 12, 0]);
  bytes.set([2, 0x9c, 0xf6, 40, 0x80, 2, 3, 0, 8, 0, 205, 1 | 4], 12);
  bytes.set(jpeg, 24);
  const parsed = parseCameraFrame(bytes.buffer);
  assert.equal(parsed.label, 'dog');
  assert.deepEqual([...parsed.jpeg], jpeg);
  assert.deepEqual(parsed.lcd, {
    verdict: 2, scores: [-100, -10, 40, -128], zoom: 2, zooms: 3, cnnMs: 0.8, resultsPerSecond: 20.5,
    cnn: true, testBars: false, cnnView: true, cpuPath: false,
  });
  assert.equal(parseCameraFrame(frame(1)).lcd, null);
});

test('rejects other messages', () => {
  assert.equal(parseCameraFrame(new ArrayBuffer(8)), null);
  assert.equal(parseCameraFrame(frame(1, [0, 0, 0, 0])), null);
  const wrong = new Uint8Array(frame(1)); wrong[0] = 0;
  assert.equal(parseCameraFrame(wrong.buffer), null);
});

test('watch URL follows the page', () => {
  assert.equal(watchUrl(new URL('https://example.test/')), 'wss://example.test/api/watch');
  assert.equal(watchUrl(new URL('http://localhost:8787/')), 'ws://localhost:8787/api/watch');
});
