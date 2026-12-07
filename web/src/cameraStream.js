// Website viewers of the FPGA's camera: frames from the relay's /api/watch.
// Each binary message is "CAM1", sequence (uint32 BE), class (0-3, 0xFE none),
// JPEG quality, N, 1 reserved byte, N bytes of what the FPGA's LCD shows
// around the picture (N = 12 from a newer FPGA app, else 0), then the JPEG.
// LCD info: verdict (int8: -2 classifying, -1 no animal, 0-3), the four
// scores (int8), zoom step and steps, CNN ms x10 and results/s x10 (uint16
// BE), flags (1 CNN present, 2 test bars, 4 CNN view, 8 CPU path).
export const STREAM_HEADER = 12;
export const CLASSES = ['bird', 'cat', 'dog', 'horse'];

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

export function watchUrl(location) {
  const local = ['localhost', '127.0.0.1', '[::1]'].includes(location.hostname);
  return `${local && location.protocol === 'http:' ? 'ws:' : 'wss:'}//${location.host}/api/watch`;
}

export const CAMERA_STATES = {
  offline: 'The ESP32 is offline.',
  unsupported: 'The ESP32 firmware does not support the camera stream yet.',
  off: 'The FPGA camera is not streaming. It streams in camera mode (SW15 up) with SW13 down.',
};
