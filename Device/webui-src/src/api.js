// api.js — thin wrapper around fetch() for the Mito device API.
//
// Dual mode:
//   - Production build (`npm run build`): calls fetch("/api/..."). The
//     bundle is served from the device; same-origin, no proxy needed.
//   - Dev (`npm run dev`): dispatches to src/mock-api.js instead of
//     hitting the network. Lets UI work happen on a laptop that isn't
//     tethered to the AP. Vite's tree-shaker drops the mock module
//     from production builds entirely (the `import.meta.env.DEV`
//     branch folds to a constant `false`).
//
// All methods return parsed JSON on success, throw ApiError on
// anything else. The mock raises objects with the same shape so
// callers can treat dev + prod errors identically.

import * as mock from './mock-api.js';

export class ApiError extends Error {
  constructor(status, body) {
    super(`API ${status}: ${body?.error || body || 'error'}`);
    this.status = status;
    this.body = body;
  }
}

// --- real implementation (production) --------------------------------

async function request(method, path, { body, headers = {} } = {}) {
  const opts = { method, headers: { ...headers } };
  if (body !== undefined) {
    if (body instanceof Blob || body instanceof ArrayBuffer || body instanceof Uint8Array) {
      opts.body = body;
    } else {
      opts.body = JSON.stringify(body);
      opts.headers['Content-Type'] = 'application/json';
    }
  }
  const res = await fetch(path, opts);
  if (!res.ok) {
    let errBody = null;
    try { errBody = await res.json(); } catch { errBody = await res.text(); }
    throw new ApiError(res.status, errBody);
  }
  if (res.status === 204) return null;
  const contentType = res.headers.get('content-type') || '';
  return contentType.includes('application/json') ? res.json() : res.text();
}

const realApi = {
  listTracks:        ()               => request('GET',    '/api/tracks'),
  uploadTrack:       (filename, blob) => request('POST',   '/api/tracks',
                                            { body: blob, headers: { 'X-Filename': filename } }),
  patchTrack:        (id, metadata)   => request('PATCH',  `/api/tracks/${id}`, { body: metadata }),
  deleteTrack:       (id)             => request('DELETE', `/api/tracks/${id}`),

  listPlaylists:     ()               => request('GET',    '/api/playlists'),
  getPlaylist:       (id)             => request('GET',    `/api/playlists/${id}`),
  createPlaylist:    (body)           => request('POST',   '/api/playlists', { body }),
  patchPlaylist:     (id, patch)      => request('PATCH',  `/api/playlists/${id}`, { body: patch }),
  deletePlaylist:    (id)             => request('DELETE', `/api/playlists/${id}`),
  setPlaylistTracks: (id, trackIds)   => request('PATCH',  `/api/playlists/${id}/tracks`,
                                                          { body: { track_ids: trackIds } }),

  currentCard:       ()               => request('GET',    '/api/current-card'),
  bindCard:          (uid, pid)       => request('POST',   `/api/cards/${encodeURIComponent(uid)}/playlist`,
                                                          { body: { playlist_id: pid } }),
  unbindCard:        (uid)            => request('DELETE', `/api/cards/${encodeURIComponent(uid)}`),

  exit:              ()               => request('POST',   '/api/exit'),
};

// --- mock wrapper (dev) ---------------------------------------------

const mockApi = {
  listTracks:        mock.listTracks,
  uploadTrack:       mock.uploadTrack,
  patchTrack:        mock.patchTrack,
  deleteTrack:       mock.deleteTrack,

  listPlaylists:     mock.listPlaylists,
  getPlaylist:       mock.getPlaylist,
  createPlaylist:    mock.createPlaylist,
  patchPlaylist:     mock.patchPlaylist,
  deletePlaylist:    mock.deletePlaylist,
  setPlaylistTracks: mock.setPlaylistTracks,

  currentCard:       mock.currentCardGet,
  bindCard:          mock.bindCard,
  unbindCard:        mock.unbindCard,

  exit:              mock.exit,
};

// --- selection ------------------------------------------------------

// `import.meta.env.DEV` is `true` during `vite dev`, folded to the
// constant `false` at build time. Rollup drops the unused branch +
// the mock module itself from the prod bundle.
export const api = import.meta.env.DEV ? mockApi : realApi;

// Re-exported for dev tooling (App.jsx dev toolbar uses it to
// simulate card insert/remove without the device).
export const devMock = import.meta.env.DEV ? mock : null;
