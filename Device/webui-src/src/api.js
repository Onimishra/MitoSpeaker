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

// XHR-based upload so we get per-file progress events. fetch()
// doesn't natively expose upload progress in most browsers. The
// server's POST /api/tracks returns 201 + JSON with the new track
// id and metadata.
//
// `metadata` is an optional object { title, artist, album, track_number,
// year }. Provided fields are sent URL-encoded in `X-Title` / `X-Artist`
// / `X-Album` / `X-Track-Number` / `X-Year` headers so the server can
// apply them atomically as part of the same request that commits the
// file. This replaces a separate PATCH-after-upload that used to fail
// independently under heap pressure during big-album uploads —
// leaving the track on disk but with empty tags. URL-encoding is
// mandatory: raw UTF-8 (or even a comma) in an HTTP header value is
// illegal per RFC 7230 and gets rejected by esp_http_server.
function realUploadWithProgress(filename, blob, onProgress, metadata = null, url = '/api/tracks') {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open('POST', url);
    xhr.setRequestHeader('X-Filename', filename);
    if (metadata) {
      const setIfPresent = (header, value) => {
        if (value == null) return;
        const s = String(value);
        if (!s.length) return;
        xhr.setRequestHeader(header, encodeURIComponent(s));
      };
      setIfPresent('X-Title',        metadata.title);
      setIfPresent('X-Artist',       metadata.artist);
      setIfPresent('X-Album',        metadata.album);
      setIfPresent('X-Track-Number', metadata.track_number);
      setIfPresent('X-Year',         metadata.year);
    }
    xhr.upload.addEventListener('progress', e => {
      if (e.lengthComputable && onProgress) onProgress(e.loaded / e.total);
    });
    xhr.addEventListener('load', () => {
      if (xhr.status >= 200 && xhr.status < 300) {
        try { resolve(JSON.parse(xhr.responseText)); }
        catch { resolve(null); }
      } else {
        let errBody = null;
        try { errBody = JSON.parse(xhr.responseText); }
        catch { errBody = xhr.responseText; }
        reject(new ApiError(xhr.status, errBody));
      }
    });
    xhr.addEventListener('error', () => reject(new ApiError(0, 'network error')));
    xhr.addEventListener('abort', () => reject(new ApiError(0, 'aborted')));
    xhr.send(blob);
  });
}

const realApi = {
  listTracks:        ()               => request('GET',    '/api/tracks'),
  uploadTrack:       (filename, blob) => request('POST',   '/api/tracks',
                                            { body: blob, headers: { 'X-Filename': filename } }),
  uploadTrackWithProgress: realUploadWithProgress,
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

  getSettings:       ()               => request('GET',    '/api/settings'),
  patchSettings:     (patch)          => request('PATCH',  '/api/settings', { body: patch }),

  getAudit:          ()               => request('GET',    '/api/audit'),
  repairAudit:       ()               => request('POST',   '/api/audit/repair'),

  exit:              ()               => request('POST',   '/api/exit'),
};

// --- mock wrapper (dev) ---------------------------------------------

// Mock upload simulates gradual progress over ~400 ms so the progress
// bar animates in dev. The mock's state update happens at the end,
// matching the real server's "the track appears in the index after
// the full upload commits". `metadata` mirrors the prod signature so
// the same UploadView code path runs in both modes.
function mockUploadWithProgress(filename, blob, onProgress, metadata = null) {
  return new Promise(async (resolve, reject) => {
    const steps = 8;
    for (let i = 1; i <= steps; i++) {
      await new Promise(r => setTimeout(r, 40));
      if (onProgress) onProgress(i / steps);
    }
    try { resolve(await mock.uploadTrack(filename, blob, metadata)); }
    catch (e) { reject(e); }
  });
}

// If VITE_UPLOAD_URL is set (e.g. https://httpbin.org/post or a
// webhook.site URL), dev mode routes the real XHR upload path at
// that URL instead of the mock. Lets us exercise the actual upload
// code locally without a device — useful when debugging why uploads
// silently fail on real hardware.
const UPLOAD_URL = import.meta.env.VITE_UPLOAD_URL;

const mockApi = {
  listTracks:        mock.listTracks,
  uploadTrack:       UPLOAD_URL
    ? (filename, blob) => request('POST', UPLOAD_URL, { body: blob, headers: { 'X-Filename': filename } })
    : mock.uploadTrack,
  uploadTrackWithProgress: UPLOAD_URL
    ? (filename, blob, onProgress, metadata) => realUploadWithProgress(filename, blob, onProgress, metadata, UPLOAD_URL)
    : mockUploadWithProgress,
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

  getSettings:       mock.getSettings,
  patchSettings:     mock.patchSettings,

  // Dev mock returns a stub empty audit so the SPA path that
  // pre-checks consistency on the Library view doesn't render a
  // banner in development. mock-api.js can grow real fixtures
  // later if we want to design the empty / non-empty states.
  getAudit:          () => Promise.resolve({
    run_at_unix: Math.floor(Date.now() / 1000),
    truncated: false,
    unknown_tracks: [], dangling_refs: [], orphan_sd_files: [],
  }),
  repairAudit:       () => Promise.resolve({
    pruned_refs: 0, dropped_tracks: 0,
    remaining_unknown: 0, remaining_dangling: 0, remaining_orphan_sd: 0,
  }),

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
