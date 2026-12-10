// Website viewers of the FPGA's camera: frames from the relay's /api/watch.
// Each binary message is "CAM1", sequence (uint32 BE), class (0-3, 0xFE none),
// JPEG quality, N, 1 reserved byte, N bytes of what the FPGA's LCD shows
// around the picture (N = 12 from a newer FPGA app, else 0), then the JPEG.
// LCD info: verdict (int8: -2 classifying, -1 no animal, 0-3), the four
// scores (int8), zoom step and steps, CNN ms x10 and results/s x10 (uint16
// BE), flags (1 CNN present, 2 test bars, 4 CNN view, 8 CPU path).
export const STREAM_HEADER = 12;
export const CLASSES = ['bird', 'cat', 'dog', 'horse'];

// Decode the 12-byte LCD info block that starts at byte `at`.
function parseLcd(view, at) {
  const flags = view.getUint8(at + 11);
  return {
    verdict: view.getInt8(at),
    scores: [1, 2, 3, 4].map(i => view.getInt8(at + i)),
    zoom: view.getUint8(at + 5),
    zooms: view.getUint8(at + 6),
    cnnMs: view.getUint16(at + 7) / 10,
    resultsPerSecond: view.getUint16(at + 9) / 10,
    cnn: (flags & 1) !== 0,
    testBars: (flags & 2) !== 0,
    cnnView: (flags & 4) !== 0,
    cpuPath: (flags & 8) !== 0,
  };
}

// Split one stream message into its fields and JPEG bytes (null if it is
// not a valid "CAM1" frame).
export function parseCameraFrame(buffer) {
  if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < STREAM_HEADER + 4) return null;
  const bytes = new Uint8Array(buffer);
  if (String.fromCharCode(...bytes.subarray(0, 4)) !== 'CAM1') return null;
  const infoSize = bytes[10];
  const start = STREAM_HEADER + infoSize;
  if (bytes[start] !== 0xff || bytes[start + 1] !== 0xd8) return null;
  const view = new DataView(buffer);
  const label = bytes[8];
  return {
    seq: view.getUint32(4),
    label: CLASSES[label] ?? (label === 0xfe ? 'no animal' : null),
    quality: bytes[9],
    lcd: infoSize >= 12 ? parseLcd(view, STREAM_HEADER) : null,
    jpeg: bytes.subarray(start),
  };
}

// WebSocket URL of the relay's viewer endpoint on this same site.
export function watchUrl(location) {
  const local = ['localhost', '127.0.0.1', '[::1]'].includes(location.hostname);
  return `${local && location.protocol === 'http:' ? 'ws:' : 'wss:'}//${location.host}/api/watch`;
}

// The stream's JPEG quality, shared by everyone watching. The ESP32 starts at
// DEFAULT (its STREAM_DEFAULT_QUALITY) and reports the quality in use in each
// status message (null: firmware with a fixed quality); a viewer's choice goes
// to the relay as "QUALITY <n>", then to the FPGA's encoder. Lower quality
// makes each frame smaller, so a slow upload carries more frames per second.
export const STREAM_QUALITY = { min: 5, max: 95, step: 5, default: 70 };

// The text command a viewer sends to change the quality (null if out of range).
export function qualityMessage(value) {
  const quality = Math.round(Number(value));
  return quality >= 1 && quality <= 100 ? `QUALITY ${quality}` : null;
}

// Status text for each camera state the relay reports ('live' shows frames).
export const CAMERA_STATES = {
  offline: 'The ESP32 is offline.',
  unsupported: 'The ESP32 firmware does not support the camera stream yet.',
  off: 'The FPGA camera is not streaming. It streams in camera mode (SW15 up) with SW13 down.',
};

// Plays frames out on a clock instead of the moment each one decodes: Wi-Fi
// and the relay deliver them in bunches. Each frame is due one interval after
// the previous one: the average arrival interval (time span of the last 32
// arrivals) times a scale that the queue steers slowly, 1% per frame, toward
// one frame waiting behind the one shown (slack for a late frame); bunched
// arrivals bias the average, the scale takes that out. With three or more
// waiting the interval is 15% shorter; past MAX_WAITING the oldest are
// dropped, so the delay stays bounded (a background tab, a burst after a stall).
export class Playout {
  static MAX_WAITING = 12;   // the relay's viewer window: a burst of that many is normal on a slow route
  static RESET_MS = 1000;
  static HISTORY = 32;

  constructor() { this.reset(); }

  reset() {
    this.queue = [];
    this.arrivals = [];
    this.averageMs = 0;
    this.scale = 1;
    this.dueAt = null;
  }

  // A decoded frame arrives; returns frames dropped to keep the queue short.
  push(frame, now) {
    // A pause (the stream stopped) starts the average again.
    if (this.arrivals.length && now - this.arrivals.at(-1) > Playout.RESET_MS) this.arrivals = [];
    this.arrivals.push(now);
    if (this.arrivals.length > Playout.HISTORY) this.arrivals.shift();
    const n = this.arrivals.length;
    this.averageMs = n >= 4 ? (now - this.arrivals[0]) / (n - 1) : 0;   // 0: show on arrival for now
    this.queue.push(frame);
    return this.queue.length > Playout.MAX_WAITING + 1 ? this.queue.splice(0, this.queue.length - 2) : [];
  }

  // The frame to show now (called every display refresh), or null.
  take(now, refreshMs = 1000 / 60) {
    if (!this.queue.length) return null;
    // Due within half a refresh counts as due: the screen shows it then anyway.
    if (this.dueAt !== null && now < this.dueAt - refreshMs / 2) return null;
    const frame = this.queue.shift();
    const waiting = this.queue.length;
    if (this.averageMs) this.scale = Math.min(1.25, Math.max(0.8, this.scale * (1 + 0.01 * (1 - Math.min(waiting, 3)))));
    const interval = this.averageMs * this.scale * (waiting >= 3 ? 0.85 : 1);
    // Late (nothing arrived in time) or just started: the clock starts again here.
    const late = this.dueAt === null || now - this.dueAt > Math.max(interval / 2, refreshMs);
    this.dueAt = (late ? now : this.dueAt) + interval;
    return frame;
  }
}
