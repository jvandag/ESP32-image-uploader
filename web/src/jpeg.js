import encode, { init } from '@jsquash/jpeg/encode.js';
import wasmUrl from '@jsquash/jpeg/codec/enc/mozjpeg_enc.wasm?url';
import { cropCanvas, OUTPUT_SIZE } from './image.js';

let encoder;
async function loadEncoder() {
  const response = await fetch(wasmUrl);
  if (!response.ok) throw new Error('Could not load the JPEG encoder.');
  // The firmware's static file handler can serve WASM as application/octet-stream.
  await init(await WebAssembly.compile(await response.arrayBuffer()));
}

export async function prepareJpeg(image, crop, quality) {
  const { context } = cropCanvas(image, crop);
  return encodeJpegFrame(context.getImageData(0, 0, OUTPUT_SIZE, OUTPUT_SIZE), quality);
}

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
    chroma_subsample: 2,
    quant_table: 0,
    // Generate consistent Huffman tables for the encoded coefficients.
    optimize_coding: true,
  });
  return { blob: new Blob([bytes], { type: 'image/jpeg' }), compressionMs: performance.now() - started };
}
