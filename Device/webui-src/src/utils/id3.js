// id3.js — extract title / artist / album / year / track_number
// from an audio File using jsmediatags.
//
// jsmediatags handles ID3v1, ID3v2, MP4, Vorbis (OGG/FLAC). We only
// care about a handful of common tags and gracefully fall back to
// the file basename as the title when nothing is readable.

import jsmediatags from 'jsmediatags/dist/jsmediatags.min.js';

// Strip the extension + any "NN - " / "NN_" prefix from the filename
// for use as a fallback title. Matches what most users expect when
// their files are named `03 - Song.mp3`.
function fallbackTitle(file) {
  let name = file.name.replace(/\.[^.]+$/, '');         // strip extension
  name = name.replace(/^\s*\d+\s*[-_.)\s]+\s*/, '');    // strip track-num prefix
  return name.trim() || file.name;
}

// Parse the tags we care about out of the jsmediatags result. The
// library returns different shapes for ID3v1 vs v2 vs MP4 vs Vorbis
// — tags object is normalized, but we still defensively check types.
function extractTags(result, file) {
  const t = result?.tags || {};
  const pickStr = (...keys) => {
    for (const k of keys) {
      const v = t[k];
      if (typeof v === 'string' && v.trim()) return v.trim();
      if (v && typeof v.data === 'string' && v.data.trim()) return v.data.trim();
    }
    return null;
  };
  const pickNum = (...keys) => {
    for (const k of keys) {
      const v = t[k];
      if (v == null) continue;
      // "track" tag can be "3/12" — strip the denominator
      const raw = typeof v === 'string' ? v : (v?.data ?? v);
      const n = parseInt(String(raw).split('/')[0], 10);
      if (Number.isFinite(n) && n > 0 && n < 65535) return n;
    }
    return null;
  };

  return {
    title:        pickStr('title', 'TIT2') || fallbackTitle(file),
    artist:       pickStr('artist', 'TPE1', 'albumArtist', 'TPE2'),
    album:        pickStr('album', 'TALB'),
    track_number: pickNum('track', 'TRCK'),
    year:         pickNum('year', 'TYER', 'TDRC'),
  };
}

// Resolves to { title, artist, album, track_number, year }. Fields
// other than `title` may be null if the tag was absent.
export function extractId3(file) {
  return new Promise((resolve) => {
    try {
      jsmediatags.read(file, {
        onSuccess: (result) => resolve(extractTags(result, file)),
        // On error we still succeed — just with the filename fallback.
        // The user can clean up metadata in the review phase either
        // way, and unreadable tags aren't worth blocking the flow.
        onError: () => resolve({
          title:        fallbackTitle(file),
          artist:       null,
          album:        null,
          track_number: null,
          year:         null,
        }),
      });
    } catch (e) {
      resolve({
        title:        fallbackTitle(file),
        artist:       null,
        album:        null,
        track_number: null,
        year:         null,
      });
    }
  });
}
