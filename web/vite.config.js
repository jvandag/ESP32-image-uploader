import { defineConfig } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';

// Vite builds static files only. The ESP32 provides the runtime HTTP API;
// the development server simply proxies API requests to that physical device.
export default defineConfig(({ mode }) => ({
  // Compile Svelte components and provide development hot-module updates.
  plugins: [svelte()],
  // PlatformIO's default data directory is one level above web/. Empty it so
  // old hashed assets do not accumulate and waste ESP32 flash on every build.
  // Do not store hand-maintained files in data/: a build replaces that folder.
  build: { outDir: mode === 'cloud' ? '../cloud/dist' : '../data', emptyOutDir: true },
  server: {
    proxy: {
      // Relative /api URLs work in both modes: Vite forwards them in dev;
      // production requests go directly to the ESP32 that served the page.
      // VITE_DEVICE_URL overrides the default AP address; changeOrigin supplies
      // the device's Host header when forwarding a development request.
      '/api': { target: process.env.VITE_DEVICE_URL || 'http://192.168.4.1', changeOrigin: true },
    },
  },
}));
