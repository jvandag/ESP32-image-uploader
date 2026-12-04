/**
 * Baseline JPEG encoder for the FPGA's hardware decoder (hdl/jpeg, core_jpeg).
 *
 * Why not canvas.toBlob('image/jpeg')? The browser picks the chroma
 * subsampling itself (Chrome and Safari switch to 4:4:4 at high quality), and
 * may add restart markers or other features. This encoder always writes what
 * the FPGA decoder supports and was verified with:
 *   - baseline sequential DCT (SOF0), 8-bit samples, Huffman coding
 *   - YCbCr 4:2:0: Y sampled 2x2, Cb and Cr 1x1 (one 16x16 MCU = 4 Y + Cb + Cr)
 *   - no restart markers (no DRI), JFIF APP0, standard (Annex K) Huffman tables
 *   - quality 1..100 scales the Annex K quantization tables (IJG formula)
 *
 * Runs on the phone or computer; the ESP32 only forwards the bytes. Pure
 * JavaScript (no DOM), so the Node unit tests can run it too.
 */

// Zigzag order: ZIGZAG[k] = natural (row-major) index of the k-th coefficient.
const ZIGZAG = [
  0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
  35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
  58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
];

// Annex K.1 quantization tables (natural order), quality 50.
const LUMA_Q = [
  16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
  14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
  18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
  49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
];
const CHROMA_Q = [
  17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
  24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
  99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
  99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
];

// Annex K.3 Huffman tables: code counts per length 1..16, then the symbols.
const DC_LUMA = {
  counts: [0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0],
  symbols: [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11],
};
const DC_CHROMA = {
  counts: [0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0],
  symbols: [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11],
};
const AC_LUMA = {
  counts: [0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d],
  symbols: [
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
  ],
};
const AC_CHROMA = {
  counts: [0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77],
  symbols: [
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
  ],
};

// Canonical Huffman codes (Annex C): code[symbol], length[symbol].
function buildCodes(table) {
  const code = new Uint16Array(256), length = new Uint8Array(256);
  let next = 0, k = 0;
  for (let bits = 1; bits <= 16; bits++) {
    for (let i = 0; i < table.counts[bits - 1]; i++) {
      const symbol = table.symbols[k++];
      code[symbol] = next++;
      length[symbol] = bits;
    }
    next <<= 1;
  }
  return { code, length };
}
const CODES = {
  dcLuma: buildCodes(DC_LUMA), acLuma: buildCodes(AC_LUMA),
  dcChroma: buildCodes(DC_CHROMA), acChroma: buildCodes(AC_CHROMA),
};

// IJG quality scaling: 50 = the Annex K tables, 100 = all ones. Natural order.
export function quantTable(base, quality) {
  const q = Math.max(1, Math.min(100, Math.round(quality)));
  const scale = q < 50 ? Math.floor(5000 / q) : 200 - 2 * q;
  return base.map((v) => Math.max(1, Math.min(255, Math.floor((v * scale + 50) / 100))));
}

// 1-D DCT basis: COS[u*8+x] = c(u)/2 * cos((2x+1)u*pi/16); the 2-D DCT is this
// applied to the rows, then the columns (separable). Exact floating point.
const COS = new Float64Array(64);
for (let u = 0; u < 8; u++) {
  for (let x = 0; x < 8; x++) {
    COS[u * 8 + x] = (u === 0 ? Math.SQRT1_2 : 1) / 2 * Math.cos((2 * x + 1) * u * Math.PI / 16);
  }
}

// Growable byte buffer with a bit writer for the entropy-coded data.
class Writer {
  constructor(size) { this.bytes = new Uint8Array(size); this.n = 0; this.acc = 0; this.bits = 0; }
  byte(v) {
    if (this.n === this.bytes.length) {
      const grown = new Uint8Array(this.bytes.length * 2);
      grown.set(this.bytes);
      this.bytes = grown;
    }
    this.bytes[this.n++] = v;
  }
  word(v) { this.byte(v >> 8); this.byte(v & 255); }
  // Append `length` bits of `value`, MSB first. A 0xFF data byte is followed
  // by a stuffed 0x00 so the decoder does not read it as a marker.
  put(value, length) {
    this.acc = (this.acc << length) | (value & ((1 << length) - 1));
    this.bits += length;
    while (this.bits >= 8) {
      const b = (this.acc >> (this.bits - 8)) & 255;
      this.byte(b);
      if (b === 0xff) this.byte(0);
      this.bits -= 8;
    }
    this.acc &= (1 << this.bits) - 1;   // keep only the unwritten bits
  }
  // Pad the last byte with one-bits (T.81 F.1.2.3).
  flush() { if (this.bits > 0) this.put((1 << (8 - this.bits)) - 1, 8 - this.bits); }
}

// Magnitude category (number of bits) of a coefficient: 0 -> 0, +-1 -> 1, ...
function category(v) {
  let a = v < 0 ? -v : v, n = 0;
  while (a) { n++; a >>= 1; }
  return n;
}

function writeTable(w, cls, id, table) {
  w.word(0xffc4);
  w.word(2 + 1 + 16 + table.symbols.length);
  w.byte((cls << 4) | id);
  for (const c of table.counts) w.byte(c);
  for (const s of table.symbols) w.byte(s);
}

/**
 * Encode an RGBA image (Canvas ImageData layout) as a baseline 4:2:0 JPEG.
 * width and height must be multiples of 16 (one MCU). Transparent pixels are
 * composited onto white, the same as the raw formats (image.js encodePixels).
 * Returns a Uint8Array holding the whole .jpg file.
 */
export function encodeJpeg(rgba, width, height, quality = 95) {
  if (width % 16 || height % 16 || width <= 0 || height <= 0 || width > 65535 || height > 65535) {
    throw new Error('JPEG size must be a multiple of 16 pixels in each direction.');
  }
  if (rgba.length !== width * height * 4) throw new Error('Invalid RGBA pixel buffer.');
  const qLuma = quantTable(LUMA_Q, quality), qChroma = quantTable(CHROMA_Q, quality);

  // Color conversion (JFIF, full range) into planes, level-shifted by -128.
  const n = width * height;
  const Y = new Float32Array(n), Cb = new Float32Array(n), Cr = new Float32Array(n);
  for (let i = 0, p = 0; p < n; i += 4, p++) {
    const a = rgba[i + 3] / 255;
    const r = rgba[i] * a + 255 * (1 - a);
    const g = rgba[i + 1] * a + 255 * (1 - a);
    const b = rgba[i + 2] * a + 255 * (1 - a);
    Y[p] = 0.299 * r + 0.587 * g + 0.114 * b - 128;
    Cb[p] = -0.168736 * r - 0.331264 * g + 0.5 * b;
    Cr[p] = 0.5 * r - 0.418688 * g - 0.081312 * b;
  }
  // 4:2:0: each chroma sample is the mean of a 2x2 block of pixels (centered
  // siting, as libjpeg's default downsampler).
  const cw = width / 2, ch = height / 2;
  const Cb2 = new Float32Array(cw * ch), Cr2 = new Float32Array(cw * ch);
  for (let y = 0; y < ch; y++) {
    for (let x = 0; x < cw; x++) {
      const p = 2 * y * width + 2 * x;
      Cb2[y * cw + x] = (Cb[p] + Cb[p + 1] + Cb[p + width] + Cb[p + width + 1]) / 4;
      Cr2[y * cw + x] = (Cr[p] + Cr[p + 1] + Cr[p + width] + Cr[p + width + 1]) / 4;
    }
  }

  const w = new Writer(Math.max(4096, n));
  // SOI, JFIF APP0 (v1.01, aspect 1:1, no thumbnail)
  w.word(0xffd8);
  w.word(0xffe0); w.word(16);
  for (const c of [0x4a, 0x46, 0x49, 0x46, 0]) w.byte(c);
  w.word(0x0101); w.byte(0); w.word(1); w.word(1); w.byte(0); w.byte(0);
  // DQT: table 0 (luma), table 1 (chroma), 8-bit, zigzag order
  for (const [id, table] of [[0, qLuma], [1, qChroma]]) {
    w.word(0xffdb); w.word(67); w.byte(id);
    for (let k = 0; k < 64; k++) w.byte(table[ZIGZAG[k]]);
  }
  // SOF0: baseline, 8 bits, height, width, 3 components:
  // Y (id 1) 2x2 sampling, table 0; Cb (2) and Cr (3) 1x1, table 1
  w.word(0xffc0); w.word(17); w.byte(8); w.word(height); w.word(width); w.byte(3);
  w.byte(1); w.byte(0x22); w.byte(0);
  w.byte(2); w.byte(0x11); w.byte(1);
  w.byte(3); w.byte(0x11); w.byte(1);
  // DHT: DC 0, AC 0 (luma), DC 1, AC 1 (chroma)
  writeTable(w, 0, 0, DC_LUMA); writeTable(w, 1, 0, AC_LUMA);
  writeTable(w, 0, 1, DC_CHROMA); writeTable(w, 1, 1, AC_CHROMA);
  // SOS: 3 components, Y tables 0/0, Cb and Cr tables 1/1, full spectrum
  w.word(0xffda); w.word(12); w.byte(3);
  w.byte(1); w.byte(0x00); w.byte(2); w.byte(0x11); w.byte(3); w.byte(0x11);
  w.byte(0); w.byte(63); w.byte(0);

  const block = new Float64Array(64), tmp = new Float64Array(64);
  const coef = new Int32Array(64);
  const pred = [0, 0, 0];   // DC predictors: Y, Cb, Cr

  // Forward DCT, quantization and Huffman coding of one 8x8 block whose
  // top-left sample is plane[y0 * stride + x0].
  function codeBlock(plane, stride, x0, y0, q, c, dc, ac) {
    for (let y = 0; y < 8; y++) {
      for (let x = 0; x < 8; x++) block[y * 8 + x] = plane[(y0 + y) * stride + x0 + x];
    }
    for (let y = 0; y < 8; y++) {          // rows
      for (let u = 0; u < 8; u++) {
        let s = 0;
        for (let x = 0; x < 8; x++) s += COS[u * 8 + x] * block[y * 8 + x];
        tmp[y * 8 + u] = s;
      }
    }
    for (let u = 0; u < 8; u++) {          // columns
      for (let v = 0; v < 8; v++) {
        let s = 0;
        for (let y = 0; y < 8; y++) s += COS[v * 8 + y] * tmp[y * 8 + u];
        coef[v * 8 + u] = Math.round(s / q[v * 8 + u]);
      }
    }
    // DC: difference to the previous block of this component
    const diff = coef[0] - pred[c];
    pred[c] = coef[0];
    const dn = category(diff);
    w.put(dc.code[dn], dc.length[dn]);
    if (dn) w.put(diff < 0 ? diff - 1 : diff, dn);
    // AC: (zero run, size) symbols in zigzag order, ZRL for 16 zeros, EOB
    let run = 0;
    for (let k = 1; k < 64; k++) {
      const v = coef[ZIGZAG[k]];
      if (v === 0) { run++; continue; }
      while (run > 15) { w.put(ac.code[0xf0], ac.length[0xf0]); run -= 16; }
      const an = category(v);
      const symbol = (run << 4) | an;
      w.put(ac.code[symbol], ac.length[symbol]);
      w.put(v < 0 ? v - 1 : v, an);
      run = 0;
    }
    if (run) w.put(ac.code[0], ac.length[0]);
  }

  // MCUs left to right, top to bottom: Y00 Y01 Y10 Y11 Cb Cr
  for (let my = 0; my < height / 16; my++) {
    for (let mx = 0; mx < width / 16; mx++) {
      for (let by = 0; by < 2; by++) {
        for (let bx = 0; bx < 2; bx++) {
          codeBlock(Y, width, mx * 16 + bx * 8, my * 16 + by * 8, qLuma, 0, CODES.dcLuma, CODES.acLuma);
        }
      }
      codeBlock(Cb2, cw, mx * 8, my * 8, qChroma, 1, CODES.dcChroma, CODES.acChroma);
      codeBlock(Cr2, cw, mx * 8, my * 8, qChroma, 2, CODES.dcChroma, CODES.acChroma);
    }
  }
  w.flush();
  w.word(0xffd9);   // EOI
  return w.bytes.slice(0, w.n);
}

/**
 * Read the frame header of a JPEG and report whether the FPGA decoder can
 * take it. Returns { width, height, baseline, components, subsampling,
 * restart } where subsampling is '4:2:0', '4:4:4', 'gray' or 'other'.
 * Throws for data that is not a JPEG. (The ESP32 does the same check.)
 */
export function inspectJpeg(bytes) {
  if (bytes[0] !== 0xff || bytes[1] !== 0xd8) throw new Error('Not a JPEG file.');
  const info = { width: 0, height: 0, baseline: false, components: 0, subsampling: 'other', restart: false };
  let i = 2;
  while (i + 4 <= bytes.length) {
    if (bytes[i] !== 0xff) throw new Error('Corrupt JPEG marker structure.');
    const marker = bytes[i + 1];
    if (marker === 0xd8 || (marker >= 0xd0 && marker <= 0xd7) || marker === 0xff) { i += marker === 0xff ? 1 : 2; continue; }
    const length = (bytes[i + 2] << 8) | bytes[i + 3];
    if (marker === 0xdd) info.restart = ((bytes[i + 4] << 8) | bytes[i + 5]) !== 0;
    if (marker >= 0xc0 && marker <= 0xcf && marker !== 0xc4 && marker !== 0xc8 && marker !== 0xcc) {
      info.baseline = marker === 0xc0;
      info.height = (bytes[i + 5] << 8) | bytes[i + 6];
      info.width = (bytes[i + 7] << 8) | bytes[i + 8];
      info.components = bytes[i + 9];
      const s = [];
      for (let c = 0; c < info.components; c++) s.push(bytes[i + 11 + 3 * c]);
      if (info.components === 1) info.subsampling = 'gray';
      else if (info.components === 3 && s[0] === 0x22 && s[1] === 0x11 && s[2] === 0x11) info.subsampling = '4:2:0';
      else if (info.components === 3 && s.every((v) => v === 0x11)) info.subsampling = '4:4:4';
    }
    if (marker === 0xda) break;   // entropy-coded data follows
    i += 2 + length;
  }
  return info;
}
