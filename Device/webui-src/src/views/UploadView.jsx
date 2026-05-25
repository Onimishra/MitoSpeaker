// UploadView — four-phase upload flow.
//
//   pick      → file input; selected files become "pending" draft tracks
//   review    → ID3 metadata pre-populated; user cleans up per-group +
//               per-track before committing. Non-MP3 inputs (M4A, WAV,
//               FLAC, OGG, Opus, AIFF, …) are transcoded to MP3 in the
//               background here — review is interactive immediately
//               for ready files, just gated on the Upload button
//               until all transcodes finish. Metadata tags are
//               extracted from the source file (jsmediatags handles
//               ID3 + MP4 atoms; non-tagged formats fall through to
//               filename-derived defaults) BEFORE transcoding, then
//               preserved on the encoded MP3 — Web Audio's
//               decodeAudioData would otherwise strip them.
//   uploading → sequential POST /api/tracks per file, then PATCH per
//               file for metadata. Per-file status + overall progress.
//   complete  → three options: new playlist from these, add to existing,
//               or just land them in the library.
//
// Server side stays MP3-only — the firmware's audio actor uses a Helix
// MP3 decoder. Browser-side transcoding lets us accept anything the
// browser's Web Audio stack can decode without shipping a second
// decoder on the device. Quality target: 192 kbps CBR (see
// utils/transcode.js). Decode failures (DRM-protected files, exotic
// codecs not built into the browser, corrupt bytes) surface as a
// per-file error with a specific user-facing reason — see the
// classifyDecodeError helper in transcode.js.
//
// Server caps uploads at 50 MB per file. We enforce both extension +
// size client-side with clear messages so users don't wait out an
// upload to see a 400.

import { useEffect, useMemo, useRef, useState } from 'react';
import { Topbar } from '../components/Topbar.jsx';
import { Badge, Button, Eyebrow, Icon } from '../components/Primitives.jsx';
import { api, ApiError } from '../api.js';
import { extractId3 } from '../utils/id3.js';
import { fmtDuration } from '../utils/format.js';
import { playlistColor, playlistUsesPaper } from '../utils/colors.js';
import { transcodeToMp3, needsTranscode } from '../utils/transcode.js';

const MAX_FILE_MB       = 50;
const MAX_FILE_BYTES    = MAX_FILE_MB * 1024 * 1024;
// Anything the browser's Web Audio decodeAudioData can decode is a
// valid input — the transcoder gates on the actual decode call, so
// this list is just the file-picker filter + drop-time sanity check.
// We err on the side of letting things through; the decoder is the
// real authority and produces a clear error message if it can't.
const ACCEPTED_EXTS = [
  '.mp3',
  '.m4a', '.mp4', '.aac',
  '.wav', '.wave',
  '.flac',
  '.opus',
  '.ogg', '.oga',
  '.webm',
  '.aiff', '.aif',
];
// MIME list for the <input accept> attribute. Browsers vary on which
// MIME they tag a given file with (e.g. .flac is sometimes audio/flac,
// sometimes audio/x-flac, sometimes blank), so we list the common
// variants and the bare extensions as fallback.
const ACCEPTED_MIME = [
  'audio/mpeg', 'audio/mp4', 'audio/x-m4a', 'audio/aac',
  'audio/wav', 'audio/x-wav', 'audio/wave',
  'audio/flac', 'audio/x-flac',
  'audio/ogg', 'audio/opus',
  'audio/webm',
  'audio/aiff', 'audio/x-aiff',
  ...ACCEPTED_EXTS,
].join(',');
const ACCEPTED_HINT = 'MP3, M4A, WAV, FLAC, OGG, Opus, AIFF · up to 50 MB each';

export function UploadView({ refresh, navigate, onMenu, existingPlaylists }) {
  const [phase,  setPhase]  = useState('pick');    // pick | review | uploading | complete
  // Drafts shape:
  //   { tid, file, title, artist, album, track_number, year,
  //     status, id?, error?, progress?,
  //     transcode: null | { state: 'busy'|'failed', frac: 0..1, error?: string } }
  //   transcode === null means the file is ready (either MP3 to begin
  //   with, or transcoding finished). The Upload button is gated on
  //   every draft having transcode === null.
  const [drafts, setDrafts] = useState([]);
  const inputRef = useRef(null);

  // ---------- phase: pick ----------

  async function onFilesPicked(fileList) {
    const accepted = [];
    const rejected = [];
    for (const f of fileList) {
      const lower = f.name.toLowerCase();
      const okExt = ACCEPTED_EXTS.some(ext => lower.endsWith(ext));
      if (!okExt)                  { rejected.push({ f, reason: 'not a recognised audio file' }); continue; }
      if (f.size > MAX_FILE_BYTES) { rejected.push({ f, reason: `over ${MAX_FILE_MB} MB` }); continue; }
      accepted.push(f);
    }
    if (rejected.length && accepted.length === 0) {
      alert(`Can't upload these:\n\n${rejected.map(r => `• ${r.f.name} — ${r.reason}`).join('\n')}`);
      return;
    }
    if (rejected.length) {
      const proceed = confirm(`Skipping ${rejected.length} file${rejected.length === 1 ? '' : 's'} that can't be uploaded:\n\n${rejected.map(r => `• ${r.f.name} — ${r.reason}`).join('\n')}\n\nContinue with the ${accepted.length} remaining?`);
      if (!proceed) return;
    }

    // Build drafts immediately and switch to review. Non-MP3 files
    // start as transcode='queued' — no work is happening yet. The
    // review phase intentionally stays interactive-only (no CPU work
    // running in the background) so editing tags feels responsive
    // and the user picks when to commit to the heavy stuff. Clicking
    // "Upload to library" is what kicks off transcoding + uploading
    // together (see commitToUpload).
    const bases = accepted.map((file, i) => ({
      tid:          i + 1,
      file,
      title:        file.name.replace(/\.[^.]+$/, ''),
      artist:       null,
      album:        null,
      track_number: null,
      year:         null,
      status:       'pending',
      progress:     0,
      transcode:    needsTranscode(file) ? { state: 'queued', frac: 0 } : null,
    }));
    setDrafts(bases);
    setPhase('review');

    // ID3 tags from the SOURCE file. jsmediatags handles MP4 atoms,
    // so this works for both .mp3 and .m4a. Crucially we read tags
    // BEFORE transcoding — Web Audio's decodeAudioData strips them.
    accepted.forEach((file, i) => {
      extractId3(file).then(tags => {
        setDrafts(ds => ds.map(d => d.tid === i + 1 ? { ...d, ...tags } : d));
      });
    });
  }

  // Called when the user commits from the review phase. Kicks off the
  // transcoder against the current drafts snapshot — fire-and-forget,
  // it mutates state via setDrafts as files transition queued → busy
  // → ready. The uploading phase mounts immediately afterwards and its
  // pump finds files as they become ready.
  function commitToUpload() {
    runBackgroundTranscoding(drafts);
    setPhase('uploading');
  }

  // Walk the drafts in tid order, transcoding any whose transcode
  // field is non-null. Series, not parallel: each encode pegs the
  // main thread for several seconds; concurrent encodes would just
  // queue and make per-file progress meaningless. Updates happen via
  // setDrafts so removing a draft mid-encode doesn't crash — we
  // tolerate the matching draft having vanished.
  //
  // State transitions per file: queued → busy → null (ready) on
  // success, or queued → busy → failed on error. The 'busy' bump
  // happens here, not at draft creation, so the review phase never
  // shows a spinning bar for work that isn't actually running.
  async function runBackgroundTranscoding(initial) {
    for (const d of initial) {
      if (!d.transcode) continue;
      // Transition this file to actively-converting. The uploader
      // pump uses this state to know it has to wait for this one
      // (queued AND busy both count as "still converting").
      setDrafts(ds => ds.map(x => x.tid === d.tid && x.transcode
        ? { ...x, transcode: { state: 'busy', frac: 0 } }
        : x));
      try {
        const result = await transcodeToMp3(d.file, (p) => {
          setDrafts(ds => ds.map(x => x.tid === d.tid && x.transcode
            ? { ...x, transcode: { ...x.transcode, frac: p.frac } }
            : x));
        });
        setDrafts(ds => ds.map(x => x.tid === d.tid
          ? { ...x, file: result, transcode: null }
          : x));
      } catch (e) {
        console.error('transcode failed', d.file.name, e);
        // Prefer the TranscodeError's userMessage (specific reason +
        // suggestion). Fall back for any other unexpected throw.
        const msg = e?.userMessage
          || `Couldn't convert “${d.file.name}”. The file may be corrupt or in an unsupported format.`;
        setDrafts(ds => ds.map(x => x.tid === d.tid && x.transcode
          ? {
              ...x,
              transcode: { state: 'failed', frac: 0, error: msg },
            }
          : x));
      }
    }
  }

  if (phase === 'pick') {
    return (
      <PickPhase
        onMenu={onMenu}
        inputRef={inputRef}
        onChoose={() => inputRef.current?.click()}
        onFiles={e => onFilesPicked(Array.from(e.target.files || []))}
        onDropFiles={(files) => onFilesPicked(files)}
        onCancel={() => navigate('library')}
      />
    );
  }

  // ---------- phase: review ----------

  function patchGroup(key, patch) {
    setDrafts(ds => ds.map(d => (groupKey(d) === key ? { ...d, ...patch } : d)));
  }
  function patchDraft(tid, patch) {
    setDrafts(ds => ds.map(d => (d.tid === tid ? { ...d, ...patch } : d)));
  }
  function removeDraft(tid) {
    setDrafts(ds => ds.filter(d => d.tid !== tid));
  }

  if (phase === 'review') {
    return (
      <ReviewPhase
        drafts={drafts}
        onMenu={onMenu}
        onBack={() => setPhase('pick')}
        onCommit={commitToUpload}
        onGroupPatch={patchGroup}
        onTrackPatch={patchDraft}
        onRemoveTrack={removeDraft}
      />
    );
  }

  // ---------- phase: uploading ----------

  if (phase === 'uploading') {
    return (
      <UploadingPhase
        drafts={drafts}
        setDrafts={setDrafts}
        onDone={() => { refresh(); setPhase('complete'); }}
        onMenu={onMenu}
      />
    );
  }

  // ---------- phase: complete ----------

  return (
    <CompletePhase
      drafts={drafts}
      existingPlaylists={existingPlaylists || []}
      refresh={refresh}
      navigate={navigate}
      onMenu={onMenu}
      onStartOver={() => { setDrafts([]); setPhase('pick'); }}
    />
  );
}

/* ---------- Phase: pick ---------- */

function PickPhase({ onMenu, inputRef, onChoose, onFiles, onDropFiles, onCancel }) {
  // dragKind: null = no drag in progress
  //           'ok'      = supported audio file(s)
  //           'unknown' = file with empty/unrecognised MIME (browser
  //                       can't tell during dragover; we'll filter on
  //                       drop instead)
  //           'bad'     = explicitly unsupported MIME we recognise
  // dragLabel: short description shown when bad — e.g. "image/png"
  const [dragKind,  setDragKind]  = useState(null);
  const [dragLabel, setDragLabel] = useState('');

  // Drag-and-drop is window-level, not just the card — the user wants
  // to drop anywhere on the viewport while in the pick phase. Counter
  // pattern: dragenter on a child fires dragleave on the parent right
  // after, so we track depth instead of a boolean to avoid the
  // highlight flickering as the cursor moves across child elements.
  //
  // Type sniffing during dragover: browsers expose `dataTransfer.items`
  // with MIME types but NOT filenames or contents (security). So we
  // can early-warn on a clearly-wrong MIME (image, video, document)
  // but not on a wrong extension with an audio MIME, or on files with
  // empty MIME. The actual filter still runs on drop in onFilesPicked.
  useEffect(() => {
    let depth = 0;
    function classify(dt) {
      const items = dt?.items;
      if (!items || items.length === 0) return { kind: 'unknown', label: '' };
      let allOk = true;
      let firstBad = null;
      for (const it of items) {
        if (it.kind !== 'file') continue;
        const mime = (it.type || '').toLowerCase();
        // Any audio/* MIME is potentially acceptable — the transcoder
        // is the final authority on whether decodeAudioData can
        // actually handle it. Drag classification is a UX hint, not
        // an enforcement gate.
        const isOurAudio = mime.startsWith('audio/');
        if (isOurAudio)            { continue; }
        if (mime === '')           { allOk = false; continue; }   // unknown — let drop decide
        // Recognised but not ours.
        allOk = false;
        if (!firstBad) firstBad = mime;
      }
      if (firstBad) return { kind: 'bad',     label: firstBad };
      if (allOk)    return { kind: 'ok',      label: '' };
      return            { kind: 'unknown', label: '' };
    }

    function onWinDragEnter(e) {
      if (!Array.from(e.dataTransfer?.types || []).includes('Files')) return;
      e.preventDefault();
      depth += 1;
      if (depth === 1) {
        const c = classify(e.dataTransfer);
        setDragKind(c.kind);
        setDragLabel(c.label);
      }
    }
    function onWinDragOver(e) {
      if (!Array.from(e.dataTransfer?.types || []).includes('Files')) return;
      e.preventDefault();
      // Hint the cursor: copy for accepted files, "no-drop" for ones
      // we already know we'll reject.
      e.dataTransfer.dropEffect = 'copy';
    }
    function onWinDragLeave(e) {
      e.preventDefault();
      depth = Math.max(0, depth - 1);
      if (depth === 0) { setDragKind(null); setDragLabel(''); }
    }
    function onWinDrop(e) {
      e.preventDefault();
      depth = 0;
      setDragKind(null); setDragLabel('');
      const files = Array.from(e.dataTransfer?.files || []);
      if (files.length) onDropFiles(files);
    }
    window.addEventListener('dragenter', onWinDragEnter);
    window.addEventListener('dragover',  onWinDragOver);
    window.addEventListener('dragleave', onWinDragLeave);
    window.addEventListener('drop',      onWinDrop);
    return () => {
      window.removeEventListener('dragenter', onWinDragEnter);
      window.removeEventListener('dragover',  onWinDragOver);
      window.removeEventListener('dragleave', onWinDragLeave);
      window.removeEventListener('drop',      onWinDrop);
    };
  }, [onDropFiles]);

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload"
        title="Add music to this Mito"
        subtitle={ACCEPTED_HINT}
        actions={<Button size="sm" variant="ghost" onClick={onCancel}>Cancel</Button>}
      />
      {dragKind && (
        <DragOverlay kind={dragKind} label={dragLabel}/>
      )}
      <div style={{ padding: '28px 20px 80px', display: 'flex', justifyContent: 'center' }}>
        <div
          style={{
            width: '100%', maxWidth: 520,
            background: 'var(--paper-00)',
            border: '1.5px solid var(--ink-0)',
            borderRadius: 6,
            boxShadow: '4px 4px 0 var(--ink-0)',
            padding: '44px 24px', textAlign: 'center',
          }}>
          <div style={{
            display: 'inline-flex', padding: 18,
            border: '1.5px solid var(--ink-0)', borderRadius: 4,
            background: 'var(--vermilion-0)', color: 'var(--paper-00)',
            boxShadow: '3px 3px 0 var(--ink-0)',
          }}><Icon name="music" size={28}/></div>
          <h3 style={{
            margin: '20px 0 6px', fontSize: 24,
            fontFamily: 'var(--font-display)', letterSpacing: '-0.01em',
          }}>Pick songs to upload.</h3>
          <p style={{ margin: '0 0 14px', color: 'var(--fg-muted)', fontSize: 15, lineHeight: 1.55 }}>
            Drop songs here, or click below to pick them. We'll read
            the artist, album, and title from each and let you clean
            them up before they land in your library.
          </p>
          <input
            ref={inputRef}
            type="file"
            accept={ACCEPTED_MIME}
            multiple
            style={{ display: 'none' }}
            onChange={onFiles}
          />
          <Button variant="primary" size="lg" onClick={onChoose}>
            <Icon name="music" size={16}/> Choose music
          </Button>
          <p style={{
            margin: '18px 0 0',
            fontFamily: 'var(--font-mono)', fontSize: 11,
            color: 'var(--fg-subtle)',
            letterSpacing: '0.08em', textTransform: 'uppercase',
          }}>
            MP3 or M4A · up to {MAX_FILE_MB} MB each
          </p>
          <div style={{
            marginTop: 24, paddingTop: 16,
            borderTop: '1px dashed var(--border)',
            fontSize: 12, color: 'var(--fg-muted)',
            lineHeight: 1.55, textAlign: 'left',
          }}>
            <strong style={{ color: 'var(--fg)' }}>From Apple Music or iTunes?</strong>{' '}
            Apple keeps those songs tucked away inside their apps.
            Right-click the song → <em>Show in Finder</em>, then drag
            the file from there.
          </div>
        </div>
      </div>
    </div>
  );
}

function DragOverlay({ kind, label }) {
  // Colour + headline + sub by drag classification. `bad` is for MIMEs
  // we recognise as not-ours (image, video, doc, …). `unknown` covers
  // empty-MIME drags (folders, files with no extension) where we'll
  // decide on drop.
  const isBad = kind === 'bad';
  const accent  = isBad ? 'var(--danger)' : 'var(--vermilion-0)';
  const tint    = isBad ? 'rgba(220, 70, 70, 0.18)' : 'rgba(217, 119, 87, 0.18)';
  const heading = kind === 'ok'      ? 'Drop to upload'
               : kind === 'bad'     ? "We don't support that"
               :                      'Drop to upload';
  const sub = kind === 'bad'
    ? `${label} files can't go on Mito. MP3 or M4A only.`
    : (kind === 'unknown' ? "We'll check the file once you drop it." : null);

  return (
    <div style={{
      position: 'fixed', inset: 0, zIndex: 200,
      pointerEvents: 'none',
      background: tint,
      border: `4px dashed ${accent}`,
      display: 'flex', alignItems: 'center', justifyContent: 'center',
      padding: 16,
    }}>
      <div style={{
        background: 'var(--paper-00)',
        border: `1.5px solid var(--ink-0)`,
        boxShadow: `5px 5px 0 var(--ink-0)`,
        borderRadius: 6,
        padding: '20px 28px',
        textAlign: 'center',
        maxWidth: 420,
      }}>
        <div style={{
          fontFamily: 'var(--font-display)', fontSize: 22,
          letterSpacing: '-0.01em',
          color: isBad ? 'var(--danger)' : 'var(--ink-0)',
        }}>{heading}</div>
        {sub && (
          <div style={{
            marginTop: 8,
            fontSize: 13, lineHeight: 1.5,
            color: 'var(--fg-muted)',
          }}>{sub}</div>
        )}
      </div>
    </div>
  );
}

/* ---------- Phase: review ---------- */

function ReviewPhase({ drafts, onMenu, onBack, onCommit, onGroupPatch, onTrackPatch, onRemoveTrack }) {
  const groups = useMemo(() => groupByArtistAlbum(drafts), [drafts]);
  const totalMB = (drafts.reduce((s, d) => s + d.file.size, 0) / 1024 / 1024).toFixed(1);

  // Review is pure-editorial: no transcoding runs while the user is
  // here, so nothing blocks Upload. The `queued` counter just tells
  // them how many .m4a files will need converting once they commit.
  const queued = drafts.filter(d => d.transcode?.state === 'queued').length;
  const blocked = false;

  if (drafts.length === 0) {
    return (
      <div>
        <Topbar onMenu={onMenu} eyebrow="Upload" title="No files selected"/>
        <div style={{ padding: 28 }}>
          <Button onClick={onBack}>Pick files</Button>
        </div>
      </div>
    );
  }

  // Compose the subtitle: surface the number of files that will need
  // converting on the next step, so the user knows what they're
  // signing up for.
  let subtitle = `${drafts.length} song${drafts.length === 1 ? '' : 's'} · ${totalMB} MB · ${groups.length} group${groups.length === 1 ? '' : 's'}`;
  if (queued > 0) subtitle += ` · ${queued} will convert to MP3`;

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload · step 2 of 2"
        title="Check what we read"
        subtitle={subtitle}
        actions={
          <>
            <Button size="sm" variant="ghost" onClick={onBack}>Back</Button>
            <Button size="sm" variant="primary" onClick={onCommit}
              title={
                queued > 0
                  ? 'Conversion and upload run in parallel — you can leave this page open'
                  : undefined
              }
            >
              Upload to library <Icon name="arrow-right" size={14}/>
            </Button>
          </>
        }
      />
      <div style={{ padding: '24px 20px 80px', maxWidth: 960 }}>
        <div style={{ display: 'flex', flexDirection: 'column', gap: 16 }}>
          {groups.map(g => (
            <GroupCard
              // Stable key tied to the first track's tid (tids are
              // assigned at pick time and never change). Using g.key
              // — derived from artist+album — would remount the card
              // on every keystroke in the artist/album fields, which
              // tore focus out of the input you were typing into.
              key={g.tracks[0].tid}
              group={g}
              onGroupPatch={(patch) => onGroupPatch(g.key, patch)}
              onTrackPatch={onTrackPatch}
              onRemoveTrack={onRemoveTrack}
            />
          ))}
        </div>
        <div style={{
          marginTop: 18, padding: '10px 14px',
          fontSize: 13, color: 'var(--fg-muted)', fontStyle: 'italic',
          borderLeft: '3px solid var(--vermilion-0)', background: 'var(--paper-1)',
        }}>
          Edits at the top of a group apply to every song in that group —
          great for fixing one typo across an album. Edits on a single row
          only change that song. Songs land in your track library; you can
          add them to any playlist afterwards.
        </div>
      </div>
    </div>
  );
}

function GroupCard({ group, onGroupPatch, onTrackPatch, onRemoveTrack }) {
  const { tracks, unknown } = group;
  return (
    <div style={{
      border: '1.5px solid var(--ink-0)', borderRadius: 4,
      overflow: 'hidden', background: 'var(--paper-00)',
    }}>
      <div style={{ padding: '14px 16px', background: 'var(--paper-1)', borderBottom: '1px solid var(--border)' }}>
        <div style={{
          display: 'flex', alignItems: 'center', justifyContent: 'space-between',
          gap: 10, marginBottom: 12,
        }}>
          <span className="label">
            {unknown ? 'No info found · ' : ''}{tracks.length} song{tracks.length === 1 ? '' : 's'}
          </span>
          {!unknown && group.album && (
            <span style={{
              fontFamily: 'var(--font-mono)', fontSize: 11,
              color: 'var(--fg-subtle)',
              letterSpacing: '0.06em', textTransform: 'uppercase',
            }}>Bulk edit</span>
          )}
        </div>
        <div className="upload-group-fields" style={{
          display: 'grid', gridTemplateColumns: '1fr 1fr auto', gap: 10,
        }}>
          <TagField label="Artist" value={group.artist || ''} placeholder={unknown ? 'Unknown' : 'Mixed'} onChange={(v) => onGroupPatch({ artist: v || null })}/>
          <TagField label="Album"  value={group.album || ''}  placeholder={unknown ? 'Unknown' : 'Mixed'} onChange={(v) => onGroupPatch({ album:  v || null })}/>
          <TagField label="Year"   value={group.year  || ''}  narrow placeholder={unknown ? '—' : ''}   onChange={(v) => onGroupPatch({ year:   parseIntOrNull(v) })}/>
        </div>
      </div>
      <div>
        {tracks.map((t, i) => (
          <TrackRow
            key={t.tid}
            track={t}
            isLast={i === tracks.length - 1}
            onTrackPatch={onTrackPatch}
            onRemoveTrack={onRemoveTrack}
          />
        ))}
      </div>
    </div>
  );
}

function TrackRow({ track: t, isLast, onTrackPatch, onRemoveTrack }) {
  // Review phase is pure-editorial — no transcoding runs while we're
  // here, so the row is always editable. A small "Will convert"
  // badge appears for .m4a files (transcode.state === 'queued') as
  // a heads-up; the actual conversion happens in the next phase.
  const queued = t.transcode?.state === 'queued';

  return (
    <div style={{
      display: 'grid', gridTemplateColumns: '38px 1fr 72px 28px',
      alignItems: 'center', gap: 10,
      padding: '10px 16px',
      borderBottom: isLast ? 'none' : '1px solid var(--border)',
    }}>
      <input
        value={t.track_number ?? ''}
        onChange={e => onTrackPatch(t.tid, { track_number: parseIntOrNull(e.target.value) })}
        placeholder="#"
        style={trackInputStyle({ textAlign: 'center' })}
      />

      <div style={{ display: 'flex', alignItems: 'center', gap: 8, minWidth: 0 }}>
        <input
          value={t.title ?? ''}
          onChange={e => onTrackPatch(t.tid, { title: e.target.value })}
          placeholder={t.file.name}
          style={trackInputStyle({ fontWeight: 500 })}
        />
        {queued && (
          <span title="This non-MP3 file will be converted to MP3 on upload." style={{
            flexShrink: 0,
            fontFamily: 'var(--font-mono)', fontSize: 10,
            letterSpacing: '0.08em', textTransform: 'uppercase',
            color: 'var(--mustard-1)',
            border: '1px solid var(--mustard-0)',
            padding: '2px 6px', borderRadius: 2,
            background: 'rgba(217, 175, 87, 0.10)',
          }}>Will convert</span>
        )}
      </div>

      <span style={{
        fontFamily: 'var(--font-mono)', fontSize: 12,
        color: 'var(--fg-muted)', textAlign: 'right',
      }}>{humanSize(t.file.size)}</span>

      <button onClick={() => onRemoveTrack(t.tid)} title="Remove" style={{
        border: 'none', background: 'transparent',
        color: 'var(--fg-subtle)', cursor: 'pointer',
        display: 'flex', alignItems: 'center', justifyContent: 'center',
        padding: 4,
      }}><Icon name="x" size={14}/></button>
    </div>
  );
}

/* ---------- Phase: uploading ---------- */

function UploadingPhase({ drafts, setDrafts, onDone, onMenu }) {
  const [failures, setFailures] = useState(0);
  const [metadataFails, setMetadataFails] = useState(0);
  const pumpStartedRef = useRef(false);

  // Live mirror of drafts so the pump loop can read fresh state
  // without going through React's render cycle. The background
  // transcoder (in the parent) keeps mutating drafts during this
  // phase — its setDrafts calls and ours are both functional
  // updaters, so they compose safely.
  const draftsRef = useRef(drafts);
  useEffect(() => { draftsRef.current = drafts; }, [drafts]);

  useEffect(() => {
    if (pumpStartedRef.current) return;
    pumpStartedRef.current = true;
    runUploadPump();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  // Fallback: PATCH /api/tracks/:id with retry+backoff. With atomic
  // upload (metadata in X-* headers on the POST itself) this only
  // fires when the server's response comes back with one of the
  // metadata fields still empty — meaning the soft-fail branch in
  // handle_post_track logged a warning but committed the file. Three
  // attempts with backoff catches the same transient heap-pressure
  // case the atomic path was added to eliminate.
  async function patchTrackWithRetry(id, patch) {
    const maxAttempts = 3;
    let lastErr = null;
    for (let attempt = 1; attempt <= maxAttempts; attempt++) {
      try {
        await api.patchTrack(id, patch);
        return { ok: true };
      } catch (e) {
        lastErr = e;
        if (attempt < maxAttempts) {
          await new Promise(r => setTimeout(r, 300 * attempt + 200));
        }
      }
    }
    console.warn('metadata patch failed after retries for', id, lastErr);
    return { ok: false, err: lastErr };
  }

  // Did the server keep all the metadata fields we sent? Compares the
  // POST response's track snapshot against what we tried to send. A
  // mismatch means the atomic apply soft-failed server-side; the SPA
  // catches it and retries via PATCH so the user doesn't have to fix
  // tags manually in the Tracks tab.
  function metadataSurvived(sent, returned) {
    if (sent.title  && !returned.title)  return false;
    if (sent.artist && !returned.artist) return false;
    if (sent.album  && !returned.album)  return false;
    if (sent.track_number && !returned.track_number) return false;
    if (sent.year   && !returned.year)   return false;
    return true;
  }

  // The upload pump: walks the live drafts state, uploading any file
  // that's ready (transcode === null, status === 'pending') in turn.
  // If nothing's ready but the parent's transcoder is still working on
  // one, sleep briefly and re-check. This gives us conversion-and-
  // upload-in-parallel for free: as soon as an .m4a finishes encoding
  // in the parent, the pump finds it on the next iteration and uploads
  // it. .mp3 inputs (no transcode needed) flow through immediately.
  //
  // Polling cadence: 120 ms is fast enough that the gap between a
  // transcode finishing and its upload starting is imperceptible, and
  // slow enough that an idle pump (everything in flight) costs
  // basically nothing.
  async function runUploadPump() {
    let fails = 0;
    let patchFails = 0;

    while (true) {
      const ds = draftsRef.current;

      // Pick the next ready, not-yet-started draft. find() preserves
      // draft order for ties — mp3 inputs went into the array before
      // the pump started, so they'll surface in their original order.
      // m4a inputs become ready in original order too (transcoder runs
      // them in series).
      const next = ds.find(d => d.status === 'pending' && d.transcode == null);

      if (!next) {
        // No ready work. If anything's queued for conversion or
        // currently converting, wait it out. ('queued' covers the
        // micro-window between commitToUpload kicking off the
        // transcoder and the transcoder marking the first file as
        // 'busy'; without it the pump would exit prematurely on a
        // pure-m4a batch.)
        const stillConverting = ds.some(
          d => d.status === 'pending' &&
               (d.transcode?.state === 'busy' || d.transcode?.state === 'queued')
        );
        if (stillConverting) {
          await new Promise(r => setTimeout(r, 120));
          continue;
        }
        // Anything stuck in "pending" with a failed transcode? Mark
        // those as upload-failures so the totals + per-row badges
        // match reality, then we're done.
        const orphans = ds.filter(
          d => d.status === 'pending' && d.transcode?.state === 'failed'
        );
        if (orphans.length) {
          fails += orphans.length;
          setDrafts(prev => prev.map(d =>
            (d.status === 'pending' && d.transcode?.state === 'failed')
              ? { ...d, status: 'failed', error: d.transcode.error || 'Conversion failed' }
              : d
          ));
        }
        break;
      }

      const tid = next.tid;
      const draft = next;

      // Mark this file as uploading. Pure state update — no side
      // effects in the updater.
      setDrafts(ds => ds.map(d => d.tid === tid
        ? { ...d, status: 'uploading', progress: 0 }
        : d));

      // Build the metadata payload once. Title always present (the
      // pick phase already filled in a filename-stem fallback). The
      // rest only if the user set them. We send the SAME object as
      // X-* headers AND, on fallback, as a PATCH body.
      const md = { title: draft.title || draft.file.name.replace(/\.[^.]+$/, '') };
      if (draft.artist)       md.artist       = draft.artist;
      if (draft.album)        md.album        = draft.album;
      if (draft.track_number) md.track_number = draft.track_number;
      if (draft.year)         md.year         = draft.year;

      try {
        const created = await api.uploadTrackWithProgress(
          draft.file.name,
          draft.file,
          (frac) => setDrafts(ds => ds.map(d => d.tid === tid ? { ...d, progress: frac } : d)),
          md,
        );

        // Atomic path: the server already applied the X-* metadata
        // before returning. If anything didn't survive (soft-fail),
        // fall back to a PATCH with retry. In the common happy path
        // this is dead code — but the safety net keeps tracks from
        // landing untitled when the server is under heap pressure.
        let patchOk = true;
        if (!metadataSurvived(md, created)) {
          const result = await patchTrackWithRetry(created.id, md);
          patchOk = result.ok;
          if (!patchOk) patchFails++;
        }

        setDrafts(ds => ds.map(d => d.tid === tid
          ? {
              ...d,
              status: 'done',
              id: created.id,
              progress: 1,
              patch_failed: !patchOk,
            }
          : d));
      } catch (e) {
        console.error('upload failed', draft.file.name, e);
        const msg = e instanceof ApiError ? (e.body?.error || `HTTP ${e.status}`) : 'upload error';
        setDrafts(ds => ds.map(d => d.tid === tid
          ? { ...d, status: 'failed', error: msg }
          : d));
        fails++;
      }
    }

    setFailures(fails);
    setMetadataFails(patchFails);
    // Small delay so the user sees the final row flip to "done" before
    // we advance to the complete screen.
    setTimeout(onDone, 400);
  }

  const done    = drafts.filter(d => d.status === 'done').length;
  const total   = drafts.length;
  const running = drafts.some(d => d.status === 'uploading');
  // "Converting" in the subtitle means either currently encoding or
  // waiting in the encoder queue — from the user's perspective both
  // are "things still happening before this can upload".
  const converting = drafts.filter(d =>
    d.status === 'pending' &&
    (d.transcode?.state === 'busy' || d.transcode?.state === 'queued')
  ).length;

  // Global ETA. We only start measuring once every file is converted
  // and final-sized — before that, the m4a → mp3 stage hasn't told us
  // what the upload payload actually is. Anchor on the first render
  // where conversions are settled, then rate = (bytes uploaded since
  // anchor) / (time since anchor). Stable enough on a 1-up serial
  // pump that we don't need exponential smoothing.
  const etaAnchorRef = useRef(null);
  const etaText = computeEta(drafts, converting, etaAnchorRef);

  // Subtitle priority: failures > metadata issues > "still converting"
  // > ETA > generic hold-on. ETA only shows once conversion is done
  // because that's when we know the actual upload payload sizes (m4a
  // → mp3 changes byte counts).
  let subtitle;
  if (failures) {
    subtitle = `${failures} file${failures === 1 ? '' : 's'} failed`;
  } else if (metadataFails) {
    subtitle = `${metadataFails} track${metadataFails === 1 ? '' : 's'} uploaded but metadata didn't save — see below`;
  } else if (converting) {
    subtitle = `${converting} still converting in the background — uploads queue as they finish.`;
  } else if (etaText) {
    subtitle = `About ${etaText} left.`;
  } else {
    subtitle = 'Hold on, this takes a moment.';
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow={running ? 'Upload · in progress' : 'Upload · finishing'}
        title={`Uploading ${done}/${total}`}
        subtitle={subtitle}
      />
      <div style={{ padding: '24px 20px 80px', maxWidth: 720 }}>
        <div className="card" style={{ padding: 0, overflow: 'hidden' }}>
          {drafts.map((d, i) => {
            const pct = Math.round((d.progress || 0) * 100);
            // Pending rows have three sub-states once conversion runs
            // in parallel with upload:
            //   - queued: waiting for the encoder to reach it
            //   - busy:   actively being converted (mustard bar)
            //   - failed: encoder rejected (red text)
            // Plus the regular "ready, waiting for upload turn" (no
            // transcode field). The encoder runs files in tid order,
            // so a high-numbered .m4a will sit in 'queued' for a
            // while if the batch is big.
            const waitingConvert = d.status === 'pending' && d.transcode?.state === 'queued';
            const converting = d.status === 'pending' && d.transcode?.state === 'busy';
            const convertFailed = d.status === 'pending' && d.transcode?.state === 'failed';
            const convertPct = Math.round((d.transcode?.frac || 0) * 100);
            return (
              <div key={d.tid} style={{
                padding: '12px 16px',
                borderBottom: i === drafts.length - 1 ? 'none' : '1px solid var(--border)',
                display: 'grid', gridTemplateColumns: '22px 1fr auto',
                alignItems: 'center', gap: 12,
              }}>
                <Icon
                  name={d.status === 'done' ? 'check' : d.status === 'failed' || convertFailed ? 'alert-circle' : 'music'}
                  size={16}
                  style={(d.status === 'failed' || convertFailed) ? { color: 'var(--danger)' } : undefined}
                />
                <div style={{ minWidth: 0 }}>
                  <div style={{
                    fontSize: 14, fontWeight: 500,
                    color: d.status === 'pending' ? 'var(--fg-muted)' : 'var(--fg)',
                    overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
                  }}>{d.title || d.file.name}</div>
                  <div style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)', marginTop: 2 }}>
                    {d.artist || 'Unknown'} · {humanSize(d.file.size)}
                    {d.error && <span style={{ color: 'var(--danger)', marginLeft: 8 }}>· {d.error}</span>}
                    {d.patch_failed && <span style={{ color: 'var(--mustard-1)', marginLeft: 8 }}>· metadata didn't save</span>}
                    {convertFailed && <span style={{ color: 'var(--danger)', marginLeft: 8 }}>· conversion failed</span>}
                  </div>
                  {d.status === 'uploading' && (
                    <div style={{
                      marginTop: 6, height: 4, background: 'var(--paper-1)',
                      border: '1px solid var(--border)', borderRadius: 2, overflow: 'hidden',
                    }}>
                      <div style={{ width: pct + '%', height: '100%', background: 'var(--vermilion-0)', transition: 'width 120ms linear' }}/>
                    </div>
                  )}
                  {converting && (
                    <div style={{
                      marginTop: 6, height: 4, background: 'var(--paper-1)',
                      border: '1px solid var(--border)', borderRadius: 2, overflow: 'hidden',
                    }}>
                      <div style={{ width: convertPct + '%', height: '100%', background: 'var(--mustard-0)', transition: 'width 120ms linear' }}/>
                    </div>
                  )}
                </div>
                {d.status === 'done'      && !d.patch_failed && <Badge variant="success" dot>Done</Badge>}
                {d.status === 'done'      &&  d.patch_failed && <Badge variant="warn"    dot>No tags</Badge>}
                {d.status === 'uploading' && <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--vermilion-1)' }}>{pct}%</span>}
                {converting               && <span style={{ fontFamily: 'var(--font-mono)', fontSize: 12, color: 'var(--mustard-1)' }}>{convertPct}% conv</span>}
                {waitingConvert           && <Badge>Will convert</Badge>}
                {convertFailed            && <Badge variant="warn" dot>Convert failed</Badge>}
                {d.status === 'pending' && !d.transcode && <Badge>Queued</Badge>}
                {d.status === 'failed'    && <Badge variant="warn" dot>Failed</Badge>}
              </div>
            );
          })}
        </div>
      </div>
    </div>
  );
}

/* ---------- Phase: complete ---------- */

function CompletePhase({ drafts, existingPlaylists, refresh, navigate, onMenu, onStartOver }) {
  const uploaded   = drafts.filter(d => d.status === 'done');
  const newIds     = uploaded.map(d => d.id);
  // Tracks whose file uploaded but whose metadata PATCH failed all
  // retries. They're playable but show as "Untitled / Unknown" until
  // fixed in the Tracks tab.
  const patchFailed = drafts.filter(d => d.status === 'done' && d.patch_failed);
  const [mode, setMode]     = useState('choose');    // choose | new | existing
  const [name, setName]     = useState(() => suggestName(uploaded));
  const [pickedPid, setPickedPid] = useState(null);

  async function createPlaylistFromUpload() {
    const trimmed = name.trim();
    if (!trimmed) return;
    try {
      const pl = await api.createPlaylist({ name: trimmed });
      if (newIds.length) await api.setPlaylistTracks(pl.id, newIds);
      await refresh();
      navigate(`library/playlist/${pl.id}`);
    } catch (e) {
      console.error(e);
      alert(`Could not create playlist: ${e.message || e}`);
    }
  }

  async function addToExistingPlaylist() {
    if (!pickedPid || newIds.length === 0) return;
    try {
      const pl = await api.getPlaylist(pickedPid);
      const existing = new Set(pl.tracks);
      const next = [...pl.tracks];
      for (const id of newIds) if (!existing.has(id)) next.push(id);
      await api.setPlaylistTracks(pickedPid, next);
      await refresh();
      navigate(`library/playlist/${pickedPid}`);
    } catch (e) {
      console.error(e);
      alert(`Could not add tracks: ${e.message || e}`);
    }
  }

  return (
    <div>
      <Topbar
        onMenu={onMenu}
        eyebrow="Upload · complete"
        title={`${uploaded.length} track${uploaded.length === 1 ? '' : 's'} added to your library`}
        subtitle={uploaded.length === drafts.length ? "They're available to any playlist now." : `${drafts.length - uploaded.length} file${drafts.length - uploaded.length === 1 ? '' : 's'} failed — check the list above.`}
        actions={
          <>
            <Button size="sm" variant="ghost" onClick={onStartOver}>Upload more</Button>
            <Button size="sm" variant="ghost" onClick={() => navigate('library')}>Go to library</Button>
          </>
        }
      />
      <div style={{ padding: '28px 20px 80px', display: 'flex', justifyContent: 'center' }}>
        <div style={{ width: '100%', maxWidth: 560 }}>
          {patchFailed.length > 0 && (
            <div style={{
              marginBottom: 18,
              padding: '14px 16px',
              background: 'rgba(217, 175, 87, 0.12)',
              border: '1.5px solid var(--mustard-0)',
              borderRadius: 4,
              fontSize: 14, lineHeight: 1.55, color: 'var(--fg)',
            }}>
              <strong>Heads up:</strong> {patchFailed.length} track{patchFailed.length === 1 ? "'s" : "s'"} title /
              artist / album didn't save (the server was busy). The files
              uploaded fine — just the names need a second try. Open
              the <strong>Tracks tab</strong> in the Library and tap the
              pencil icon on each row to set them.
              <div style={{ marginTop: 10 }}>
                <Button size="sm" variant="ghost" onClick={() => navigate('library')}>
                  Open Library <Icon name="arrow-right" size={14}/>
                </Button>
              </div>
            </div>
          )}
          {mode === 'choose' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: '26px 24px',
            }}>
              <div style={{ display: 'flex', alignItems: 'center', gap: 12, marginBottom: 14 }}>
                <div style={{
                  width: 36, height: 36, borderRadius: 4,
                  background: 'var(--sage-0)', color: 'var(--paper-00)',
                  border: '1.5px solid var(--ink-0)',
                  display: 'flex', alignItems: 'center', justifyContent: 'center',
                  boxShadow: '2px 2px 0 var(--ink-0)', flexShrink: 0,
                }}>
                  <Icon name="check" size={18}/>
                </div>
                <div style={{ minWidth: 0 }}>
                  <div style={{ fontSize: 18, fontWeight: 600, fontFamily: 'var(--font-display)', letterSpacing: '-0.005em' }}>
                    Songs landed on the Mito.
                  </div>
                  <div style={{ fontSize: 13, color: 'var(--fg-muted)', marginTop: 2 }}>
                    Want to group them into a playlist now?
                  </div>
                </div>
              </div>

              <div style={{ display: 'grid', gap: 10, marginTop: 14 }}>
                <ActionRow
                  title={`Create a new playlist from these ${newIds.length}`}
                  sub="Pair it with a card later."
                  icon="plus"
                  accent="var(--vermilion-0)"
                  onClick={() => setMode('new')}
                  disabled={newIds.length === 0}
                />
                <ActionRow
                  title="Add them to an existing playlist"
                  sub={`You have ${existingPlaylists.length} playlist${existingPlaylists.length === 1 ? '' : 's'}.`}
                  icon="music"
                  accent="var(--mustard-0)"
                  onClick={() => setMode('existing')}
                  disabled={existingPlaylists.length === 0 || newIds.length === 0}
                />
                <ActionRow
                  title="Just leave them in the library"
                  sub="Add to a playlist later from the Tracks tab."
                  icon="check"
                  onClick={() => navigate('library')}
                />
              </div>
            </div>
          )}

          {mode === 'new' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: 24,
            }}>
              <Eyebrow>New playlist</Eyebrow>
              <h3 style={{ margin: '6px 0 16px', fontFamily: 'var(--font-display)', fontSize: 22, letterSpacing: '-0.01em' }}>
                Name your playlist
              </h3>
              <input
                autoFocus
                value={name}
                onChange={e => setName(e.target.value)}
                onKeyDown={e => { if (e.key === 'Enter') createPlaylistFromUpload(); }}
                className="input"
                placeholder="e.g. Sunday Morning"
              />
              <p style={{ fontSize: 13, color: 'var(--fg-muted)', margin: '12px 0 20px' }}>
                {newIds.length} track{newIds.length === 1 ? '' : 's'} will be added to this playlist in upload order.
              </p>
              <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
                <Button size="sm" variant="ghost" onClick={() => setMode('choose')}>Back</Button>
                <Button size="sm" variant="primary"
                  onClick={createPlaylistFromUpload}
                  {...(name.trim() === '' ? { style: { opacity: 0.5, pointerEvents: 'none' } } : {})}
                >Create playlist</Button>
              </div>
            </div>
          )}

          {mode === 'existing' && (
            <div style={{
              background: 'var(--paper-00)', border: '1.5px solid var(--ink-0)',
              borderRadius: 6, boxShadow: '4px 4px 0 var(--ink-0)',
              padding: 0, overflow: 'hidden',
            }}>
              <div style={{ padding: '20px 24px 12px', borderBottom: '1px solid var(--border)' }}>
                <Eyebrow>Pick a playlist</Eyebrow>
                <h3 style={{ margin: '6px 0 0', fontFamily: 'var(--font-display)', fontSize: 22, letterSpacing: '-0.01em' }}>
                  Add these {newIds.length} track{newIds.length === 1 ? '' : 's'} to…
                </h3>
              </div>
              <div style={{ maxHeight: 320, overflowY: 'auto' }}>
                {existingPlaylists.map(p => (
                  <label key={p.id} style={{
                    display: 'flex', alignItems: 'center', gap: 12,
                    padding: '10px 24px', cursor: 'pointer',
                    borderBottom: '1px solid var(--border)',
                    background: pickedPid === p.id ? 'rgba(217, 119, 87, 0.08)' : 'transparent',
                  }}>
                    <input
                      type="radio"
                      name="pl"
                      checked={pickedPid === p.id}
                      onChange={() => setPickedPid(p.id)}
                      style={{ accentColor: 'var(--vermilion-0)' }}
                    />
                    <span style={{
                      width: 18, height: 18, borderRadius: 2,
                      background: playlistUsesPaper(p) ? 'var(--paper-1)' : playlistColor(p),
                      border: '1px solid var(--ink-0)', flexShrink: 0,
                    }}/>
                    <span style={{ flex: 1, minWidth: 0 }}>
                      <span style={{
                        fontSize: 14, fontWeight: 500, display: 'block',
                        overflow: 'hidden', textOverflow: 'ellipsis', whiteSpace: 'nowrap',
                      }}>{p.name}</span>
                      <span style={{ fontFamily: 'var(--font-mono)', fontSize: 11, color: 'var(--fg-subtle)' }}>
                        {p.track_count ?? 0} track{p.track_count === 1 ? '' : 's'}
                      </span>
                    </span>
                  </label>
                ))}
              </div>
              <div style={{ padding: '14px 24px', display: 'flex', gap: 8, justifyContent: 'space-between', background: 'var(--paper-1)' }}>
                <Button size="sm" variant="ghost" onClick={() => setMode('choose')}>Back</Button>
                <Button size="sm" variant="primary"
                  onClick={addToExistingPlaylist}
                  {...(pickedPid ? {} : { style: { opacity: 0.5, pointerEvents: 'none' } })}
                >Add to playlist</Button>
              </div>
            </div>
          )}
        </div>
      </div>
    </div>
  );
}

/* ---------- helpers ---------- */

function TagField({ label, value, onChange, placeholder, narrow }) {
  return (
    <label style={{ display: 'block' }}>
      <span style={{
        display: 'block',
        fontFamily: 'var(--font-mono)', fontSize: 10,
        letterSpacing: '0.1em', textTransform: 'uppercase',
        color: 'var(--fg-subtle)', marginBottom: 3,
      }}>{label}</span>
      <input
        value={value}
        onChange={e => onChange(e.target.value)}
        placeholder={placeholder}
        style={{
          width: narrow ? 80 : '100%',
          padding: '7px 10px', border: '1px solid var(--ink-0)',
          background: 'var(--paper-00)', borderRadius: 3,
          fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
          boxSizing: 'border-box',
        }}
      />
    </label>
  );
}

function trackInputStyle(extra) {
  return {
    border: '1px solid transparent', background: 'transparent',
    padding: '4px 6px', borderRadius: 2,
    fontFamily: 'var(--font-body)', fontSize: 14, color: 'var(--fg)',
    width: '100%', minWidth: 0, boxSizing: 'border-box', ...extra,
  };
}

function ActionRow({ title, sub, icon, accent, onClick, disabled }) {
  return (
    <button onClick={disabled ? undefined : onClick} style={{
      display: 'flex', alignItems: 'center', gap: 14,
      padding: '14px 16px', textAlign: 'left', width: '100%',
      border: '1px solid var(--border)', background: 'var(--paper-00)',
      borderRadius: 4, cursor: disabled ? 'not-allowed' : 'pointer',
      opacity: disabled ? 0.5 : 1,
    }}>
      <span style={{
        width: 34, height: 34, borderRadius: 3,
        background: accent || 'var(--paper-1)',
        color: accent ? 'var(--paper-00)' : 'var(--fg)',
        border: '1px solid var(--ink-0)',
        display: 'flex', alignItems: 'center', justifyContent: 'center', flexShrink: 0,
      }}>
        <Icon name={icon} size={16}/>
      </span>
      <span style={{ flex: 1, minWidth: 0 }}>
        <span style={{ display: 'block', fontSize: 15, fontWeight: 500 }}>{title}</span>
        <span style={{ display: 'block', fontSize: 12, color: 'var(--fg-muted)', marginTop: 2 }}>{sub}</span>
      </span>
      <Icon name="arrow-right" size={16}/>
    </button>
  );
}

function suggestName(tracks) {
  const albums = new Set(tracks.map(t => t.album).filter(Boolean));
  if (albums.size === 1) return [...albums][0];
  const artists = new Set(tracks.map(t => t.artist).filter(Boolean));
  if (artists.size === 1) return `${[...artists][0]} — mix`;
  return '';
}

function groupKey(t) {
  return (t.artist || '').trim().toLowerCase() + '\u0000' + (t.album || '').trim().toLowerCase();
}
function groupByArtistAlbum(tracks) {
  const map = new Map();
  for (const t of tracks) {
    const k = groupKey(t);
    if (!map.has(k)) map.set(k, { key: k, tracks: [] });
    map.get(k).tracks.push(t);
  }
  return [...map.values()].map(g => {
    const first = g.tracks[0];
    const sameArtist = g.tracks.every(t => t.artist === first.artist);
    const sameAlbum  = g.tracks.every(t => t.album  === first.album);
    const sameYear   = g.tracks.every(t => t.year   === first.year);
    return {
      ...g,
      artist:  sameArtist ? (first.artist ?? null) : null,
      album:   sameAlbum  ? (first.album  ?? null) : null,
      year:    sameYear   ? (first.year   ?? null) : null,
      unknown: !first.artist && !first.album,
    };
  });
}

function parseIntOrNull(s) {
  const n = parseInt(String(s).trim(), 10);
  return Number.isFinite(n) && n > 0 ? n : null;
}

function humanSize(bytes) {
  if (bytes < 1024) return `${bytes} B`;
  const mb = bytes / 1024 / 1024;
  if (mb < 10)   return `${mb.toFixed(1)} MB`;
  return `${Math.round(mb)} MB`;
}

// Estimate remaining upload time as a human string ("2m 30s", "45s",
// etc.) or null when no estimate is available yet. Uses an exponentially
// weighted moving average over half-second sample windows — stable on
// the 1-up serial pump, but adapts within ~3 s if Wi-Fi throughput
// changes mid-batch (kid wandering with the device, etc.).
//
// State carried across renders (in `ref.current`):
//   { lastTs, lastBytes, rate }
//   - lastTs / lastBytes: edge of the most recent sample window
//   - rate: EWMA bytes/sec, null until the first meaningful sample
//
// EWMA constants:
//   - SAMPLE_MIN_MS  = 500   minimum window between samples (rate-limits
//                            update noise from 30+ progress events/sec)
//   - SAMPLE_MIN_B   = 16K   minimum bytes per window — skip the window
//                            if too small, so we don't pollute the EWMA
//                            with tiny "just-a-PATCH" intervals
//   - ALPHA          = 0.02  new-sample weight. Effective window is
//                            ~1/ALPHA samples = ~50 × 500 ms = ~25 s
//                            of look-back. Earlier 0.20 (~3 s) felt
//                            jittery during real uploads where each
//                            file is ~5-15 s and Wi-Fi throughput
//                            varies meaningfully between chunks; 25 s
//                            averages across multiple files so the
//                            quoted ETA is stable enough to act on.
const ETA_SAMPLE_MIN_MS = 500;
const ETA_SAMPLE_MIN_B  = 16 * 1024;
const ETA_ALPHA         = 0.02;

function computeEta(drafts, converting, ref) {
  if (converting > 0) return null;   // wait for sizes to settle

  let totalBytes = 0;
  let doneBytes  = 0;
  for (const d of drafts) {
    if (d.transcode?.state === 'failed' || d.status === 'failed') continue;
    totalBytes += d.file.size;
    if      (d.status === 'done')      doneBytes += d.file.size;
    else if (d.status === 'uploading') doneBytes += d.file.size * (d.progress || 0);
  }
  if (totalBytes === 0 || doneBytes >= totalBytes) return null;

  const now = Date.now();
  if (!ref.current) {
    // First post-conversion call — anchor here; need at least one sample
    // window to elapse before we can quote a rate.
    ref.current = { lastTs: now, lastBytes: doneBytes, rate: null };
    return null;
  }

  // Take a new sample if enough time + bytes have passed since the last
  // one. If not, fall through and reuse the existing EWMA rate.
  const dtMs   = now - ref.current.lastTs;
  const dBytes = doneBytes - ref.current.lastBytes;
  if (dtMs >= ETA_SAMPLE_MIN_MS && dBytes >= ETA_SAMPLE_MIN_B) {
    const sample = dBytes / (dtMs / 1000);
    ref.current.rate = ref.current.rate == null
      ? sample
      : ETA_ALPHA * sample + (1 - ETA_ALPHA) * ref.current.rate;
    ref.current.lastTs    = now;
    ref.current.lastBytes = doneBytes;
  }

  const rate = ref.current.rate;
  if (rate == null || rate <= 0) return null;
  const seconds = Math.ceil((totalBytes - doneBytes) / rate);
  return formatEta(seconds);
}

function formatEta(sec) {
  if (sec < 5)   return 'a few seconds';
  if (sec < 60)  return `${sec}s`;
  const m = Math.floor(sec / 60);
  const s = sec % 60;
  if (m < 60) return s > 0 ? `${m}m ${s}s` : `${m}m`;
  const h = Math.floor(m / 60);
  return `${h}h ${m % 60}m`;
}
