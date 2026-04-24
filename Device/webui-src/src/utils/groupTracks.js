// groupTracks.js — group a flat list of tracks into {artist, album,
// year, tracks[]} clusters.
//
// Used by LibraryView's Tracks tab and by TrackPicker. Keeps the
// "same artist appears only once in the section header" visual
// grouping consistent across both surfaces.
//
// Sort order: artist, then year, then album, then track_number. Null
// / unknown fields get grouped under "Unknown artist" / "Unknown
// album" — matches the design's handling of untagged tracks.

export function groupTracksByAlbum(tracks) {
  const map = new Map();
  for (const t of tracks) {
    const artist = t.artist || 'Unknown artist';
    const album  = t.album  || 'Unknown album';
    const key = artist + '\u0000' + album;
    if (!map.has(key)) {
      map.set(key, { key, artist, album, year: t.year, tracks: [] });
    }
    map.get(key).tracks.push(t);
  }
  const groups = [...map.values()];
  groups.sort((a, b) => {
    const ar = a.artist.localeCompare(b.artist);
    if (ar !== 0) return ar;
    const y = (Number(a.year) || 0) - (Number(b.year) || 0);
    if (y !== 0) return y;
    return a.album.localeCompare(b.album);
  });
  for (const g of groups) {
    g.tracks.sort((a, b) =>
      (Number(a.track_number) || 0) - (Number(b.track_number) || 0));
  }
  return groups;
}
