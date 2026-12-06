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
