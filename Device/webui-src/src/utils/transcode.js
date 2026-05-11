// transcode.js — client-side AAC (M4A) → MP3 transcoding so the
// firmware can stay MP3-only.
//
// Pipeline:
//   1. file.arrayBuffer()           → raw bytes
//   2. AudioContext.decodeAudioData → Float32 PCM (browser-native AAC
//                                     decode; works on Chrome/Safari/
//                                     Firefox without any dependency)
//   3. Float32 → Int16 per channel  → lamejs input format
//   4. lamejs Mp3Encoder            → MP3 frames, encoded in chunks
//                                     with control yielded between
//                                     chunks so the UI stays
//                                     responsive
//   5. Concatenate frames           → Blob → File with .mp3 extension
//
// Why this stack:
//   - decodeAudioData is free, works in every modern browser, and
//     handles AAC LC/HE-AAC, MP3, WAV, OGG, FLAC. We avoid shipping
//     a JS-side AAC decoder.
//   - lamejs is ~140 KB minified, encodes MP3 in pure JS, is what
//     every "convert to MP3 in the browser" tutorial uses for a
//     reason — it's the only thing that works with reasonable speed
//     and quality.
//   - ffmpeg.wasm would be ~25 MB and overkill for a one-codec job.
//
// Quality choice: 192 kbps CBR. iTunes Plus AAC is encoded at 256
// kbps; transcoding to 192 MP3 is roughly transparent for the kids-
// speaker use case while keeping file sizes reasonable.

import lamejs from '@breezystack/lamejs';

const TARGET_KBPS    = 192;
const SAMPLES_PER_MP3_FRAME = 1152;

// Single shared AudioContext so we don't keep creating WebAudio graph
// nodes (each costs memory + native handles). Lazy-init because some
// browsers refuse to construct one before a user gesture.
let s_ctx = null;
function audioContext() {
  if (!s_ctx) s_ctx = new (window.AudioContext || window.webkitAudioContext)();
  return s_ctx;
}

// Float32 in [-1, 1] → Int16 with rounding-to-nearest. Clamp on
// overflow (browsers may decode slightly hot signals).
function f32ToI16(f32) {
  const out = new Int16Array(f32.length);
  for (let i = 0; i < f32.length; i++) {
    let s = f32[i];
    if (s > 1)  s = 1;
    if (s < -1) s = -1;
    out[i] = s < 0 ? Math.round(s * 0x8000) : Math.round(s * 0x7FFF);
  }
  return out;
}

// Yield to the event loop so the UI can repaint between heavy chunks.
// Encoding ~3 minutes of 44.1 kHz stereo synchronously locks the main
// thread for ~5 seconds otherwise — too long.
const yieldToUi = () => new Promise(r => setTimeout(r, 0));

/**
 * Transcode a non-MP3 audio file to MP3.
 *
 * @param {File} file       Source file.
 * @param {(progress: {phase: 'decode'|'encode', frac: number}) => void} [onProgress]
 *                          Called periodically with phase + 0..1 fraction.
 * @returns {Promise<File>} New File with the same basename and a .mp3
 *                          extension. If the input is already .mp3,
 *                          returns it unchanged.
 */
export async function transcodeToMp3(file, onProgress) {
  const lower = file.name.toLowerCase();
  if (lower.endsWith('.mp3')) return file;

  // ---- decode ----
  if (onProgress) onProgress({ phase: 'decode', frac: 0 });
  const arrayBuf = await file.arrayBuffer();
  // decodeAudioData returns AudioBuffer with sample-rate-aligned
  // Float32 channels. It's all-or-nothing — no streaming. For 4 min
  // stereo at 44.1 kHz that's ~84 MB of Float32, manageable on
  // desktop, may be tight on phones.
  const audioBuf = await audioContext().decodeAudioData(arrayBuf);
  if (onProgress) onProgress({ phase: 'decode', frac: 1 });

  const sampleRate = audioBuf.sampleRate;
  const channels   = Math.min(2, audioBuf.numberOfChannels);  // mono / stereo

  const left  = f32ToI16(audioBuf.getChannelData(0));
  const right = channels === 2 ? f32ToI16(audioBuf.getChannelData(1)) : null;

  // ---- encode ----
  // lamejs takes Int16 frame-sized arrays. encodeBuffer returns the
  // MP3 bytes for whatever frames it decided to flush; flush() at the
  // end emits any remaining buffered samples.
  const encoder = new lamejs.Mp3Encoder(channels, sampleRate, TARGET_KBPS);
  const chunks  = [];
  const total   = left.length;
  let yielded   = 0;

  for (let i = 0; i < total; i += SAMPLES_PER_MP3_FRAME) {
    const end   = Math.min(i + SAMPLES_PER_MP3_FRAME, total);
    const chunkL = left.subarray(i, end);
    const chunkR = right ? right.subarray(i, end) : null;
    const out = chunkR
      ? encoder.encodeBuffer(chunkL, chunkR)
      : encoder.encodeBuffer(chunkL);
    if (out.length > 0) chunks.push(out);

    // Yield + report progress every ~1 second of audio (~860 frames).
    if (i - yielded > SAMPLES_PER_MP3_FRAME * 50) {
      yielded = i;
      if (onProgress) onProgress({ phase: 'encode', frac: i / total });
      await yieldToUi();
    }
  }
  const tail = encoder.flush();
  if (tail.length > 0) chunks.push(tail);
  if (onProgress) onProgress({ phase: 'encode', frac: 1 });

  // ---- pack ----
  const blob = new Blob(chunks, { type: 'audio/mpeg' });
  const newName = file.name.replace(/\.[^.]+$/, '') + '.mp3';
  return new File([blob], newName, { type: 'audio/mpeg', lastModified: file.lastModified });
}

/** True if the file needs transcoding (not already .mp3). */
export function needsTranscode(file) {
  return !file.name.toLowerCase().endsWith('.mp3');
}
