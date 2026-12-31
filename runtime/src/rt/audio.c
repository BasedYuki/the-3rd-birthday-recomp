/* Host audio backend: a 44.1 kHz stereo s16 mixing ring drained by winmm waveOut.
 *
 * The PSP mixes up to 8 sceAudio output channels in hardware; each guest channel that calls
 * sceAudioOutput*Blocking pushes its buffer here. Channels keep their own write cursor over a
 * shared int32 accumulator ring, so concurrently-playing channels overlap (sum) instead of
 * interleaving in time. A feeder thread clamps accumulated samples to s16 and hands fixed-size
 * blocks to waveOut; if the game outruns real time the push clamps (drops), if it falls behind
 * the feeder emits silence. This favours "keeps running, sounds right enough" over hi-fi sync —
 * the scheduler's virtual-time pacing of the *Blocking calls stays the authority on game speed.
 */

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RING_FRAMES  (1 << 16)            /* 64k frames ≈ 1.5 s of headroom */
#define RING_MASK    (RING_FRAMES - 1)
#define BLOCK_FRAMES 1024                 /* waveOut block: ~23 ms */
#define NUM_BLOCKS   4                    /* device queue ~93 ms (keeps voice near subtitles) */
#define FADE_FRAMES  128                  /* ~3 ms: into and out of a gap, so it doesn't click */

static int32_t  s_accL[RING_FRAMES], s_accR[RING_FRAMES];
static uint64_t s_play = 0;               /* feeder (read) cursor, frames */
static uint64_t s_chw[8];                 /* per-channel write cursors, frames */
static CRITICAL_SECTION s_lock;
static HWAVEOUT s_wo = NULL;
static WAVEHDR  s_hdr[NUM_BLOCKS];
static int16_t  s_blk[NUM_BLOCKS][BLOCK_FRAMES * 2];
static HANDLE   s_event = NULL, s_thread = NULL;
static volatile int s_run = 0;
static int s_inited = 0, s_ok = 0;
/* Gaps (crackle, #32): a channel whose next buffer comes after the playhead passed its last
 * one was late, and the device played silence or a half-written block there. That happens
 * when the PC can't keep up for a moment (a heavy fight on a slower CPU: the game's audio
 * thread waits behind the frame). Each gap raises that channel's lead by a quarter block, up
 * to 3 blocks (~70 ms more delay), and a calm half minute takes a quarter back. SR_AUDIOLEAD=0:
 * fixed lead (the old behaviour). The device running out of blocks altogether (the feeder
 * thread starved) is counted too. */
#define LEAD_STEP  (BLOCK_FRAMES / 4)
#define LEAD_MAX   (BLOCK_FRAMES * 3)
static int      s_extra[8];               /* extra lead per channel, frames */
static uint64_t s_calm_at[8];             /* playhead at the last gap or step down */
static unsigned s_gaps[8], s_dry;         /* since the last report */

/* Test switches. SR_MIXDUMP=<file>: every block exactly as the device gets it (s16 stereo
 * 44.1 kHz), and in <file>.q a line per block: ms, frames queued by the channel furthest ahead
 * before the block was taken. SR_MUTE=1: the device plays silence, everything else runs as usual. */
static FILE *s_dump, *s_dumpq;
static int   s_mute;

static int16_t clamp16(int32_t v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : (int16_t)v; }

/* The next block of the mix, for the device or (none there) for nobody: the playhead moves on. */
static void take_block(int16_t *out) {
    static int hole = FADE_FRAMES;                         /* frames since the sound ran out */
    static int32_t lastL = 0, lastR = 0;
    EnterCriticalSection(&s_lock);
    uint64_t ahead = 0;
    for (int c = 0; c < 8; c++) if (s_chw[c] > s_play + ahead) ahead = s_chw[c] - s_play;
    for (int i = 0; i < BLOCK_FRAMES; i++) {
        uint32_t idx = (uint32_t)((s_play + (uint64_t)i) & RING_MASK);
        if ((uint64_t)i < ahead) {
            out[i * 2 + 0] = clamp16(lastL = s_accL[idx]);
            out[i * 2 + 1] = clamp16(lastR = s_accR[idx]);
            hole = 0;
        } else {   /* nothing there yet: let the last sample die away instead of cutting it off */
            const int k = hole < FADE_FRAMES ? FADE_FRAMES - ++hole : 0;
            out[i * 2 + 0] = (int16_t)(clamp16(lastL) * k / FADE_FRAMES);
            out[i * 2 + 1] = (int16_t)(clamp16(lastR) * k / FADE_FRAMES);
        }
        s_accL[idx] = s_accR[idx] = 0;
    }
    s_play += BLOCK_FRAMES;
    LeaveCriticalSection(&s_lock);
    if (s_dump) {
        fwrite(out, 4, BLOCK_FRAMES, s_dump); fflush(s_dump);
        fprintf(s_dumpq, "%lu %llu\n", (unsigned long)GetTickCount(), (unsigned long long)ahead); fflush(s_dumpq);
    }
    if (s_mute) memset(out, 0, BLOCK_FRAMES * 4);
}

/* The device can go away while playing (USB headset pulled out, the only monitor with speakers
 * switched off): then no block ever comes back, the playhead stands still, and the game's sound
 * thread and movies, which wait for it, stop for good. So without a device the clock moves the
 * playhead, and a new one is looked for every 2 seconds (also when there was none at the start).
 * SR_AUDIOFAIL=<s>[,<s>]: tests, the device is gone from the first second to the second one. */
#define DEAD_MS 1000                                       /* blocks take 23 ms: none in this long = gone */
static int test_gone(void) {
    static int from = -1, to; static DWORD t0;
    if (from < 0) {
        const char *e = getenv("SR_AUDIOFAIL"); from = to = 0; t0 = GetTickCount();
        if (e && sscanf(e, "%d,%d", &from, &to) < 2) to = 1 << 20;
    }
    if (!to) return 0;
    const DWORD s = (GetTickCount() - t0) / 1000;
    return s >= (DWORD)from && s < (DWORD)to;
}

static int device_open(void) {
    WAVEFORMATEX wf = {0};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 44100;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 44100 * 4;
    if (test_gone() || waveOutOpen(&s_wo, WAVE_MAPPER, &wf, (DWORD_PTR)s_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) { s_wo = NULL; return 0; }
    for (int i = 0; i < NUM_BLOCKS; i++) {
        memset(&s_hdr[i], 0, sizeof(WAVEHDR));
        s_hdr[i].lpData = (LPSTR)s_blk[i];
        s_hdr[i].dwBufferLength = BLOCK_FRAMES * 4;
        waveOutPrepareHeader(s_wo, &s_hdr[i], sizeof(WAVEHDR));
        s_hdr[i].dwFlags |= WHDR_DONE;                     /* available immediately */
    }
    return 1;
}

static void device_close(void) {
    waveOutReset(s_wo);
    for (int i = 0; i < NUM_BLOCKS; i++) waveOutUnprepareHeader(s_wo, &s_hdr[i], sizeof(WAVEHDR));
    waveOutClose(s_wo); s_wo = NULL;
}

static DWORD WINAPI feeder(LPVOID arg) {
    (void)arg;
    int next = 0, primed = 0;
    static int16_t nobody[BLOCK_FRAMES * 2];
    DWORD done_at = GetTickCount(), tried = done_at, clock = done_at;   /* last block taken; last try to open; playhead's time without a device */
    while (s_run) {
        if (!s_wo) {
            Sleep(10);
            const DWORD now = GetTickCount();
            if (now - clock > 1000) clock = now;           /* the PC slept: don't catch up */
            while (now - clock >= BLOCK_FRAMES * 1000 / 44100) { take_block(nobody); clock += BLOCK_FRAMES * 1000 / 44100; }
            if (now - tried < 2000) continue;
            tried = now;
            if (!device_open()) continue;
            fprintf(stderr, "audio: sound device open again\n");
            next = 0; primed = 0; done_at = now;
        }
        WaitForSingleObject(s_event, 100);
        if (primed) {   /* every block done = the device ran dry before we refilled it */
            int done = 0;
            for (int i = 0; i < NUM_BLOCKS; i++) done += (s_hdr[i].dwFlags & WHDR_DONE) != 0;
            if (done == NUM_BLOCKS) s_dry++;
        }
        primed = 1;
        int gone = 0;
        while (s_run && !gone) {
            WAVEHDR *h = &s_hdr[next];
            if (!(h->dwFlags & WHDR_DONE)) break;          /* block still queued */
            done_at = GetTickCount();
            take_block(s_blk[next]);
            h->dwFlags &= ~WHDR_DONE;
            gone = waveOutWrite(s_wo, h, sizeof(*h)) != MMSYSERR_NOERROR || test_gone();
            next = (next + 1) % NUM_BLOCKS;
        }
        if (gone || GetTickCount() - done_at > DEAD_MS) {
            fprintf(stderr, "audio: the sound device is gone, waiting for another one\n");
            device_close();
            clock = GetTickCount(); tried = clock - 2000;  /* look for another one at once */
        }
    }
    return 0;
}

int sr_audio_init(void) {
    if (s_inited) return s_ok;
    s_inited = 1;
    if (getenv("SR_NOAUDIO")) return s_ok = 0;
    s_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    fprintf(stderr, device_open() ? "audio: waveOut 44100 Hz stereo open\n" : "audio: no sound device (silent until there is one)\n");
    InitializeCriticalSection(&s_lock);
    { const char *m = getenv("SR_MUTE"); s_mute = m && m[0] == '1'; }
    { const char *d = getenv("SR_MIXDUMP");
      if (d) { char q[600]; snprintf(q, sizeof q, "%s.q", d); s_dump = fopen(d, "wb"); s_dumpq = fopen(q, "w"); if (!s_dumpq) s_dump = NULL; } }
    s_run = 1;
    s_thread = CreateThread(NULL, 0, feeder, NULL, 0, NULL);
    /* it only copies a block every 23 ms, but a busy PC must not make it late */
    if (s_thread) SetThreadPriority(s_thread, THREAD_PRIORITY_TIME_CRITICAL);
    SetEvent(s_event);
    return s_ok = 1;
}

/* Mix nframes of interleaved stereo s16 into the channel's slice of the ring.
 * volL/volR are 0..0x8000 (PSP panned-output volumes). */
unsigned long g_audio_frames[8];         /* frames submitted per channel (SR_SCHEDSTAT) */

void sr_audio_push(int ch, const int16_t *lr, int nframes, int volL, int volR) {
    if (!sr_audio_init() || nframes <= 0) return;
    if (ch < 0) ch = 0;
    ch &= 7;
    g_audio_frames[ch] += (unsigned long)nframes;
    /* SR_WAVDUMP=1: append every submitted buffer (volume applied) to audio_ch<N>.raw
     * (s16 stereo 44.1 kHz) -- what the game produced, independent of host playback timing. */
    {
        static int dump = -1; static FILE *f[8];
        if (dump < 0) dump = getenv("SR_WAVDUMP") ? 1 : 0;
        if (dump) {
            if (!f[ch]) { char p[32]; snprintf(p, sizeof p, "audio_ch%d.raw", ch); f[ch] = fopen(p, "wb"); }
            if (f[ch]) {
                for (int i = 0; i < nframes; i++) {
                    int16_t o[2] = { (int16_t)(((int32_t)lr[i * 2] * volL) >> 15),
                                     (int16_t)(((int32_t)lr[i * 2 + 1] * volR) >> 15) };
                    fwrite(o, sizeof o, 1, f[ch]);
                }
                fflush(f[ch]);
            }
        }
    }
    static int adapt = -1;
    if (adapt < 0) { const char *e = getenv("SR_AUDIOLEAD"); adapt = !(e && e[0] == '0'); }
    EnterCriticalSection(&s_lock);
    uint64_t w = s_chw[ch];
    int fade = 0;
    if (w < s_play) {                                      /* channel fell behind: snap to now */
        if (w && s_play - w < 44100 / 4) {                 /* a gap, not a restart after a pause */
            s_gaps[ch]++;
            if (adapt && s_extra[ch] < LEAD_MAX) s_extra[ch] += LEAD_STEP;
            s_calm_at[ch] = s_play;
        }
        fade = w != 0;
        w = s_play;
    } else if (s_extra[ch] && s_play - s_calm_at[ch] > 44100u * 30) {
        s_extra[ch] -= LEAD_STEP; s_calm_at[ch] = s_play;
    }
    if (w + (uint64_t)nframes > s_play + RING_FRAMES)      /* too far ahead: clamp (drop tail) */
        nframes = (int)(s_play + RING_FRAMES - w);
    for (int i = 0; i < nframes; i++) {
        uint32_t idx = (uint32_t)((w + (uint64_t)i) & RING_MASK);
        int32_t l = ((int32_t)lr[i * 2 + 0] * volL) >> 15, r = ((int32_t)lr[i * 2 + 1] * volR) >> 15;
        if (fade && i < FADE_FRAMES) { l = l * i / FADE_FRAMES; r = r * i / FADE_FRAMES; }
        s_accL[idx] += l;
        s_accR[idx] += r;
    }
    s_chw[ch] = w + (uint64_t)(nframes > 0 ? nframes : 0);
    LeaveCriticalSection(&s_lock);
}

/* The feeder hands waveOut BLOCK_FRAMES at a time, so a channel must stay at least that far
 * ahead of the playhead or the block is taken half-written. */
int sr_audio_block_frames(void) { return BLOCK_FRAMES; }
/* How much more this channel keeps queued after gaps (frames, see s_extra). */
int sr_audio_extra_lead(int ch) { return s_extra[ch & 7]; }

/* Gaps and dry runs since the start, and the longest extra lead now (bug reports, report.c). */
static unsigned s_all_gaps, s_all_dry;    /* up to the last report below */
void sr_audio_totals(unsigned *gaps, unsigned *dry, int *lead_ms) {
    *gaps = s_all_gaps; *dry = s_all_dry; *lead_ms = 0;
    if (!s_ok) return;
    int ex = 0;
    EnterCriticalSection(&s_lock);
    for (int c = 0; c < 8; c++) { *gaps += s_gaps[c]; if (s_extra[c] > ex) ex = s_extra[c]; }
    *dry += s_dry;
    LeaveCriticalSection(&s_lock);
    *lead_ms = ex * 1000 / 44100;
}

/* The sound is running low: a channel that was playing has less than half a block queued. */
int sr_audio_low(void) {
    int low = 0;
    if (!s_ok) return 0;
    EnterCriticalSection(&s_lock);
    for (int c = 0; c < 8; c++)
        if (s_chw[c] && s_chw[c] + 44100 / 4 > s_play && s_chw[c] < s_play + BLOCK_FRAMES / 2) low = 1;
    LeaveCriticalSection(&s_lock);
    return low;
}

/* run.txt, every 5 s with the scheduler stats: gaps since the last report (nothing when none). */
void sr_audio_report(void) {
    if (!s_ok) return;
    unsigned g = 0; int ex = 0;
    EnterCriticalSection(&s_lock);
    for (int c = 0; c < 8; c++) { g += s_gaps[c]; s_gaps[c] = 0; if (s_extra[c] > ex) ex = s_extra[c]; }
    const unsigned dry = s_dry; s_dry = 0;
    s_all_gaps += g; s_all_dry += dry;
    LeaveCriticalSection(&s_lock);
    /* the game's speed over the same time: gaps with the game well under 100% are the PC not
     * keeping up (no buffer fixes that), gaps at full speed are short hitches */
    extern uint64_t sched_vblank_count(void);
    static uint64_t vb0; static DWORD t0;
    const uint64_t vb = sched_vblank_count(); const DWORD t = GetTickCount();
    const double secs = t0 ? (double)(t - t0) / 1000.0 : 0.0;
    const int speed = secs > 0.5 ? (int)((double)(vb - vb0) / (secs * 60.0) * 100.0 + 0.5) : 0;
    vb0 = vb; t0 = t;
    if (g || dry) fprintf(stderr, "audio: %u gaps, device ran dry %u times (5 s), lead +%d ms, game speed %d%%\n",
                          g, dry, ex * 1000 / 44100, speed);
}

/* Frames this channel has queued ahead of the playhead (-1: no host audio). The blocking
 * output calls pace against this, like real hardware, so drift self-corrects instead of
 * accumulating (an open-loop sleep of the buffer duration always runs slightly slow). */
int sr_audio_queued(int ch) {
    if (!s_ok) return -1;
    ch &= 7;
    EnterCriticalSection(&s_lock);
    uint64_t w = s_chw[ch], p = s_play;
    LeaveCriticalSection(&s_lock);
    return w > p ? (int)(w - p) : 0;
}
