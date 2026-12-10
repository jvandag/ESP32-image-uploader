// Browser side of the hosted video path: a WebSocket to the Cloudflare relay
// (/api/camera, see cloud/worker.js), which forwards frames to the ESP32 and
// so to the FPGA.
const PROTOCOL = 'esp32-camera-v1';

// Optionally send a message, then wait for one JSON reply.  Rejects on
// abort, timeout or socket close; listeners are removed either way.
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

// Open a session and return send(pixels, format, animal) -> Promise<receipt>.
// Steps: connect (the access key, if any, rides as the second sub-protocol),
// wait for the relay's "ready" (the ESP32 granted the lease), then measure
// the offset between this browser's clock and the relay's so one-way times
// can be estimated.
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
        // Relay time minus local time at the midpoint of the round trip.
        clockOffset = clock.clockMs - (performance.timeOrigin + (sent + performance.now()) / 2);
      }
    }
    // From here on one listener routes every relay message: frame receipts by
    // id (several frames may be in flight), LCD timings by displayId.
    const waiting = new Map();
    const displays = new Map();
    let closed = null;
    const failAll = reason => {
      closed ??= reason;
      for (const entry of waiting.values()) { clearTimeout(entry.timer); entry.reject(reason); }
      waiting.clear();
      for (const done of displays.values()) done(null);
      displays.clear();
    };
    socket.addEventListener('message', event => {
      let message;
      try { message = JSON.parse(event.data); }
      catch { failAll(new Error('Invalid relay response.')); return; }
      if (message?.displayId != null) {
        const done = displays.get(message.displayId);
        displays.delete(message.displayId);
        done?.(Number.isFinite(message.lcdMs) ? message.lcdMs : null);
        return;
      }
      if (message?.id == null) { failAll(new Error(message?.error || 'Relay error.')); return; }
      const entry = waiting.get(message.id);
      if (!entry) return;
      waiting.delete(message.id);
      clearTimeout(entry.timer);
      entry.resolve(message);
    });
    socket.addEventListener('close', event => {
      failAll(new Error(event.reason || 'Relay connection closed. Check the connection and try again.'));
    });
    signal.addEventListener('abort', () => failAll(signal.reason), { once: true });

    // Each frame: [id u32][format][animal][pixels]; format 16 = RGB565,
    // 0 = JPEG; animal 255 = no class given.  The receipt resolves with the
    // relay's answer plus timing estimates; frames with a known animal also
    // get result.display, the FPGA's LCD drawing time (or null).
    let id = 0;
    const send = (pixels, format = 16, animal = 255) => {
      if (closed) return Promise.reject(closed);
      if (socket.readyState !== WebSocket.OPEN) return Promise.reject(new Error('Relay connection closed. Start video again.'));
      const frame = new Uint8Array(6 + pixels.byteLength);
      const frameId = ++id >>> 0;
      new DataView(frame.buffer).setUint32(0, frameId);
      frame[4] = format;
      frame[5] = animal;
      frame.set(pixels, 6);
      const started = performance.now();
      const receipt = new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          waiting.delete(frameId);
          reject(new DOMException('The video frame timed out.', 'TimeoutError'));
        }, 25000);
        waiting.set(frameId, { resolve, reject, timer });
      });
      try { socket.send(frame); }
      catch { failAll(new Error('Relay connection closed. Start video again.')); }
      return receipt.then(result => {
        const finished = performance.now();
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
          result.display = new Promise(resolve => {
            const timer = setTimeout(() => { displays.delete(frameId); resolve(null); }, 5500);
            displays.set(frameId, lcdMs => { clearTimeout(timer); resolve(lcdMs); });
          });
        }
        return result;
      }, error => {
        error.timing = { totalMs: performance.now() - started };
        throw error;
      });
    };
    // Frames the relay and ESP32 accept before the first receipt returns
    // (relay protocol 4 firmware: as many buffers as it has; older firmware: 1).
    send.window = Math.max(1, Math.min(12, Number(hello.window) || 1));
    return send;
  } catch (error) {
    signal.removeEventListener('abort', close);
    close();
    throw error;
  }
}
