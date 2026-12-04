/**
 * Browser-side image processing, independent of Svelte and the device API.
 * Geometry is expressed in original source pixels; only prepareImage touches
 * the DOM/canvas. The byte helpers remain usable in Node unit tests.
 *
 * A file's compression/bit depth is not its upload representation. Decoding
 * produces RGBA pixels; we explicitly repack them as RGB565 or RGB888, or
 * re-encode them as a baseline 4:2:0 JPEG (jpeg.js) that the FPGA decodes in
 * hardware. The ESP32 forwards the bytes without decoding or resizing them.
 */
import { encodeJpeg } from './jpeg.js';

// Keep this size synchronized with the ESP32 allocation and FPGA image receiver.
export const OUTPUT_SIZE = 320;
// This bounds the compressed input file, not the resulting raw upload size.
export const MAX_FILE_BYTES = 30 * 1024 * 1024;
// Upload formats: protocol values sent to the ESP32 as format=...
export const FORMATS = {
  jpeg: { label: 'JPEG', detail: 'baseline 4:2:0, decoded on the FPGA' },
  raw16: { label: 'Raw 16-bit', detail: 'RGB565 · 200 KiB', depth: 16 },
  raw24: { label: 'Raw 24-bit', detail: 'RGB888 · 300 KiB', depth: 24 },
};
export const DEFAULT_QUALITY = 95;

// Each axis needs 320 source pixels. An area of 320*320 alone is insufficient:
// a very wide but short photograph still cannot supply the required square.
export function validateDimensions(width, height) {
  if (width < OUTPUT_SIZE || height < OUTPUT_SIZE) {
    throw new Error('Choose an image at least 320 × 320 pixels. Any aspect ratio is welcome.');
  }
}

/**
 * Convert UI sliders to a square source rectangle.
 * size is a requested side length in pixels; x/y are 0..100 position sliders.
 * Return integer source-pixel coordinates to avoid selecting fractional edges.
 */
export function cropRectangle(width, height, size, x, y) {
  validateDimensions(width, height);
  const side = Math.round(Math.max(OUTPUT_SIZE, Math.min(size, width, height)));
  // Clamp the side before calculating movement: legal travel is width-side
  // horizontally and height-side vertically. At 100%, the far edge touches
  // the source edge; at 50%, the square is centered in the available space.
  return {
    size: side,
    x: Math.round(Math.max(0, Math.min(100, x)) / 100 * (width - side)),
    y: Math.round(Math.max(0, Math.min(100, y)) / 100 * (height - side)),
  };
}

// Canvas always gives us RGBA8888, regardless of the source file's encoding.
// Composite transparency onto white before quantizing or exporting.
// Input layout: [R,G,B,A, R,G,B,A, ...], with bytes in row-major order.
// Output layout: two big-endian RGB565 bytes or three R,G,B bytes per pixel.
export function encodePixels(rgba, depth) {
  if (depth !== 16 && depth !== 24) throw new Error('Select 16-bit or 24-bit color.');
  if (rgba.length % 4) throw new Error('Invalid RGBA pixel buffer.');
  const bytes = new Uint8Array(rgba.length / 4 * (depth / 8));
  // i advances across four-channel input; j advances across packed output.
  // Allocate once because an image has 102400 pixels, so per-pixel arrays would
  // create unnecessary allocations and garbage collection on a phone.
  for (let i = 0, j = 0; i < rgba.length; i += 4) {
    const alpha = rgba[i + 3] / 255;
    // Straight-alpha composition: output = source*alpha + white*(1-alpha).
    // This also handles callers that pass transparent pixels directly rather
    // than using prepareImage's already white-backed canvas.
    const r = Math.round(rgba[i] * alpha + 255 * (1 - alpha));
    const g = Math.round(rgba[i + 1] * alpha + 255 * (1 - alpha));
    const b = Math.round(rgba[i + 2] * alpha + 255 * (1 - alpha));
    if (depth === 16) {
      // Keep the high 5 red, 6 green, and 5 blue bits, then pack RRRRRGGGGGGBBBBB.
      // Example: pure red becomes 0xF800, emitted as [0xF8,0x00]. The explicit
      // shifts avoid depending on the computer's native integer byte order.
      const pixel = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
      bytes[j++] = pixel >> 8;
      bytes[j++] = pixel & 255;
    } else {
      // RGB888 retains all eight bits in each color channel. Alpha is omitted
      // entirely; adding it would create an invalid four-byte-per-pixel frame.
      bytes[j++] = r; bytes[j++] = g; bytes[j++] = b;
    }
  }
  return bytes;
}

// Decode OUR packed bytes for display, rather than showing the unquantized
// source. This makes a 16-bit preview reflect the color loss in the SPI upload.
// bytes/depth are expected to be a valid matching pair from encodePixels.
export function previewPixels(bytes, depth) {
  const rgba = new Uint8ClampedArray(bytes.length / (depth / 8) * 4);
  for (let i = 0, j = 0; i < bytes.length;) {
    if (depth === 16) {
      const p = (bytes[i++] << 8) | bytes[i++];
      const r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
      // Replicate high bits into the newly exposed low bits to span 0..255.
      // Merely shifting left would make maximum 5-bit white only 248, not 255.
      rgba[j++] = (r << 3) | (r >> 2);
      rgba[j++] = (g << 2) | (g >> 4);
      rgba[j++] = (b << 3) | (b >> 2);
    } else {
      // RGB888 is already full precision; copy channels into four-byte RGBA.
      rgba[j++] = bytes[i++]; rgba[j++] = bytes[i++]; rgba[j++] = bytes[i++];
    }
    rgba[j++] = 255;
    // Both upload formats are opaque, so every reconstructed alpha is 255.
  }
  return rgba;
}

// Data URL for a byte array, built in chunks (String.fromCharCode has an
// argument-count limit, and a JPEG can be a few hundred KiB).
function dataUrl(bytes, type) {
  let text = '';
  for (let i = 0; i < bytes.length; i += 0x8000) text += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return `data:${type};base64,${btoa(text)}`;
}

/**
 * Turn a decoded HTMLImageElement + square crop into the final payload/preview.
 * This runs in the phone/computer browser, never on the ESP32. The caller keeps
 * the returned bytes for Submit; the data URL is only for the local <img>.
 * format is a FORMATS key; quality (1..100) applies to JPEG only.
 * Returns { bytes, preview, encodeMs }: encodeMs is the time this device took
 * to convert/compress the 320x320 pixels (not counting the resize).
 */
export function prepareImage(image, crop, format, quality = DEFAULT_QUALITY) {
  if (!FORMATS[format]) throw new Error('Select JPEG, 16-bit, or 24-bit upload.');
  const canvas = document.createElement('canvas');
  canvas.width = canvas.height = OUTPUT_SIZE;
  const context = canvas.getContext('2d', { willReadFrequently: true });
  // Request a context suited to pixel readback. It can be null when canvas is
  // unavailable, so report a useful error instead of failing on the next call.
  if (!context) throw new Error('Your browser does not support image processing.');
  context.fillStyle = '#fff';
  context.fillRect(0, 0, OUTPUT_SIZE, OUTPUT_SIZE);
  // drawImage composites transparent source pixels over this white rectangle.
  context.imageSmoothingEnabled = true;
  context.imageSmoothingQuality = 'high';
  // The nine-argument overload maps the selected SOURCE square to the entire
  // 320x320 DESTINATION canvas. Larger crops are resized exactly once here.
  context.drawImage(image, crop.x, crop.y, crop.size, crop.size, 0, 0, OUTPUT_SIZE, OUTPUT_SIZE);
  const pixels = context.getImageData(0, 0, OUTPUT_SIZE, OUTPUT_SIZE).data;
  const start = performance.now();
  if (format === 'jpeg') {
    // Compression happens here, on the phone or computer. The preview is the
    // JPEG file itself, decoded by the browser, so artifacts are visible.
    const bytes = encodeJpeg(pixels, OUTPUT_SIZE, OUTPUT_SIZE, quality);
    return { bytes, preview: dataUrl(bytes, 'image/jpeg'), encodeMs: performance.now() - start };
  }
  const depth = FORMATS[format].depth;
  const bytes = encodePixels(pixels, depth);
  const encodeMs = performance.now() - start;
  // Replace the canvas contents with a reconstruction of the actual upload
  // precision. Only that display copy is encoded as PNG, not the wire payload.
  context.putImageData(new ImageData(previewPixels(bytes, depth), OUTPUT_SIZE, OUTPUT_SIZE), 0, 0);
  return { bytes, preview: canvas.toDataURL('image/png'), encodeMs };
}
