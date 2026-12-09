import test from 'node:test';
import assert from 'node:assert/strict';
import { STREAM_QUALITY, parseCameraFrame, qualityMessage, watchUrl } from '../src/cameraStream.js';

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

test('playout evens out bunched frames', async () => {
  const { Playout } = await import('../src/cameraStream.js');
  const playout = new Playout();
  // 25 fps on average, arriving in pairs 0 ms apart every 80 ms
  const shown = [];
  let next = 0;
  for (let now = 0; now < 4000; now += 1000 / 60) {
    while (next <= now) { playout.push(next, next); playout.push(next + 0.01, next + 0.01); next += 80; }
    const frame = playout.take(now);
    if (frame !== null) shown.push(now);
  }
  // after a second to measure the rate
  const gaps = shown.filter(t => t > 1000).map((t, i, all) => i ? t - all[i - 1] : null).slice(1);
  // every gap one or two (at most three) 60 Hz refreshes, never the 0/80 ms of the arrivals
  for (const gap of gaps) assert.ok(gap > 30 && gap < 55, `gap ${gap}`);
  assert.ok(Math.abs(shown.length - 4000 / 40) < 6, `${shown.length} frames shown`);
});

test('playout drops the oldest when far behind', async () => {
  const { Playout } = await import('../src/cameraStream.js');
  const playout = new Playout();
  let dropped = [];
  for (let i = 0; i < 20; i++) dropped = dropped.concat(playout.push(i, i * 40));
  assert.ok(dropped.length > 0);
  assert.ok(playout.queue.length <= Playout.MAX_WAITING + 1);
  assert.equal(playout.queue.at(-1), 19);
});

test('builds the relay message for the stream quality', () => {
  assert.equal(qualityMessage(60), 'QUALITY 60');
  assert.equal(qualityMessage('35'), 'QUALITY 35');
  assert.equal(qualityMessage(42.6), 'QUALITY 43');
  assert.equal(qualityMessage(0), null);
  assert.equal(qualityMessage(101), null);
  assert.equal(qualityMessage('high'), null);
  assert.ok(STREAM_QUALITY.min >= 1 && STREAM_QUALITY.max <= 100);
  assert.equal((STREAM_QUALITY.default - STREAM_QUALITY.min) % STREAM_QUALITY.step, 0);
});
