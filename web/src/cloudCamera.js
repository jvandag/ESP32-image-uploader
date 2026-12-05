const PROTOCOL = 'esp32-camera-v1';

function receive(socket, signal, timeout, send) {
  return new Promise((resolve, reject) => {
    const lifetime = new AbortController();
    const deadline = AbortSignal.any([signal, AbortSignal.timeout(timeout)]);
    const listeners = { signal: lifetime.signal };
    const fail = reason => { lifetime.abort(); reject(reason); };
    if (deadline.aborted) { fail(deadline.reason); return; }
    deadline.addEventListener('abort', () => fail(deadline.reason), listeners);
    socket.addEventListener('message', event => {
      lifetime.abort();
      try { resolve(JSON.parse(event.data)); }
      catch { reject(new Error('Invalid relay response.')); }
    }, listeners);
    socket.addEventListener('close', event => {
      fail(new Error(event.reason || 'Relay connection closed. Check the connection and try again.'));
    }, listeners);
    if (send) {
      try { socket.send(send); }
      catch { fail(new Error('Relay connection closed. Start video again.')); }
    }
  });
}

export async function connectCloudCamera(token, signal) {
  signal.throwIfAborted();
  const url = new URL('/api/camera', location.href);
  url.protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
  const socket = new WebSocket(url, token ? [PROTOCOL, token] : PROTOCOL);
  const close = () => socket.close();
  signal.addEventListener('abort', close, { once: true });
  try {
    const hello = await receive(socket, signal, 10000);
    if (hello?.ready !== true) throw new Error(hello?.error || 'ESP32 is unavailable.');
    let id = 0;
    return async (pixels, format = 16, animal = 255) => {
      if (socket.readyState !== WebSocket.OPEN) throw new Error('Relay connection closed. Start video again.');
      const frame = new Uint8Array(6 + pixels.byteLength);
      const frameId = ++id >>> 0;
      new DataView(frame.buffer).setUint32(0, frameId);
      frame[4] = format;
      frame[5] = animal;
      frame.set(pixels, 6);
      const result = await receive(socket, signal, 25000, frame);
      if (result?.id == null && result?.error) throw new Error(result.error);
      if (result?.id !== frameId) throw new Error('Unexpected relay receipt.');
      return result;
    };
  } catch (error) {
    signal.removeEventListener('abort', close);
    close();
    throw error;
  }
}
