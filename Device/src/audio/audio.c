// audio.c — owns I2S + MP3 decoder; streams tracks from SD through Helix
// to the MAX98357A.
//
// Architecture choice: single-task pipeline (not the two-task +
// StreamBuffer shape we used for Wi-Fi streaming during the speaker
// bring-up). SD sequential reads are predictable (tens of MB/s) and
// don't have the jitter HTTP did, so one task interleaving fread +
// decode + I2S write keeps up comfortably at MP3 bitrates. If we ever
// observe underruns we can split into two tasks the same way the
// bring-up memory describes.
//
// State model:
//   IDLE     → no file open, I2S goes quiet (DMA drains)
//   PLAYING  → fread → Helix → I2S; position ticks go out on the bus
//   PAUSED   → I2S stops being fed; file stays open, decoder state is
//              preserved so RESUME is seamless
//
// The actor's queue is non-blocking-checked when PLAYING (we want to
// decode continuously) and blocking when IDLE/PAUSED (nothing to do
// except wait for the next command).

#include "audio.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "mp3dec.h"

#include "content.h"  // only for CONTENT_MAX_PATH_LEN
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --------------------------- configuration ---------------------------

#define AUDIO_QUEUE_DEPTH           16
#define AUDIO_TASK_STACK          8192
#define AUDIO_TASK_PRIO              6
#define AUDIO_TASK_CORE              1

#define AUDIO_INBUF_BYTES         8192
#define AUDIO_REFILL_BELOW        2048
// Helix max output per frame: 1152 samples/channel × 2 channels.
#define AUDIO_PCM_SAMPLES         (1152 * 2)

#define POSITION_TICK_MS          1000

// Software volume default (0.0 … 1.0). MAX98357A with GAIN floating runs
// at 9 dB internal gain; 0.5 keeps peaks under the clipping ceiling with
// the 470 µF decoupling that proved sufficient during bring-up.
#define AUDIO_DEFAULT_VOLUME      0.5f

static const char *TAG = "audio";

// --------------------------- state ---------------------------

typedef enum {
    AUDIO_IDLE,
    AUDIO_PLAYING,
    AUDIO_PAUSED,
} audio_state_t;

static QueueHandle_t     s_queue;
static i2s_chan_handle_t s_i2s;
static HMP3Decoder       s_mp3;
static audio_state_t     s_state = AUDIO_IDLE;
static bool              s_i2s_enabled = false;  // mirrors hardware state

static FILE     *s_file;
static char      s_current_path[CONTENT_MAX_PATH_LEN];
static uint32_t  s_current_rate  = 44100;
static uint8_t   s_current_chans = 2;

// Gapless playback "next" slot. Pre-opened (and ID3v2-skipped) while
// the current track is still decoding so that on EOF we can swap it
// in as the new current without flushing I2S. Cleared on manual
// NEXT/PREV, stop, pause, etc.  s_next_audio_start is the byte
// offset of the first audio frame past the ID3v2 tag, so the swap
// can `fseek` there immediately rather than parsing the header again.
static FILE     *s_next_file;
static char      s_next_path[CONTENT_MAX_PATH_LEN];
static uint32_t  s_next_audio_start;

// Decoder I/O buffers. Static (BSS) to avoid large stack frames; the
// whole audio path is single-task so no aliasing concern.
static uint8_t   s_inbuf[AUDIO_INBUF_BYTES];
static int       s_bytes_in = 0;
// Stereo sample count × 16-bit. Sized for the worst case (stereo frame)
// and also used for in-place mono→stereo expansion on mono-source files.
static int16_t   s_pcm[AUDIO_PCM_SAMPLES];

// Position tracking, measured in samples-per-channel into the current file.
static uint32_t  s_samples_played    = 0;
static uint32_t  s_last_tick_pos_ms  = 0;

// File offset that the last successful fread reached. Reported in
// MSG_AUDIO_READ_ERROR so a post-mortem can see how far the SD got
// before failing — distinguishes "card died at second 3" from
// "card died at second 30 of the same file".
static uint32_t  s_last_good_offset  = 0;

static float     s_volume = AUDIO_DEFAULT_VOLUME;
static int       s_volume_percent = (int)(AUDIO_DEFAULT_VOLUME * 100);

static const char *state_name(audio_state_t s) {
    switch (s) {
        case AUDIO_IDLE:    return "IDLE";
        case AUDIO_PLAYING: return "PLAYING";
        case AUDIO_PAUSED:  return "PAUSED";
        default:            return "?";
    }
}

// Fill the TX DMA pool with silence before re-enabling the channel. Without
// this, the DMA buffers still hold the last ~90 ms of audio from the
// previous playback, and on re-enable that stale content plays back until
// our fresh decode catches up. Preloading zeros means the initial sound is
// a brief silence instead of a stale-audio loop. Channel must be in READY
// (disabled) state when we call this.
static void i2s_preload_silence(void) {
    static const int16_t silence[256] = {0};  // 512 B; re-used across calls
    for (int attempt = 0; attempt < 64; attempt++) {
        size_t loaded = 0;
        i2s_channel_preload_data(s_i2s, silence, sizeof(silence), &loaded);
        // Docs: when bytes_loaded < size, the DMA pool is full.
        if (loaded < sizeof(silence)) break;
    }
}

// Fade out by pushing zeros through the DMA pool, then explicitly wait for
// them to reach the amp, before disabling. i2s_channel_write returns once
// the driver has accepted the bytes — which may still leave them in an
// intermediate queue rather than in the DMA's own descriptors. A
// vTaskDelay for the full pool's duration guarantees DMA has physically
// clocked out any prior content to the amp before we stop the LRC clock.
//
// Pool size is dma_desc_num(8) × dma_frame_num(512) frames = 4096 frames =
// ~93 ms @ 44.1 kHz stereo. We push 3× that in silence so that even if
// some writes time out or take a slow path, there's still enough silence
// queued to fully overwrite every descriptor before disable. Then wait
// 2× pool duration so the silence has time to actually clock out — that
// extra margin is what kills the "last frame loops once or twice"
// artifact at the end of every track / pause / web-mode entry: the DMA
// was being disabled while real-audio descriptors were still on screen.
static void i2s_flush_to_silence(void) {
    static const int16_t silence[256] = {0};   // 512 B; re-used across calls
    // Push ~280 ms of zeros (3× pool). Each iteration writes one chunk
    // of 256 int16 = 128 stereo frames ≈ 2.9 ms at 44.1 kHz.
    for (int i = 0; i < 96; i++) {
        size_t written = 0;
        if (i2s_channel_write(s_i2s, silence, sizeof(silence), &written,
                              pdMS_TO_TICKS(200)) != ESP_OK) break;
        if (written == 0) break;
    }
    // Wait long enough for the silence to clock all the way through to
    // the amp. 2× pool duration so the tail descriptors get refreshed
    // and emitted before we cut the clock.
    vTaskDelay(pdMS_TO_TICKS(200));
}

// Toggle the I2S peripheral to match the desired state. On transitions we
// replace whatever's in the DMA pool with silence:
//   enable:  preload zeros so the amp's first output is silence, not stale
//            content from the previous session.
//   disable: write zeros through and wait for them to drain to the amp, so
//            the last thing the amp hears before LRC stops is silence, not
//            a cut-off mid-sample. We then ALSO call preload_silence while
//            the channel is disabled — that overwrites the descriptor
//            contents directly (bypassing the queue) so any descriptor
//            that didn't get refreshed during the flush is now silence
//            too. Belt-and-suspenders against the "last frame loops"
//            artifact.
// Either transition takes ~300 ms; that cost buys clean audio boundaries.
static void i2s_set_enabled(bool enable) {
    if (s_i2s_enabled == enable) return;
    if (enable) {
        i2s_preload_silence();
        ESP_ERROR_CHECK(i2s_channel_enable(s_i2s));
    } else {
        i2s_flush_to_silence();
        ESP_ERROR_CHECK(i2s_channel_disable(s_i2s));
        // While disabled, overwrite every descriptor with silence
        // directly. Next enable will preload again — that's fine, it's
        // idempotent. This second silencing step is what guarantees
        // the next enable doesn't have any stale samples lurking in
        // a descriptor that the flush didn't reach.
        i2s_preload_silence();
    }
    s_i2s_enabled = enable;
}

static void set_state(audio_state_t next) {
    if (next == s_state) return;
    ESP_LOGI(TAG, "state %s -> %s", state_name(s_state), state_name(next));
    s_state = next;
    // Drive I2S to match. Only PLAYING wants the peripheral enabled;
    // PAUSED and IDLE both want it quiet.
    i2s_set_enabled(next == AUDIO_PLAYING);
}

// --------------------------- I2S ---------------------------

static esp_err_t i2s_init(void) {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = 8;
    chan_cfg.dma_frame_num = 512;  // ~90 ms of PCM at 44.1 kHz stereo
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s, NULL), TAG, "new_channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(s_current_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk         = I2S_GPIO_UNUSED,
            .bclk         = PIN_I2S_BCLK,
            .ws           = PIN_I2S_LRC,
            .dout         = PIN_I2S_DIN,
            .din          = I2S_GPIO_UNUSED,
            .invert_flags = {0},
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s, &std_cfg), TAG, "init_std");
    // Leave the channel disabled until the first play. At idle we want no
    // LRC clock on the amp so it auto-powers-down instead of idling on noise.
    s_i2s_enabled = false;
    return ESP_OK;
}

// Reconfigure I2S clock if the current frame reports a different sample
// rate from what the peripheral is running at. MAX98357A output stays at
// 16-bit stereo regardless of source (mono frames are expanded before write).
// Whitelist of sample rates an MP3 frame can legally declare per spec
// (MPEG-1/2/2.5 Layer III). Anything outside this set in an
// MP3FrameInfo is a desync artifact — Helix returned ERR_MP3_NONE on
// a "sync word" that wasn't really an MP3 frame header. Locking I2S
// to that rate would play subsequent valid frames at the wrong
// speed; reject so the upstream resync path runs instead.
static bool is_valid_mp3_rate(uint32_t r) {
    switch (r) {
        case 8000: case 11025: case 12000:
        case 16000: case 22050: case 24000:
        case 32000: case 44100: case 48000:
            return true;
        default:
            return false;
    }
}

static void i2s_reconfigure_for(uint32_t rate, uint8_t chans) {
    // Belt-and-suspenders: i2s_channel_reconfig_std_clock divides by
    // `rate` internally, so a 0 here would crash. Reject anything
    // outside the MP3-spec rate set too — see is_valid_mp3_rate.
    if (chans == 0 || !is_valid_mp3_rate(rate)) {
        ESP_LOGW(TAG, "ignoring i2s reconfig with rate=%u chans=%u", (unsigned)rate, chans);
        return;
    }
    if (rate == s_current_rate && chans == s_current_chans) return;
    ESP_LOGI(TAG, "I2S reconfig: %u Hz %u ch -> %u Hz %u ch",
             (unsigned)s_current_rate, s_current_chans, (unsigned)rate, chans);
    bool was_enabled = s_i2s_enabled;
    i2s_set_enabled(false);
    i2s_std_clk_config_t ck = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    ESP_ERROR_CHECK(i2s_channel_reconfig_std_clock(s_i2s, &ck));
    if (was_enabled) i2s_set_enabled(true);
    s_current_rate  = rate;
    s_current_chans = chans;
}

// --------------------------- play / stop helpers ---------------------------

static void close_file(void) {
    if (s_file) {
        fclose(s_file);
        s_file = NULL;
    }
    s_bytes_in         = 0;
    s_samples_played   = 0;
    s_last_tick_pos_ms = 0;
    s_last_good_offset = 0;
}

// Forward declaration — defined below alongside seek_to_position_ms.
static uint32_t id3v2_audio_start_for(FILE *f);
// Forward declaration — emit_read_error is defined down with the other
// "emit_*" helpers but is called from handle_play above on fopen failure.
static void emit_read_error(int err_no);

// Discard whatever's in the prefetched-next slot. Called on stop, on
// manual NEXT/PREV (since the user may have jumped to a track other
// than the prefetched one), and any path that invalidates the
// gapless-continuation assumption.
static void close_next_file(void) {
    if (s_next_file) {
        fclose(s_next_file);
        s_next_file = NULL;
    }
    s_next_path[0]     = '\0';
    s_next_audio_start = 0;
}

// Pre-open a track into the "next" slot so EOF of the current track
// can swap into it without going through the silence-flush path.
// Skip any ID3v2 header up front and stash the audio-start offset so
// the swap can fseek directly without re-parsing.
//
// Cheap on the audio task: a fopen + ~10-byte read for the header +
// optional fseek over the tag. ID3v2 parsing alone doesn't allocate
// the tag body, so even multi-MB embedded album art doesn't matter.
// Called via MSG_AUDIO_PREFETCH_NEXT; safe to call mid-playback.
static void prefetch_next(const char *path) {
    if (!path || path[0] == '\0') return;
    // If the same path is already prefetched, no-op.
    if (s_next_file && strcmp(s_next_path, path) == 0) return;

    // Replace any stale prefetch.
    close_next_file();

    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "prefetch open %s failed: errno=%d", path, errno);
        return;
    }
    uint32_t audio_start = id3v2_audio_start_for(f);
    if (audio_start > 0) {
        if (fseek(f, (long)audio_start, SEEK_SET) != 0) {
            ESP_LOGW(TAG, "prefetch fseek %s @%u failed", path, (unsigned)audio_start);
            fclose(f);
            return;
        }
    } else {
        // No ID3v2 (or unreadable header); position at byte 0 for
        // immediate frame-sync search.
        if (fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            return;
        }
    }
    s_next_file        = f;
    s_next_audio_start = audio_start;
    strncpy(s_next_path, path, sizeof(s_next_path) - 1);
    s_next_path[sizeof(s_next_path) - 1] = '\0';
    ESP_LOGI(TAG, "prefetched next: %s (audio_start=%u)", path, (unsigned)audio_start);
}

// Swap the prefetched "next" slot into the current slot. Returns true
// on success (audio_task continues without stopping). On false the
// caller falls back to handle_stop (no swap available, or fopen of
// next failed earlier and we never got here with a populated slot).
//
// We do NOT touch I2S here — the DMA pool keeps consuming whatever
// PCM is queued, and the next decode_one_mp3_frame call will start
// pushing the new track's audio right behind it. Sample-rate
// mismatch is handled by the normal i2s_reconfigure_for path on the
// first new frame (with a small I2S cycle for the rate change);
// rate-matched tracks get truly gapless playback.
static bool consume_next(void) {
    if (!s_next_file) return false;

    // Close the just-finished current file.
    if (s_file) {
        fclose(s_file);
        s_file = NULL;
    }

    // Promote next → current.
    s_file = s_next_file;
    strncpy(s_current_path, s_next_path, sizeof(s_current_path) - 1);
    s_current_path[sizeof(s_current_path) - 1] = '\0';

    // Reset per-track decode state.
    s_bytes_in         = 0;
    s_samples_played   = 0;
    s_last_tick_pos_ms = 0;

    // Clear the slot so the next prefetch can land here.
    s_next_file        = NULL;
    s_next_path[0]     = '\0';
    s_next_audio_start = 0;

    ESP_LOGI(TAG, "gapless swap → %s", s_current_path);
    return true;
}

// Parse an ID3v2 header at the start of `f`. Returns the byte offset
// where audio data starts: 0 if no ID3v2 present, otherwise 10 +
// declared tag size (+10 more if the "footer present" flag is set,
// which is rare). On any read error, returns 0 so the caller treats
// the file as tag-less and probes from byte 0. The file must be
// positioned at byte 0 before calling.
//
// Commercial MP3 files routinely carry ID3v2 tags of tens of KB (embedded
// album art); skipping past the tag is required to find the real first
// MP3 frame header. ID3v2 size is encoded as a 4-byte syncsafe integer:
// each byte contributes 7 bits so the raw bytes never contain 0xFF 0xFx
// and collide with MP3 sync words.
static uint32_t id3v2_audio_start_for(FILE *f) {
    uint8_t h[10];
    if (fread(h, 1, sizeof(h), f) != sizeof(h)) return 0;
    if (h[0] != 'I' || h[1] != 'D' || h[2] != '3')   return 0;
    uint32_t tag_size = ((uint32_t)(h[6] & 0x7F) << 21) |
                        ((uint32_t)(h[7] & 0x7F) << 14) |
                        ((uint32_t)(h[8] & 0x7F) <<  7) |
                        ((uint32_t)(h[9] & 0x7F));
    uint32_t start = 10 + tag_size;
    if (h[5] & 0x10) start += 10;  // footer present
    return start;
}

// Approximate-seek to target_ms. Skips any ID3v2 tag, decodes the first
// MP3 frame after it to read bitrate, and fseeks to
//   audio_start + target_ms * bitrate / 8000.
// Exact for CBR, imprecise for VBR (a few seconds off over long tracks).
// The decode loop handles resync at the landing point since MP3 frames
// are self-synchronizing.
//
// Side effects (on success): s_samples_played is set to reflect the seek
// target, s_current_rate / s_current_chans mirror the probed frame. On
// failure we log and fall back to playing from the file start.
static bool seek_to_position_ms(uint32_t target_ms) {
    if (target_ms == 0) return true;

    // Rewind and inspect ID3v2 header.
    if (fseek(s_file, 0, SEEK_SET) != 0) return false;
    uint32_t audio_start = id3v2_audio_start_for(s_file);

    // Probe from the first audio byte.
    if (fseek(s_file, (long)audio_start, SEEK_SET) != 0) return false;

    uint8_t probe[1024];
    size_t n = fread(probe, 1, sizeof(probe), s_file);
    if (n < 4) return false;

    int offset = MP3FindSyncWord(probe, n);
    if (offset < 0) return false;

    unsigned char *rp = probe + offset;
    int bytes_left = (int)n - offset;
    static int16_t probe_pcm[AUDIO_PCM_SAMPLES];
    int err = MP3Decode(s_mp3, &rp, &bytes_left, probe_pcm, 0);
    if (err != ERR_MP3_NONE) return false;

    MP3FrameInfo fi;
    MP3GetLastFrameInfo(s_mp3, &fi);
    if (fi.bitrate <= 0 || fi.samprate <= 0) return false;

    uint32_t audio_byte_offset =
        (uint32_t)(((uint64_t)target_ms * (uint64_t)fi.bitrate) / 8000ULL);
    uint32_t file_offset = audio_start + audio_byte_offset;

    if (fseek(s_file, (long)file_offset, SEEK_SET) != 0) return false;

    // Buffered bytes from the probe read are past the seek point now;
    // the next real decode call will refill from the new file position.
    s_bytes_in         = 0;
    s_samples_played   = (uint32_t)(((uint64_t)target_ms *
                                     (uint64_t)fi.samprate) / 1000ULL);
    s_last_tick_pos_ms = target_ms;
    // Push the probed rate to the I2S hardware. Just updating
    // s_current_rate without calling i2s_reconfigure_for is a trap —
    // the decode loop will then see the file's first frame's rate ==
    // s_current_rate and skip the reconfig as a no-op, leaving the
    // hardware clocked at whatever rate i2s_init picked (44.1 kHz).
    // A 48 kHz source would then play back ~8 % slow with a half-
    // semitone-flat pitch shift. This was the "resume from sleep
    // sounds slowed down" symptom. i2s_reconfigure_for handles the
    // case where rate matches current rate (no-op) and the case
    // where I2S is currently disabled (just reconfigs the clock,
    // doesn't enable).
    i2s_reconfigure_for((uint32_t)fi.samprate, (uint8_t)fi.nChans);
    return true;
}

static void handle_play(const char *path, uint32_t start_ms) {
    bool was_playing = s_i2s_enabled;

    // Fast path: user pressed NEXT and the requested track is
    // exactly what we already prefetched (gapless auto-advance was
    // also imminent). Swap directly from the prefetch slot — no
    // I2S cycle, no file reopen, no flush. Only valid for
    // start_ms == 0 (the prefetched file is already positioned at
    // the first audio frame past ID3v2; mid-track seek would need
    // a separate code path).
    if (start_ms == 0 && was_playing && s_next_file &&
        strcmp(s_next_path, path) == 0) {
        if (consume_next()) {
            ESP_LOGI(TAG, "play (consumed prefetch) %s", path);
            // Stay in PLAYING; decode loop picks up the new file.
            return;
        }
    }

    close_file();
    // Prefetch was for a different track than the user wants — drop it.
    close_next_file();
    // Record the path before fopen so emit_read_error can name it in
    // the failure case below.
    strncpy(s_current_path, path, sizeof(s_current_path) - 1);
    s_current_path[sizeof(s_current_path) - 1] = '\0';
    s_file = fopen(path, "rb");
    if (!s_file) {
        int saved_errno = errno;
        // Used to be a silent state change — but a wedged SD causes
        // every subsequent fopen to fail, and playback had no idea
        // why "press next" produced no audio. Surface it so the
        // consecutive-error counter on the playback side can react.
        emit_read_error(saved_errno);
        set_state(AUDIO_IDLE);
        return;
    }

    // Mid-playback track skip: state is still PLAYING throughout
    // (user pressed NEXT / PREV without a stop in between), so the
    // set_state(PLAYING) at the end of this function is a no-op and
    // doesn't trigger the I2S flush/reload cycle. Force one here so
    // the DMA pool — which currently holds the last ~93 ms of the
    // previous track — gets silenced before the new track's first
    // frame arrives. Without this you hear the previous track's tail
    // loop once or twice while Helix is finding sync on the new
    // file. Auto-advance and stop→play don't need this because they
    // route through set_state(IDLE) → set_state(PLAYING) which
    // already cycles I2S.
    if (was_playing) {
        i2s_set_enabled(false);
        i2s_set_enabled(true);
    }

    if (start_ms > 0) {
        if (!seek_to_position_ms(start_ms)) {
            ESP_LOGW(TAG, "seek to %u ms failed, playing from start", (unsigned)start_ms);
            fseek(s_file, 0, SEEK_SET);
            s_bytes_in         = 0;
            s_samples_played   = 0;
            s_last_tick_pos_ms = 0;
        } else {
            ESP_LOGI(TAG, "play %s @ %u ms", path, (unsigned)start_ms);
        }
    } else {
        ESP_LOGI(TAG, "play %s", path);
    }
    set_state(AUDIO_PLAYING);
}

static void handle_stop(void) {
    close_file();
    close_next_file();   // any prefetch is also stale on a real stop
    set_state(AUDIO_IDLE);
}

static void emit_track_ended(void) {
    ESP_LOGI(TAG, "track ended: %s", s_current_path);
    msg_t m = { .kind = MSG_AUDIO_TRACK_ENDED };
    bus_publish(&m);
}

// Fired only when fread hit a real SD error (ferror set), never on a
// clean EOF. Carries errno + last good byte offset so the post-mortem
// log can pinpoint how far the SD got before going bad. playback
// reacts to this very differently from TRACK_ENDED — no auto-advance,
// LED error code, and on a run of these we eventually reboot.
static void emit_read_error(int err_no) {
    ESP_LOGE(TAG, "SD read error: path=%s errno=%d last_good_offset=%u "
                  "samples_played=%u free_heap=%u largest_block=%u",
             s_current_path, err_no, (unsigned)s_last_good_offset,
             (unsigned)s_samples_played,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    msg_t m = { .kind = MSG_AUDIO_READ_ERROR };
    m.payload.read_error.err_no           = err_no;
    m.payload.read_error.last_good_offset = s_last_good_offset;
    bus_publish(&m);
}

// Fired after a gapless swap. Informational — playback uses it to
// advance its s_track_index and to publish the next PREFETCH. Audio
// keeps decoding; this isn't a stop event.
static void emit_track_advanced(void) {
    ESP_LOGI(TAG, "gapless advance → %s", s_current_path);
    msg_t m = { .kind = MSG_AUDIO_TRACK_ADVANCED };
    bus_publish(&m);
}

static void emit_position_tick_if_due(void) {
    uint32_t pos_ms = (uint32_t)(((uint64_t)s_samples_played * 1000) / s_current_rate);
    if (pos_ms - s_last_tick_pos_ms >= POSITION_TICK_MS) {
        s_last_tick_pos_ms = pos_ms;
        msg_t m = { .kind = MSG_AUDIO_POSITION_TICK };
        m.payload.position.position_ms = pos_ms;
        bus_publish(&m);
    }
}

// --------------------------- decode one MP3 frame ---------------------------

typedef enum {
    DECODE_OK,           // produced a frame, or buffer still has data; keep going
    DECODE_EOF,          // clean end-of-file, buffer fully drained
    DECODE_READ_ERROR,   // fread set ferror — SD I/O failure mid-stream
} decode_result_t;

// Used by decode_one_frame to surface the failing errno to the caller
// without changing the return signature for the common path. Sticky
// across calls until the caller acts on DECODE_READ_ERROR.
static int s_last_read_errno = 0;

// Refill the input buffer when it drops under the refill threshold and
// drive one MP3 frame through Helix to I2S.
//
// Return value distinguishes the three reasons the caller might want
// to stop the decode loop, only one of which is "track is over":
//   DECODE_OK         — keep going. The frame may have been a
//                       partial-input no-op (ERR_MP3_INDATA_UNDERFLOW)
//                       or a successful PCM write.
//   DECODE_EOF        — fread returned 0 with feof set and the buffer
//                       is now empty. Legitimate end of file.
//   DECODE_READ_ERROR — fread set ferror, i.e. the SD failed an I/O.
//                       Pre-existing buffer bytes are abandoned —
//                       there's no point decoding more from a stream
//                       we can't refill.
static decode_result_t decode_one_frame(void) {
    if (s_bytes_in < AUDIO_REFILL_BELOW && s_file) {
        size_t want = AUDIO_INBUF_BYTES - s_bytes_in;
        // Clear errno before fread so a residual value from an
        // unrelated syscall earlier in the task doesn't leak into the
        // error report when fread itself doesn't set it.
        errno = 0;
        size_t n = fread(s_inbuf + s_bytes_in, 1, want, s_file);
        if (n > 0) {
            s_bytes_in += (int)n;
            long pos = ftell(s_file);
            if (pos >= 0) s_last_good_offset = (uint32_t)pos;
        } else {
            // n == 0 means either EOF or a real read error. They look
            // identical at the size returned; ferror is the only way
            // to tell, and we MUST check it — treating an error as EOF
            // is the bug that caused playback to "just end" silently
            // when the SD locked up.
            if (ferror(s_file)) {
                s_last_read_errno = errno;
                return DECODE_READ_ERROR;
            }
            if (feof(s_file) && s_bytes_in == 0) {
                return DECODE_EOF;
            }
        }
    }
    if (s_bytes_in == 0) return DECODE_EOF;

    int offset = MP3FindSyncWord(s_inbuf, s_bytes_in);
    if (offset < 0) { s_bytes_in = 0; return DECODE_OK; }
    if (offset > 0) {
        memmove(s_inbuf, s_inbuf + offset, s_bytes_in - offset);
        s_bytes_in -= offset;
    }

    unsigned char *rp = s_inbuf;
    int bytes_left = s_bytes_in;
    int derr = MP3Decode(s_mp3, &rp, &bytes_left, s_pcm, 0);
    if (derr == ERR_MP3_INDATA_UNDERFLOW) {
        // Incomplete frame — keep buffer intact, come back after refill.
        return DECODE_OK;
    }
    if (derr != ERR_MP3_NONE) {
        ESP_LOGW(TAG, "MP3Decode err %d, resyncing", derr);
        memmove(s_inbuf, s_inbuf + 1, s_bytes_in - 1);
        s_bytes_in--;
        return DECODE_OK;
    }

    int consumed = s_bytes_in - bytes_left;
    memmove(s_inbuf, s_inbuf + consumed, bytes_left);
    s_bytes_in = bytes_left;

    MP3FrameInfo fi;
    MP3GetLastFrameInfo(s_mp3, &fi);

    // Helix sometimes returns ERR_MP3_NONE on a frame whose header was
    // corrupted by a mid-stream resync (we landed on what looked like
    // a sync word but wasn't a real frame — common right after the
    // CBR seek that handle_play does for resume_mode=POSITION). The
    // reported sample rate / channels may be 0 (divide-by-zero in
    // i2s_reconfig) OR non-zero but not an MP3-legal value, which
    // would lock the I2S clock to the wrong rate and play every
    // subsequent real frame at the wrong speed (lower pitch, slower
    // tempo — observed after wake from sleep). Either way, treat as
    // a soft resync.
    if (!is_valid_mp3_rate((uint32_t)fi.samprate) ||
        fi.nChans <= 0 || fi.nChans > 2 ||
        fi.outputSamps <= 0) {
        ESP_LOGW(TAG, "MP3 frame info invalid (rate=%d ch=%d samps=%d), resyncing",
                 fi.samprate, fi.nChans, fi.outputSamps);
        if (s_bytes_in > 0) {
            memmove(s_inbuf, s_inbuf + 1, s_bytes_in - 1);
            s_bytes_in--;
        }
        return DECODE_OK;
    }

    i2s_reconfigure_for((uint32_t)fi.samprate, (uint8_t)fi.nChans);

    int samples = fi.outputSamps;  // total samples in s_pcm (interleaved if stereo)

    // Apply software volume to everything the decoder produced.
    for (int i = 0; i < samples; i++) {
        s_pcm[i] = (int16_t)(s_pcm[i] * s_volume);
    }

    size_t written = 0;
    if (fi.nChans == 1) {
        // Expand mono → stereo in place, working back-to-front so the source
        // samples aren't overwritten before they're read. Doubles the
        // element count; s_pcm is sized for the stereo case so it fits.
        for (int i = samples - 1; i >= 0; i--) {
            s_pcm[i * 2]     = s_pcm[i];
            s_pcm[i * 2 + 1] = s_pcm[i];
        }
        ESP_ERROR_CHECK(i2s_channel_write(
            s_i2s, s_pcm, samples * 2 * sizeof(int16_t),
            &written, portMAX_DELAY));
        s_samples_played += samples;              // mono: samples == per-channel count
    } else {
        ESP_ERROR_CHECK(i2s_channel_write(
            s_i2s, s_pcm, samples * sizeof(int16_t),
            &written, portMAX_DELAY));
        s_samples_played += samples / fi.nChans;  // stereo: halve for per-channel count
    }

    emit_position_tick_if_due();
    return DECODE_OK;
}

// --------------------------- message dispatch ---------------------------

static void set_volume_percent(int pct) {
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    s_volume_percent = pct;
    s_volume = pct / 100.0f;
    ESP_LOGI(TAG, "volume %d%%", pct);
}

static void handle_msg(const msg_t *m) {
    switch (m->kind) {
        case MSG_AUDIO_PLAY:
            handle_play(m->payload.audio_play.path,
                        m->payload.audio_play.start_ms);
            break;
        case MSG_AUDIO_PAUSE:
            if (s_state == AUDIO_PLAYING) set_state(AUDIO_PAUSED);
            break;
        case MSG_AUDIO_RESUME:
            if (s_state == AUDIO_PAUSED) set_state(AUDIO_PLAYING);
            break;
        case MSG_AUDIO_STOP:
            handle_stop();
            break;
        case MSG_AUDIO_PREFETCH_NEXT:
            prefetch_next(m->payload.audio_play.path);
            break;
        case MSG_AUDIO_SET_VOLUME:
            set_volume_percent((int)m->payload.volume.level);
            break;

        default:
            ESP_LOGD(TAG, "ignoring msg kind %d", (int)m->kind);
            break;
    }
}

// --------------------------- task body ---------------------------

static void audio_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=%s", state_name(s_state));

    for (;;) {
        // When playing, poll the queue without blocking so decode stays hot.
        // Otherwise sleep until a command arrives.
        msg_t msg;
        TickType_t wait = (s_state == AUDIO_PLAYING) ? 0 : portMAX_DELAY;
        if (xQueueReceive(s_queue, &msg, wait) == pdTRUE) {
            handle_msg(&msg);
        }

        if (s_state == AUDIO_PLAYING) {
            decode_result_t r = decode_one_frame();
            if (r == DECODE_EOF) {
                // Clean end-of-file. If there's a prefetched next track
                // ready, swap into it without going through the
                // silence-flush stop path — that's the gapless case.
                // Otherwise emit TRACK_ENDED and stop normally.
                if (consume_next()) {
                    emit_track_advanced();
                    // Stay in AUDIO_PLAYING; next decode iteration
                    // pulls fresh frames from the swapped-in file.
                } else {
                    emit_track_ended();
                    handle_stop();
                }
            } else if (r == DECODE_READ_ERROR) {
                // SD failed mid-stream. Do NOT consume_next — the next
                // file would just fail the same way and noisily emit a
                // bogus TRACK_ADVANCED first. Stop cleanly and let
                // playback decide what to do (LED error, restart, …).
                emit_read_error(s_last_read_errno);
                handle_stop();
            }
            // DECODE_OK falls through to the next iteration.
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t audio_start(void) {
    s_queue = xQueueCreate(AUDIO_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    s_mp3 = MP3InitDecoder();
    if (!s_mp3) {
        ESP_LOGE(TAG, "MP3InitDecoder failed");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = i2s_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "i2s_init: %s", esp_err_to_name(err)); return err; }

    bus_subscribe(MSG_AUDIO_PLAY,       s_queue);
    bus_subscribe(MSG_AUDIO_PAUSE,      s_queue);
    bus_subscribe(MSG_AUDIO_RESUME,     s_queue);
    bus_subscribe(MSG_AUDIO_STOP,       s_queue);
    bus_subscribe(MSG_AUDIO_SET_VOLUME, s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        audio_task, "audio_task", AUDIO_TASK_STACK, NULL,
        AUDIO_TASK_PRIO, NULL, AUDIO_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
