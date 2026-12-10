// Cloudflare Worker + Durable Object: the WebSocket relay between browsers
// and the ESP32 on the FPGA board.
//
// Three kinds of WebSocket client connect, each on its own path:
//   /api/camera  "phone"   a browser sending its camera frames to the FPGA
//                          (one at a time, after the ESP32 grants a lease)
//   /api/device  "device"  the ESP32 (authenticated with DEVICE_TOKEN)
//   /api/watch   "viewer"  browsers watching the FPGA camera's JPEG stream
//   /api/camera-config     (plain GET) tells the page if an access key is needed
//
// The stateless fetch() handler below checks each request (origin, tokens,
// firmware protocol) and hands the socket to the single CameraRelay Durable
// Object, which holds every connection and does all the routing.
//
// Binary messages (all integers big-endian):
//   phone -> device  image: [id u32][format u8][animal u8][payload]
//                    format 0 = JPEG, 16 = RGB565, 24 = RGB888 (320x320);
//                    animal 0-3 = class the user claims, 255 = unknown
//   device -> relay  receipt (7 or 35 bytes): [id u32][status][class][displayed]
//                    + optional timing fields (see the end of webSocketMessage)
//                    lease reply (5): [GRANTED/DENIED][lease id u32]
//                    LCD time (8): [id u32][LCD ms * 10 u32]
//                    camera status (4): [0x53][camera on][JPEG quality][...]
//                    camera frame: "CAM1" header (12 bytes + info) then JPEG
//   relay -> device  lease request (5): [ACQUIRE/RELEASE][lease id u32]
//                    viewer count (3): [7][count u16];  quality (3): [8][q][0]
import { DurableObject } from 'cloudflare:workers';
import { CAMERA_SESSION_MS, CAMERA_TIMEOUT_MESSAGE } from '../web/src/cameraSession.js';

const PIXELS = 320 * 320;
// Sub-protocol a browser camera page must offer (second entry: its access key).
const PROTOCOL = 'esp32-camera-v1';
const CLASSES = ['bird', 'cat', 'dog', 'horse'];
// Access keys / device tokens: 64 hex characters (256 bits).
const TOKEN = /^[a-f0-9]{64}$/;
// How long the ESP32 has to answer a lease request.
const LEASE_TIMEOUT_MS = 8000;
const ACQUIRE = 1, RELEASE = 2, GRANTED = 3, DENIED = 4;
const BUSY_MESSAGE = 'The ESP32 is in use. Try again when the other session ends.';
// Frames the device can hold at once. Protocol 4 firmware buffers several, so
// the next frames upload while the FPGA is busy with the previous one; it
// reports how many in X-Camera-Window (the first protocol 4 firmware had 3).
const PROTOCOLS = ['3', '4', '5'];
const MAX_WINDOW = 12;
// Camera stream (protocol 5 firmware): anyone may watch the FPGA's camera.
// The device sends JPEG frames ("CAM1" header) only while viewers are
// connected; each goes to every viewer that has acknowledged its earlier
// frames, so a slow viewer skips frames instead of piling them up. At 25 fps
// a frame leaves every 40 ms, so the window must cover a viewer's round trip
// (browser <-> this relay, measured up to ~250 ms: 6 frames held a viewer to
// 15 fps then). The viewer page plays frames out on its own clock and drops
// any that pile up, so a bigger window costs no on-screen delay.
const MAX_VIEWERS = 20;
const VIEWER_WINDOW = 12;
// Any viewer may set the stream's JPEG quality ("QUALITY <1-100>"): lower
// quality means smaller frames, so a slow upload carries more of them. The
// device reports the quality in use in its camera status packet (0 from
// firmware without the setting), and every viewer is told.
const VIEWERS_PACKET = 7, QUALITY_PACKET = 8, CAMERA_STATUS = 0x53;
const QUALITY_MESSAGE = /^QUALITY (\d{1,3})$/;
const STREAM_HEADER = 12;
// Frames the device can have outstanding (1 for protocol 3 firmware).
function deviceWindow(headers) {
  if (headers.get('X-Camera-Protocol') === '3') return 1;
  const window = Number(headers.get('X-Camera-Window') ?? 3);
  return Number.isInteger(window) ? Math.min(MAX_WINDOW, Math.max(1, window)) : 3;
}

// Check a phone frame before forwarding it: known format, correct size, and a
// JPEG must start with SOI (FF D8) and end with EOI (FF D9).
function validImage(message) {
  if (!(message instanceof ArrayBuffer) || message.byteLength < 6) return false;
  const bytes = new Uint8Array(message);
  const format = bytes[4], animal = bytes[5], size = bytes.length - 6;
  if (animal > 3 && !(animal === 255 && (format === 0 || format === 16))) return false;
  if (format === 0) return size >= 4 && size <= PIXELS * 3 && bytes[6] === 255 && bytes[7] === 216 &&
    bytes.at(-2) === 255 && bytes.at(-1) === 217;
  return (format === 16 || format === 24) && size === PIXELS * format / 8;
}

// Is this device message a camera-stream frame ("CAM1" + JPEG)?
function cameraFrame(message) {
  if (!(message instanceof ArrayBuffer) || message.byteLength < STREAM_HEADER + 4 || message.byteLength > 200000) return false;
  const bytes = new Uint8Array(message);
  const jpeg = STREAM_HEADER + bytes[10];   // byte 10: LCD info bytes before the JPEG
  return bytes[0] === 67 && bytes[1] === 65 && bytes[2] === 77 && bytes[3] === 49 &&   // "CAM1"
    bytes[jpeg] === 255 && bytes[jpeg + 1] === 216;
}

function viewersPacket(count) {
  return new Uint8Array([VIEWERS_PACKET, (count >> 8) & 255, count & 255]).buffer;
}

function leasePacket(action, id) {
  const packet = new DataView(new ArrayBuffer(5));
  packet.setUint8(0, action);
  packet.setUint32(1, id);
  return packet.buffer;
}

// Compare a presented token with the configured secret in constant time
// (so response timing does not leak how many characters matched).
function matches(value, secret) {
  if (!TOKEN.test(value ?? '') || !TOKEN.test(secret ?? '')) return false;
  const encoder = new TextEncoder();
  return crypto.subtle.timingSafeEqual(encoder.encode(value), encoder.encode(secret));
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const publicCamera = env.PUBLIC_CAMERA === 'true';
    if (request.method === 'GET' && url.pathname === '/api/camera-config') {
      return Response.json({ requiresAccessKey: !publicCamera }, { headers: { 'Cache-Control': 'no-store' } });
    }
    const role = url.pathname === '/api/camera' ? 'phone' :
      url.pathname === '/api/device' ? 'device' :
      url.pathname === '/api/watch' ? 'viewer' : null;
    if (!role) return new Response('Not found', { status: 404 });
    if (request.method !== 'GET' || request.headers.get('Upgrade')?.toLowerCase() !== 'websocket') {
      return new Response('WebSocket required', { status: 426 });
    }
    // Viewers and phones must come from this site's own pages (Origin check;
    // plain http allowed only for local development).
    if (role === 'viewer') {
      const local = ['localhost', '127.0.0.1', '[::1]'].includes(url.hostname);
      const origin = `${local && url.protocol === 'http:' ? 'http:' : 'https:'}//${url.host}`;
      if (request.headers.get('Origin') !== origin) return new Response('Forbidden', { status: 403 });
    } else if (role === 'phone') {
      const protocols = (request.headers.get('Sec-WebSocket-Protocol') ?? '').split(',').map(value => value.trim());
      const local = ['localhost', '127.0.0.1', '[::1]'].includes(url.hostname);
      const origin = `${local && url.protocol === 'http:' ? 'http:' : 'https:'}//${url.host}`;
      // Public deployments need no key; otherwise the key travels as the
      // second WebSocket sub-protocol.
      const allowed = publicCamera ? protocols.length === 1 :
        protocols.length === 2 && matches(protocols[1], env.CAMERA_TOKEN);
      if (request.headers.get('Origin') !== origin || protocols[0] !== PROTOCOL || !allowed) {
        return new Response('Forbidden', { status: 403 });
      }
    } else {
      if (!matches(request.headers.get('Authorization')?.match(/^Bearer (.+)$/)?.[1], env.DEVICE_TOKEN)) {
        return new Response('Forbidden', { status: 403 });
      }
      if (!PROTOCOLS.includes(request.headers.get('X-Camera-Protocol'))) {
        return new Response('ESP32 firmware update required', { status: 426 });
      }
    }
    // Forward only the trusted role to the internal object. Each deployment pairs one device.
    return env.CAMERA.getByName('camera').fetch(`https://relay.internal/${role}`, {
      headers: {
        Upgrade: 'websocket',
        'X-Camera-Window': String(role === 'device' ? deviceWindow(request.headers) : 1),
        'X-Camera-Protocol': role === 'device' ? request.headers.get('X-Camera-Protocol') : '',
      },
    });
  },
};

export class CameraRelay extends DurableObject {
  // Frames each viewer has not acknowledged yet, by connection (memory only:
  // after a restart every viewer starts again at 0).
  inflight = new Map();

  // Open viewer sockets (optionally leaving one out, e.g. one that is closing).
  viewers(except) {
    return this.ctx.getWebSockets('viewer').filter(socket => socket !== except && socket.readyState === WebSocket.OPEN);
  }

  // Tell the device and every viewer how many are watching, and whether the camera is on.
  viewersChanged(except) {
    const viewers = this.viewers(except);
    const device = this.socket('device');
    const state = device?.deserializeAttachment();
    if (state?.protocol >= 5) device.send(viewersPacket(viewers.length));
    const status = JSON.stringify({ viewers: viewers.length, camera: this.cameraState(state), quality: state?.quality ?? null });
    for (const viewer of viewers) viewer.send(status);
  }

  cameraState(deviceState) {
    if (!deviceState) return 'offline';           // ESP32 not connected
    if (!(deviceState.protocol >= 5)) return 'unsupported';
    return deviceState.camera ? 'live' : 'off';   // FPGA in camera mode with SW13 down, or not
  }

  // The live socket for a role: the device, or the phone that holds a lease.
  socket(role) {
    return this.ctx.getWebSockets(role).find(socket => socket.readyState === WebSocket.OPEN &&
      (role === 'device' || socket.deserializeAttachment()?.leaseId));
  }

  // End a phone's lease and tell the ESP32 the camera slot is free again.
  release(phone) {
    const owner = phone.deserializeAttachment();
    if (!owner?.leaseId) return;
    // Mark the slot free even if the client takes time to acknowledge the close.
    phone.serializeAttachment({ role: owner.role, connection: owner.connection });
    const device = this.socket('device');
    const state = device?.deserializeAttachment();
    if (state?.leaseId !== owner.leaseId) return;
    device.serializeAttachment({ ...state, leaseId: null });
    device.send(leasePacket(RELEASE, owner.leaseId));
  }

  // Release the lease, tell the browser why, and close its socket.
  stopPhone(phone, error, closeCode = 1008) {
    this.release(phone);
    phone.send(JSON.stringify({ error }));
    phone.close(closeCode, error);
  }

  expiryMessage(session) {
    return session.granted ? CAMERA_TIMEOUT_MESSAGE : 'The ESP32 did not grant permission. Try again.';
  }

  // A new WebSocket.  State that must survive hibernation of the Durable
  // Object is stored on each socket (serializeAttachment).
  //   device: replaces any older device connection;
  //   phone:  refused if another phone holds the lease or frames are still
  //           pending, else a lease is requested from the ESP32 (answered
  //           in webSocketMessage; the alarm enforces the timeout);
  //   viewer: accepted up to MAX_VIEWERS.
  async fetch(request) {
    const role = new URL(request.url).pathname.slice(1);
    const [client, server] = Object.values(new WebSocketPair());
    const headers = role === 'phone' ? { 'Sec-WebSocket-Protocol': PROTOCOL } : {};
    this.ctx.acceptWebSocket(server, [role]);
    const state = { role, connection: crypto.randomUUID(), pending: [] };
    if (role === 'device') {
      state.window = Number(request.headers.get('X-Camera-Window')) || 1;
      state.protocol = Number(request.headers.get('X-Camera-Protocol')) || 4;
      state.camera = false;
    }
    server.serializeAttachment(state);

    if (role === 'viewer') {
      if (this.viewers(server).length >= MAX_VIEWERS) {
        server.send(JSON.stringify({ error: `Too many viewers (${MAX_VIEWERS}). Try again later.` }));
        server.close(1013, 'Too many viewers');
      } else {
        this.viewersChanged();
      }
      return new Response(null, { status: 101, webSocket: client });
    }

    const others = this.ctx.getWebSockets(role).filter(socket => socket !== server && socket.readyState === WebSocket.OPEN);
    if (role === 'device') {
      for (const old of others) old.close(1012, 'ESP32 reconnected');
      const phone = this.socket('phone');
      if (phone) this.stopPhone(phone, 'ESP32 reconnected. Start video again.', 1012);
      this.viewersChanged();
    } else {
      for (const phone of others) {
        const session = phone.deserializeAttachment();
        if (session.leaseId && Date.now() >= session.expiresAt) {
          this.stopPhone(phone, this.expiryMessage(session));
        }
      }
      const device = this.socket('device');
      const attached = device?.deserializeAttachment();
      if (others.some(phone => phone.deserializeAttachment().leaseId) || attached?.leaseId || attached?.pending?.length) {
        this.stopPhone(server, BUSY_MESSAGE);
      } else if (!device) {
        this.stopPhone(server, 'ESP32 is offline.');
      } else {
        const leaseId = crypto.getRandomValues(new Uint32Array(1))[0] || 1;
        const expiresAt = Date.now() + LEASE_TIMEOUT_MS;
        server.serializeAttachment({ ...state, leaseId, expiresAt, granted: false });
        device.serializeAttachment({ ...attached, leaseId });
        device.send(leasePacket(ACQUIRE, leaseId));
        await this.ctx.storage.setAlarm(expiresAt);
      }
    }
    return new Response(null, { status: 101, headers, webSocket: client });
  }

  // Route one incoming message according to who sent it.
  async webSocketMessage(socket, message) {
    const sender = socket.deserializeAttachment();
    if (sender?.role === 'viewer') {
      // Viewers send 'ACK' per frame shown (opens the flow-control window)
      // and 'QUALITY n' to change the stream's JPEG quality.
      if (message === 'ACK') this.inflight.set(sender.connection, Math.max(0, (this.inflight.get(sender.connection) ?? 0) - 1));
      const quality = typeof message === 'string' ? Number(message.match(QUALITY_MESSAGE)?.[1]) : NaN;
      if (quality >= 1 && quality <= 100) {
        const device = this.socket('device');
        const state = device?.deserializeAttachment();
        // Only firmware that reported a quality understands the packet.
        if (state?.quality && state.quality !== quality) device.send(new Uint8Array([QUALITY_PACKET, quality, 0]).buffer);
      }
      return;
    }
    if (socket.readyState !== WebSocket.OPEN || socket !== this.socket(sender.role)) return;
    if (sender.role === 'phone') {
      if (!sender.granted || Date.now() >= sender.expiresAt) {
        this.stopPhone(socket, this.expiryMessage(sender));
        return;
      }
      // Clock sync request for the page's latency measurements.
      if (message === 'CLOCK') {
        socket.send(JSON.stringify({ clockMs: Date.now() }));
        return;
      }
      if (!validImage(message)) {
        socket.close(1003, 'Invalid image payload');
        return;
      }
      const device = this.socket('device');
      if (!device) { socket.close(1013, 'ESP32 is offline'); return; }
      const state = device.deserializeAttachment();
      if (state.leaseId !== sender.leaseId) { this.stopPhone(socket, BUSY_MESSAGE); return; }
      const id = new DataView(message).getUint32(0);
      // Flow control: at most `window` frames may be at the device at once.
      const pending = state.pending ?? [];
      if (pending.length >= (state.window ?? 1)) {
        if (Date.now() - pending[0].since > 25000) device.close(1011, 'FPGA receipt timed out');
        socket.send(JSON.stringify({ id, ok: false, error: 'ESP32 is still processing a frame. Try again.' }));
        return;
      }
      // Store ownership on the device socket so an old receipt cannot reach a new browser.
      // The device answers frames in the order it received them.
      device.serializeAttachment({ ...state, pending: [...pending, { id, owner: sender.connection, since: Date.now(), size: message.byteLength - 6 }] });
      device.send(message);
      return;
    }

    // ---- from here on the sender is the device ----
    // Camera frame: fan out to every viewer whose window is not full.
    if (cameraFrame(message)) {
      for (const viewer of this.viewers()) {
        const id = viewer.deserializeAttachment().connection;
        const waiting = this.inflight.get(id) ?? 0;
        if (waiting >= VIEWER_WINDOW) continue;
        this.inflight.set(id, waiting + 1);
        viewer.send(message);
      }
      return;
    }
    // Camera status: whether the FPGA's camera mode is live, and its quality.
    if (message instanceof ArrayBuffer && message.byteLength === 4 && new Uint8Array(message)[0] === CAMERA_STATUS) {
      const [, camera, quality] = new Uint8Array(message);
      socket.serializeAttachment({ ...sender, camera: camera === 1, quality: quality || null });
      this.viewersChanged();
      return;
    }
    // Lease reply: on GRANTED the phone may send frames for CAMERA_SESSION_MS.
    if (message instanceof ArrayBuffer && message.byteLength === 5) {
      const packet = new DataView(message);
      const action = packet.getUint8(0), leaseId = packet.getUint32(1);
      const phone = this.socket('phone');
      const session = phone?.deserializeAttachment();
      if (sender.leaseId !== leaseId || session?.leaseId !== leaseId || session.granted) return;
      if (Date.now() >= session.expiresAt) { this.stopPhone(phone, this.expiryMessage(session)); return; }
      if (action === DENIED) { this.stopPhone(phone, BUSY_MESSAGE); return; }
      if (action !== GRANTED) { socket.close(1003, 'Invalid ESP32 permission reply'); return; }
      const expiresAt = Date.now() + CAMERA_SESSION_MS;
      phone.serializeAttachment({ ...session, granted: true, expiresAt });
      await this.ctx.storage.setAlarm(expiresAt);
      phone.send(JSON.stringify({ ready: true, timingClock: true, window: sender.window ?? 1 }));
      return;
    }
    // LCD display time of the frame whose receipt came last.
    if (message instanceof ArrayBuffer && message.byteLength === 8) {
      const view = new DataView(message);
      const phone = this.socket('phone');
      if (sender.display?.id === view.getUint32(0) && phone?.deserializeAttachment().connection === sender.display.owner) {
        phone.send(JSON.stringify({ displayId: sender.display.id, lcdMs: view.getUint32(4) / 10 }));
      }
      socket.serializeAttachment({ ...sender, display: null });
      return;
    }
    if (!(message instanceof ArrayBuffer) || ![7, 35].includes(message.byteLength)) {
      socket.close(1003, 'Invalid ESP32 receipt');
      return;
    }
    // Receipt: must answer the oldest pending frame.  status bit 0 = delivered
    // to the FPGA, bit 1 = the `displayed` byte is valid.
    const id = new DataView(message).getUint32(0);
    const [frame, ...rest] = sender.pending ?? [];
    if (!frame || id !== frame.id) {
      socket.close(1008, 'Unexpected ESP32 receipt');
      return;
    }
    socket.serializeAttachment({ ...sender, pending: rest, display: frame });
    const phone = this.socket('phone');
    if (phone?.deserializeAttachment().connection !== frame.owner) return;
    const [, , , , status, classification, displayed] = new Uint8Array(message);
    const result = status & 1
      ? { id, ok: true, spiBytes: frame.size, classification: CLASSES[classification] ?? null, videoDisplayed: status & 2 ? displayed : null }
      : { id, ok: false, error: 'ESP32 could not deliver the frame. Check the FPGA and serial log.' };
    // Failed receipts reuse the classification byte. Older firmware sends 0xff.
    if (!result.ok && classification === 1) {
      result.error = 'The FPGA is not accepting browser video. Run final_application with SW15 down (SW15 up is camera mode).';
    } else if (!result.ok && classification === 2) {
      result.code = 'jpeg-video-unsupported';
      result.error = 'The FPGA supports RGB565 video only. Turn off JPEG compression.';
    }
    // Extended receipt: SPI time (us), FPGA processing and classification
    // time (0.1 ms units, 0xffffffff = not measured), and the device's
    // arrival / reply timestamps (ms, u64).
    if (message.byteLength === 35) {
      const view = new DataView(message);
      const processing = view.getUint32(11), classification = view.getUint32(15);
      result.timing = {
        spiPayloadMs: view.getUint32(7) ? view.getUint32(7) / 1000 : null,
        fpgaProcessingMs: processing === 0xffffffff ? null : processing / 10,
        fpgaClassificationMs: classification === 0xffffffff ? null : classification / 10,
        deviceArrivalMs: Number(view.getBigUint64(19)),
        deviceReplyMs: Number(view.getBigUint64(27)),
      };
    }
    phone.send(JSON.stringify(result));
  }

  // Lease / session timer: stop a phone whose lease request or session expired.
  async alarm() {
    const phone = this.socket('phone');
    if (!phone) return;
    const session = phone.deserializeAttachment();
    if (!session.leaseId) return;
    if (Date.now() >= session.expiresAt) {
      this.stopPhone(phone, this.expiryMessage(session));
    } else {
      // An alarm from an earlier session can run after a new browser connects.
      await this.ctx.storage.setAlarm(session.expiresAt);
    }
  }

  // Clean up after any socket closes; a lost device ends the phone's session.
  webSocketClose(socket) {
    const attachment = socket.deserializeAttachment();
    const role = attachment?.role;
    if (role === 'viewer') {
      this.inflight.delete(attachment.connection);
      if (socket.readyState === WebSocket.CLOSING) socket.close();
      this.viewersChanged(socket);
      return;
    }
    if (role === 'phone') this.release(socket);
    // Explicitly finish the closing handshake on compatibility dates before automatic close replies.
    if (socket.readyState === WebSocket.CLOSING) socket.close();
    if (role === 'device' && !this.socket('device')) {
      const phone = this.socket('phone');
      if (phone) this.stopPhone(phone, 'ESP32 disconnected', 1013);
      this.viewersChanged();
    }
  }

  webSocketError(socket) {
    if (socket.readyState === WebSocket.OPEN) socket.close(1011, 'Connection error');
    this.webSocketClose(socket);
  }
}
