// Shared by the web pages and the cloud relay (cloud/worker.js), so both
// agree on how long one browser may send video to the FPGA.
export const CAMERA_SESSION_MS = 15 * 60 * 1000;
export const CAMERA_TIMEOUT_MESSAGE = 'Video stopped after 15 minutes. Start video to begin a new session.';

// Default camera for getUserMedia: the rear camera ('environment') on
// touch-only devices (phones, tablets); '' = let the browser choose.
export function defaultCameraFacing() {
  return window.matchMedia('(hover: none) and (pointer: coarse)').matches ? 'environment' : '';
}
