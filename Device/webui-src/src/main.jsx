// main.jsx — React entry for the Mito management SPA.
//
// Pulled in by index.html (dev) and by the same path after Vite's
// build step (production). Output is inlined into a single-file
// manage.html via vite-plugin-singlefile — no separate JS/CSS
// assets need to be served by the device.

import React from 'react';
import ReactDOM from 'react-dom/client';
import App from './App.jsx';

import './styles/colors_and_type.css';
import './styles/paper.css';
import './styles/components.css';
import './styles/app.css';

ReactDOM.createRoot(document.getElementById('root')).render(
  <React.StrictMode>
    <App />
  </React.StrictMode>
);
