const API = '/api/webrtc';
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

async function request(path, options = {}) {
  const response = await fetch(`${API}${path}`, {
    cache: 'no-store',
    signal: AbortSignal.timeout(8000),
    ...options,
  });
  if (!response.ok) throw new Error((await response.text()) || `WebRTC comparison failed (${response.status}).`);
  return response;
}

function gathered(connection) {
  if (connection.iceGatheringState === 'complete') return Promise.resolve();
  return new Promise((resolve, reject) => {
    function ready() {
      if (connection.iceGatheringState !== 'complete') return;
      clearTimeout(timer);
      connection.removeEventListener('icegatheringstatechange', ready);
      resolve();
    }
    const timer = setTimeout(() => {
      connection.removeEventListener('icegatheringstatechange', ready);
      reject(new Error('WebRTC could not gather local ICE candidates.'));
    }, 6000);
    connection.addEventListener('icegatheringstatechange', ready);
  });
}

function lanOffer(sdp, address) {
  // The direct LAN HTTP socket tells the ESP32 which browser interface is
  // reachable. Espressif's peer does not resolve browsers' mDNS ICE aliases.
  if (!/^\d{1,3}(\.\d{1,3}){3}$/.test(address)) throw new Error('The comparison requires an IPv4 LAN connection.');
  return sdp.replace(/^(a=candidate:\S+ \d+ udp \d+ )\S+\.local( \d+ typ host[^\r\n]*)/gim,
    (_, prefix, suffix) => prefix + address + suffix);
}

async function exchangeSignals(peer, channel, id) {
  const pending = [];
  const deadline = performance.now() + 8000;
  while (channel.readyState !== 'open' && performance.now() < deadline) {
    const signal = await (await request(`/signal?id=${id}`)).text();
    if (signal[0] === 'S') {
      await peer.setRemoteDescription({ type: 'answer', sdp: signal.slice(1) });
      for (const candidate of pending.splice(0)) await peer.addIceCandidate(candidate);
    } else if (signal[0] === 'C') {
      const candidate = { candidate: signal.slice(1).replace(/^a=/, '').trim(), sdpMLineIndex: 0 };
      if (peer.remoteDescription) await peer.addIceCandidate(candidate);
      else pending.push(candidate);
    } else {
      await sleep(25);
    }
  }
  if (channel.readyState !== 'open') throw new Error('WebRTC data channel did not open.');
}

function sendJpeg(channel, bytes) {
  const started = performance.now();
  return new Promise((resolve, reject) => {
    const timeout = setTimeout(() => finish(new Error('The ESP32 did not acknowledge the WebRTC JPEG.')), 10000);
    function finish(error, receipt) {
      clearTimeout(timeout);
      channel.removeEventListener('message', message);
      channel.removeEventListener('close', closed);
      channel.removeEventListener('bufferedamountlow', write);
      if (error) reject(error);
      else resolve({ receipt, ms: performance.now() - started });
    }
    function message(event) {
      try {
        const receipt = JSON.parse(event.data);
        if (!receipt.ok) throw new Error(receipt.error);
        finish(null, receipt);
      } catch (error) { finish(error); }
    }
    function closed() { finish(new Error('WebRTC closed before the ESP32 acknowledged the JPEG.')); }
    let offset = 0;
    function write() {
      try {
        for (; offset < bytes.length && channel.bufferedAmount < 32 * 1024; offset += 1024) {
          channel.send(bytes.subarray(offset, offset + 1024));
        }
      } catch (error) { finish(error); }
    }
    channel.bufferedAmountLowThreshold = 16 * 1024;
    channel.addEventListener('message', message);
    channel.addEventListener('close', closed);
    channel.addEventListener('bufferedamountlow', write);
    try {
      const header = new DataView(new ArrayBuffer(4));
      header.setUint32(0, bytes.length);
      channel.send(header);
      write();
    } catch (error) { finish(error); }
  });
}

export async function compareJpeg(jpeg, animal) {
  const bytes = new Uint8Array(await jpeg.arrayBuffer());
  const form = new FormData();
  form.append('image', jpeg, 'image.jpg');
  const httpStart = performance.now();
  const httpReceipt = await (await request(`/http?format=jpeg&bytes=${bytes.length}&animal=${animal}`, {
    method: 'POST', body: form,
  })).json();
  const httpMs = performance.now() - httpStart;

  const start = performance.now();
  const peer = new RTCPeerConnection({ iceServers: [] });
  const channel = peer.createDataChannel('image-upload', { ordered: true });
  let openedAt, id;
  channel.addEventListener('open', () => { openedAt = performance.now(); }, { once: true });
  try {
    const address = (await (await request('/address')).text()).trim();
    await peer.setLocalDescription(await peer.createOffer());
    await gathered(peer);
    const offer = lanOffer(peer.localDescription.sdp, address);
    const sessionId = (await (await request('/offer', { method: 'POST', body: offer })).text()).trim();
    if (!/^\d+$/.test(sessionId)) throw new Error('The ESP32 returned an invalid WebRTC session ID.');
    id = sessionId;
    await exchangeSignals(peer, channel, id);
    const first = await sendJpeg(channel, bytes);
    const firstMs = performance.now() - start;
    const repeat = await sendJpeg(channel, bytes);
    const receipts = [httpReceipt, first.receipt, repeat.receipt];
    if (!receipts.every(receipt => receipt.ok && receipt.bytes === bytes.length &&
                                   receipt.crc32 && receipt.crc32 === httpReceipt.crc32)) {
      throw new Error('The ESP32 did not confirm identical JPEG bytes for all three uploads.');
    }
    return {
      bytes: bytes.length, crc32: httpReceipt.crc32,
      httpMs, setupMs: (openedAt ?? start) - start, firstMs, firstDataMs: first.ms, repeatMs: repeat.ms,
    };
  } finally {
    peer.close();
    if (id) await request(`/close?id=${id}`, { method: 'POST' }).catch(() => {});
  }
}
