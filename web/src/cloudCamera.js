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
    let clockOffset = 0;
    if (hello.timingClock) {
      const sent = performance.now();
      const clock = await receive(socket, signal, 5000, 'CLOCK');
      if (Number.isFinite(clock?.clockMs)) {
        clockOffset = clock.clockMs - (performance.timeOrigin + (sent + performance.now()) / 2);
      }
    }
    let id = 0;
    return async (pixels, format = 16, animal = 255) => {
      if (socket.readyState !== WebSocket.OPEN) throw new Error('Relay connection closed. Start video again.');
      const frame = new Uint8Array(6 + pixels.byteLength);
      const frameId = ++id >>> 0;
      new DataView(frame.buffer).setUint32(0, frameId);
      frame[4] = format;
      frame[5] = animal;
      frame.set(pixels, 6);
      const started = performance.now();
      const result = await receive(socket, signal, 25000, frame).catch(error => {
        error.timing = { totalMs: performance.now() - started };
        throw error;
      });
      const finished = performance.now();
      if (result?.id == null && result?.error) {
        throw Object.assign(new Error(result.error), { timing: { totalMs: finished - started } });
      }
      if (result?.id !== frameId) throw new Error('Unexpected relay receipt.');
      const timing = result.timing ?? {};
      const upload = timing.deviceArrivalMs - (performance.timeOrigin + started + clockOffset);
      const returned = performance.timeOrigin + finished + clockOffset - timing.deviceReplyMs;
      const totalMs = finished - started;
      // The two one-way estimates depend on the browser and ESP32 wall clocks.
      Object.assign(timing, {
        totalMs,
        uploadMs: upload >= 0 && upload <= totalMs ? upload : null,
        returnMs: returned >= 0 && returned <= totalMs ? returned : null,
        deviceResponseMs: timing.deviceReplyMs >= timing.deviceArrivalMs ? timing.deviceReplyMs - timing.deviceArrivalMs : null,
      });
      result.timing = timing;
      if (animal !== 255 && result.ok && Number.isFinite(timing.fpgaClassificationMs)) {
        result.display = receive(socket, signal, 5500).then(event =>
          event?.displayId === frameId ? event.lcdMs : null).catch(() => null);
      }
      return result;
    };
  } catch (error) {
    signal.removeEventListener('abort', close);
    close();
    throw error;
  }
}
