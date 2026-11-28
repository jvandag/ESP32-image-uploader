import { defineConfig } from '@playwright/test';

// Browser tests exercise the actual UI with mocked /api routes, not an ESP32.
export default defineConfig({
  // Keep browser specs separate from test/*.test.js, which uses Node's runner.
  testDir: './browser-tests',
  // Use installed Edge rather than downloading a separate browser. Change
  // channel if running on a machine without Microsoft Edge installed.
  use: { baseURL: 'http://127.0.0.1:5173', channel: 'msedge' },
  projects: [
    // Run the same specs at desktop/mobile sizes. Touch/mobile emulation is
    // useful layout coverage but does not replace testing a physical phone.
    { name: 'desktop', use: { viewport: { width: 1280, height: 900 } } },
    { name: 'mobile', use: { viewport: { width: 390, height: 844 }, isMobile: true, hasTouch: true } },
  ],
  // Start/stop an owned Vite server and wait for this URL. Direct Node invocation
  // works across Windows/Unix. Refuse reuse so tests cannot hit another app.
  webServer: { command: 'node node_modules/vite/bin/vite.js --host 127.0.0.1', url: 'http://127.0.0.1:5173', reuseExistingServer: false },
});
