import { DurableObject } from 'cloudflare:workers';

const FRAME_BYTES = 4 + 320 * 320 * 2;
const PROTOCOL = 'esp32-camera-v1';
const CLASSES = ['bird', 'cat', 'dog', 'horse'];
const TOKEN = /^[a-f0-9]{64}$/;

function matches(value, secret) {
  if (!TOKEN.test(value ?? '') || !TOKEN.test(secret ?? '')) return false;
  const encoder = new TextEncoder();
  return crypto.subtle.timingSafeEqual(encoder.encode(value), encoder.encode(secret));
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const role = url.pathname === '/api/camera' ? 'phone' :
      url.pathname === '/api/device' ? 'device' : null;
    if (!role) return new Response('Not found', { status: 404 });
    if (request.method !== 'GET' || request.headers.get('Upgrade')?.toLowerCase() !== 'websocket') {
      return new Response('WebSocket required', { status: 426 });
    }
    if (role === 'phone') {
      const protocols = (request.headers.get('Sec-WebSocket-Protocol') ?? '').split(',').map(value => value.trim());
      const local = ['localhost', '127.0.0.1', '[::1]'].includes(url.hostname);
      const origin = `${local && url.protocol === 'http:' ? 'http:' : 'https:'}//${url.host}`;
      if (request.headers.get('Origin') !== origin || protocols.length !== 2 ||
          protocols[0] !== PROTOCOL || !matches(protocols[1], env.CAMERA_TOKEN)) {
        return new Response('Forbidden', { status: 403 });
      }
    } else if (!matches(request.headers.get('Authorization')?.match(/^Bearer (.+)$/)?.[1], env.DEVICE_TOKEN)) {
      return new Response('Forbidden', { status: 403 });
    }
    // Forward only the trusted role to the internal object. Each deployment pairs one device.
    return env.CAMERA.getByName('camera').fetch(`https://relay.internal/${role}`, {
      headers: { Upgrade: 'websocket' },
    });
  },
};

export class CameraRelay extends DurableObject {
  socket(role) {
    return this.ctx.getWebSockets(role).find(socket => socket.readyState === WebSocket.OPEN);
  }

  fetch(request) {
    const role = new URL(request.url).pathname.slice(1);
    const [client, server] = Object.values(new WebSocketPair());
    const headers = role === 'phone' ? { 'Sec-WebSocket-Protocol': PROTOCOL } : {};
    this.ctx.acceptWebSocket(server, [role]);
    server.serializeAttachment({ role, connection: crypto.randomUUID() });

    const others = this.ctx.getWebSockets(role).filter(socket => socket !== server && socket.readyState === WebSocket.OPEN);
    if (role === 'device') {
      for (const old of others) old.close(1012, 'ESP32 reconnected');
      if (others.length) this.socket('phone')?.close(1012, 'ESP32 reconnected. Start video again.');
    } else if (others.length || !this.socket('device')) {
      const error = others.length ? 'Another browser is streaming.' : 'ESP32 is offline.';
      server.send(JSON.stringify({ error }));
      server.close(1008, error);
    } else {
      server.send(JSON.stringify({ ready: true }));
    }
    return new Response(null, { status: 101, headers, webSocket: client });
  }

  webSocketMessage(socket, message) {
    const sender = socket.deserializeAttachment();
    if (socket.readyState !== WebSocket.OPEN || socket !== this.socket(sender.role)) return;
    if (sender.role === 'phone') {
      if (!(message instanceof ArrayBuffer) || message.byteLength !== FRAME_BYTES) {
        socket.close(1003, 'Expected one RGB565 frame');
        return;
      }
      const device = this.socket('device');
      if (!device) { socket.close(1013, 'ESP32 is offline'); return; }
      const state = device.deserializeAttachment();
      const id = new DataView(message).getUint32(0);
      if (state.pending) {
        if (Date.now() - state.pending.since > 25000) device.close(1011, 'FPGA receipt timed out');
        socket.send(JSON.stringify({ id, ok: false, error: 'ESP32 is still processing a frame. Try again.' }));
        return;
      }
      // Store ownership on the device socket so an old receipt cannot reach a new browser.
      device.serializeAttachment({ ...state, pending: { id, owner: sender.connection, since: Date.now() } });
      device.send(message);
      return;
    }

    if (!(message instanceof ArrayBuffer) || message.byteLength !== 7) {
      socket.close(1003, 'Invalid ESP32 receipt');
      return;
    }
    const id = new DataView(message).getUint32(0);
    if (!sender.pending || id !== sender.pending.id) {
      socket.close(1008, 'Unexpected ESP32 receipt');
      return;
    }
    socket.serializeAttachment({ role: sender.role, connection: sender.connection });
    const phone = this.socket('phone');
    if (phone?.deserializeAttachment().connection !== sender.pending.owner) return;
    const [, , , , status, classification, displayed] = new Uint8Array(message);
    const result = status & 1
      ? { id, ok: true, classification: CLASSES[classification] ?? null, videoDisplayed: status & 2 ? displayed : null }
      : { id, ok: false, error: 'ESP32 could not deliver the frame. Check the FPGA and serial log.' };
    phone.send(JSON.stringify(result));
  }

  webSocketClose(socket) {
    const role = socket.deserializeAttachment()?.role;
    // Explicitly finish the closing handshake on compatibility dates before automatic close replies.
    if (socket.readyState === WebSocket.CLOSING) socket.close();
    if (role === 'device' && !this.socket('device')) this.socket('phone')?.close(1013, 'ESP32 disconnected');
  }

  webSocketError(socket) {
    if (socket.readyState === WebSocket.OPEN) socket.close(1011, 'Connection error');
    this.webSocketClose(socket);
  }
}
