// Website viewers of the FPGA's camera: frames from the relay's /api/watch.
// Each binary message is "CAM1", sequence (uint32 BE), class (0-3, 0xFE none),
// JPEG quality, 2 reserved bytes, then the JPEG.
export const STREAM_HEADER = 12;
const CLASSES = ['bird', 'cat', 'dog', 'horse'];

export function parseCameraFrame(buffer) {
  if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < STREAM_HEADER + 4) return null;
  const bytes = new Uint8Array(buffer);
  if (String.fromCharCode(...bytes.subarray(0, 4)) !== 'CAM1') return null;
  if (bytes[STREAM_HEADER] !== 0xff || bytes[STREAM_HEADER + 1] !== 0xd8) return null;
  const label = bytes[8];
  return {
    seq: new DataView(buffer).getUint32(4),
    label: CLASSES[label] ?? (label === 0xfe ? 'no animal' : null),
    quality: bytes[9],
    jpeg: bytes.subarray(STREAM_HEADER),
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
