import { mount } from 'svelte';
// Importing the root component lets Vite compile .svelte markup/state into JS.
import App from './App.svelte';
// A CSS import is bundled as a hashed stylesheet next to the production JS.
import './app.css';

// The static index.html provides #app; Svelte owns its contents after mounting.
// This is a browser-only app, so it needs no server-side rendering framework.
mount(App, { target: document.getElementById('app') });
