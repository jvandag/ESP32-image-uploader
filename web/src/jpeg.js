// Browser-side JPEG encoding for the FPGA's hardware decoder (MozJPEG in
// WebAssembly).  Output is restricted to what the decoder supports: baseline,
// Huffman coded, 4:2:0 chroma, no restart markers, one table per DQT segment.
import encode, { init } from '@jsquash/jpeg/encode.js';
import wasmUrl from '@jsquash/jpeg/codec/enc/mozjpeg_enc.wasm?url';
import { cropCanvas, OUTPUT_SIZE } from './image.js';

// Promise for the one-time WASM load (shared by all callers).
let encoder;
async function loadEncoder() {
  const response = await fetch(wasmUrl);
  if (!response.ok) throw new Error('Could not load the JPEG encoder.');
  // The firmware's static file handler can serve WASM as application/octet-stream.
  await init(await WebAssembly.compile(await response.arrayBuffer()));
}

// Rewrite MozJPEG's output into a form the FPGA decoder accepts: walk the
// marker segments up to SOS (start of scan), copying each one, but split a
// DQT that holds several tables into one DQT per table.
function fpgaJpegBlob(encoded) {
  const bytes = new Uint8Array(encoded);
  const parts = [bytes.subarray(0, 2)]; // SOI
  for (let offset = 2; offset + 4 <= bytes.length;) {
    const marker = bytes[offset + 1];
    const end = offset + 2 + (bytes[offset + 2] * 256 + bytes[offset + 3]);
    if (bytes[offset] !== 0xff || end < offset + 4 || end > bytes.length) break;
    if (marker === 0xda) {
      parts.push(bytes.subarray(offset)); // Keep the scan header, entropy data, and EOI together.
      return new Blob(parts, { type: 'image/jpeg' });
    }
    if (marker === 0xdb) {
      // jpeg_dqt.v reads one table ID per DQT segment. MozJPEG packs both
      // tables into one segment, which makes the FPGA overwrite the first.
      const tableSize = 65; // One precision/ID byte followed by 64 8-bit values.
      const start = offset + 4;
      if (end === start || (end - start) % tableSize !== 0) break;
      for (let table = start; table < end; table += tableSize) {
        if (bytes[table] > 3) throw new Error('Unsupported JPEG quantization table.');
        parts.push(new Uint8Array([0xff, 0xdb, 0x00, tableSize + 2]), bytes.subarray(table, table + tableSize));
      }
    } else {
      parts.push(bytes.subarray(offset, end));
    }
    offset = end;
  }
  throw new Error('Could not prepare the JPEG for the FPGA.');
}

// Crop/scale an image to the 320x320 upload size and JPEG-encode it.
export async function prepareJpeg(image, crop, quality) {
  const { context } = cropCanvas(image, crop);
  return encodeJpegFrame(context.getImageData(0, 0, OUTPUT_SIZE, OUTPUT_SIZE), quality);
}

// Encode 320x320 ImageData; returns the FPGA-ready Blob and the time taken.
export async function encodeJpegFrame(data, quality) {
  encoder ??= loadEncoder().catch(error => {
    encoder = undefined;
    throw error;
  });
  await encoder;
  const started = performance.now();
  const bytes = await encode(data, {
    quality,
    baseline: true,
    progressive: false,
    arithmetic: false,
    auto_subsample: false,
    chroma_subsample: 2,   // 4:2:0
    quant_table: 0,
    // Generate consistent Huffman tables for the encoded coefficients.
    optimize_coding: true,
  });
  const blob = fpgaJpegBlob(bytes);
  return { blob, compressionMs: performance.now() - started };
}
