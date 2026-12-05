export const CAMERA_SESSION_MS = 15 * 60 * 1000;
export const CAMERA_TIMEOUT_MESSAGE = 'Video stopped after 15 minutes. Start video to begin a new session.';

export function defaultCameraFacing() {
  return window.matchMedia('(hover: none) and (pointer: coarse)').matches ? 'environment' : '';
}
