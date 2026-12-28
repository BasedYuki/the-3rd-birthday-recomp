/* Bug reports (F9, remappable; Esc menu > Save bug report; issue #15): one key press while playing
 * writes a new folder bugreports/<date-time>/ next to the game with
 *   screenshot.png     the game picture at that moment
 *   report.txt         version, graphics card, driver, CPU, memory, Windows, settings, speed and
 *                      sound of the last half minute, scene number
 *   camera.txt         the last ~12 seconds of camera and pad, frame by frame (the lines SR_VIEWLOG
 *                      and SR_MOVELOG print), so a camera jolt can be looked at after it happened
 *   run.txt            the log so far (the start and the end of a very long one)
 *   *.cfg.txt          the settings files (.txt: GitHub takes no .cfg attachments)
 * Nothing is sent anywhere. The Windows user name, the profile folder and the computer's name are
 * replaced in everything that is copied; saves are not touched.
 *
 * The recent history is a few small rings filled all the time (a few dozen bytes per vblank);
 * everything slow (reading the log, the PNG, the disk) is done by a thread of its own, so the game
 * only stops for the copy of the frame. */

#define _CRT_SECURE_NO_WARNINGS
#include "recomp.h"
#include "game_addrs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <windows.h>

#ifdef SR_SDL3VK
#include "gpu_sdl3vk/sdl3vk.h"
#include "gpu_sdl3vk/ge_gpu.h"
#endif

const char *sr_version(void);
uint64_t sched_vblank_count(void);
float    sched_late_fraction(void);
void     sr_audio_totals(unsigned *gaps, unsigned *dry, int *lead_ms);

/* ---- recent history ---------------------------------------------------------------------- */

#define HIST 720                        /* pad samples kept (60 a second) */
#define VIEWS 400                       /* views kept (30 a second) */
#define SECS 30                         /* seconds of speed / sound statistics kept */
#define LOG_HEAD (128 * 1024)           /* of a log longer than head + tail: its start... */
#define LOG_TAIL (1920 * 1024)          /* ...and its end (2 MB in all) */

typedef struct { int64_t t; unsigned tick; float eye[3], tgt[3], fov, aya[3], head; uint32_t cam, lock, aim; uint8_t live, special; } View;
typedef struct { int64_t t; unsigned tick; uint32_t raw_btn, btn; float rx, ry, pos[2], head, look; uint8_t raw_x, raw_y, x, y, live; } Pad;
typedef struct { unsigned shown, frames, vblanks, gaps, dry; int lead; float maxgap, late; } Sec;

static View s_view[VIEWS]; static unsigned s_nview;
static Pad  s_padr[HIST]; static unsigned s_npad;
static Sec  s_sec[SECS];  static unsigned s_nsec;
static uint32_t s_aya; static unsigned s_tick, s_view_age = 1000; static float s_look;   /* from the last view */
static int64_t s_qf;

static int64_t qpc(void) { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }
static double  qms(int64_t d) { return s_qf ? (double)d * 1000.0 / (double)s_qf : 0.0; }
static float   rdf(uint32_t a) { const uint32_t w = MEM_R32(a); float f; memcpy(&f, &w, 4); return f; }
static int ring_on(void) {              /* SR_REPORTRING=0: no history (tests: what it costs) */
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SR_REPORTRING"); on = !(e && e[0] == '0');
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qf = f.QuadPart;
    }
    return on;
}

/* The view shown, every game frame (twinstick.c): cam = the view camera's source, aya = her object
 * or 0 where it isn't known, special = the game's own camera (aim, Overdive...), tick = pad reads. */
void sr_report_view(uint32_t cam, uint32_t aya, int special, unsigned tick) {
    if (!ring_on()) return;
    View *v = &s_view[s_nview++ % VIEWS];
    v->t = qpc(); v->tick = tick; v->cam = cam; v->special = special != 0; v->live = aya != 0;
    for (int i = 0; i < 3; i++) {
        v->eye[i] = rdf(cam + 0x10 + 4 * i); v->tgt[i] = rdf(cam + 0x20 + 4 * i);
        v->aya[i] = aya ? rdf(aya + 0x50 + 4 * i) : 0.0f;
    }
    v->fov = rdf(cam + 0x50);
    v->head = aya ? atan2f(rdf(aya + 0x40), rdf(aya + 0x48)) : 0.0f;
    v->lock = aya ? MEM_R32(aya + 0x434) : 0; v->aim = aya ? MEM_R32(aya + 0x1580) : 0;
    s_aya = aya; s_tick = tick; s_view_age = 0;
    s_look = atan2f(v->tgt[0] - v->eye[0], v->tgt[2] - v->eye[2]);
}

/* Every pad sample, once a vblank (hle.c sr_ctrl_sample): what the player pressed, and what the
 * game gets after the twin-stick camera had its say. */
void sr_report_pad(uint32_t raw_btn, uint8_t raw_x, uint8_t raw_y, uint32_t btn, uint8_t x, uint8_t y) {
    if (!ring_on()) return;
    Pad *p = &s_padr[s_npad++ % HIST];
    p->t = qpc(); p->raw_btn = raw_btn; p->btn = btn; p->raw_x = raw_x; p->raw_y = raw_y; p->x = x; p->y = y;
    p->rx = p->ry = 0.0f;
    if (gui_on()) gui_rstick(&p->rx, &p->ry);
    /* her object is only known to be alive around a view of hers (a scene change frees it) */
    const int live = s_aya && s_view_age <= 4;
    p->live = (uint8_t)live; p->tick = s_tick; p->look = s_look;
    p->head = live ? atan2f(rdf(s_aya + 0x40), rdf(s_aya + 0x48)) : 0.0f;
    p->pos[0] = live ? rdf(s_aya + 0x50) : 0.0f; p->pos[1] = live ? rdf(s_aya + 0x58) : 0.0f;
    if (s_view_age < 1000) s_view_age++;
}

static unsigned s_frames;               /* game frames so far */
void sr_report_game_frame(void) { s_frames++; }

static void stats_present(int64_t now) {
    static int64_t t0, prev; static unsigned shown, f0, g0, d0; static uint64_t vb0; static float maxgap;
    if (prev) { const float g = (float)qms(now - prev); if (g > maxgap) maxgap = g; }
    prev = now; shown++;
    if (t0 && qms(now - t0) < 1000.0) return;
    unsigned g = 0, d = 0; int lead = 0; sr_audio_totals(&g, &d, &lead);
    const uint64_t vb = sched_vblank_count();
    if (t0) {
        const float k = 1000.0f / (float)qms(now - t0);      /* per second */
        Sec *s = &s_sec[s_nsec++ % SECS];
        s->shown = (unsigned)((float)shown * k + 0.5f); s->frames = (unsigned)((float)(s_frames - f0) * k + 0.5f);
        s->vblanks = (unsigned)((float)(vb - vb0) * k + 0.5f);
        s->gaps = g - g0; s->dry = d - d0; s->lead = lead; s->maxgap = maxgap; s->late = sched_late_fraction();
    }
    t0 = now; shown = 0; f0 = s_frames; vb0 = vb; g0 = g; d0 = d; maxgap = 0.0f;
}

#ifdef SR_SDL3VK
/* ---- the report -------------------------------------------------------------------------- */

typedef struct {
    SYSTEMTIME st; int64_t t;
    View view[VIEWS]; Pad pad[HIST]; Sec sec[SECS]; unsigned nview, npad, nsec;
    uint32_t *px; int w, h;             /* the frame, BGRA */
    char info[3000];                    /* what only the game's thread can ask */
} Job;

static volatile LONG s_want, s_busy;    /* asked for / being written */
static volatile LONG s_done;            /* s_msg holds the result for the player */
static char s_msg[96];
static uint32_t *s_px; static int s_px_w, s_px_h;

/* F9, the Esc menu, the test channel's "report" (any thread). One at a time. */
void sr_report_request(void) { if (!s_busy) InterlockedCompareExchange(&s_want, 1, 0); }

/* The game closes: let a report that is being written get to its end. */
void sr_report_finish(void) { for (int i = 0; i < 500 && s_busy && !s_done; i++) Sleep(10); }

/* sdl3vk.c: copy the next frame for us? / here it is */
int sr_report_wants_frame(void) { return s_want == 2 && !s_px; }
void sr_report_frame(const void *bgra, int w, int h) {
    s_px = malloc((size_t)w * (size_t)h * 4);
    if (!s_px) return;
    memcpy(s_px, bgra, (size_t)w * (size_t)h * 4);
    s_px_w = w; s_px_h = h;
}

/* - text without the player's name - */

typedef struct { char *p; size_t n, cap; int bad; } Buf;
static void put(Buf *b, const char *p, size_t n) {
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        const size_t cap = (b->n + n + 1) * 3 / 2 + 1024; char *q = realloc(b->p, cap);
        if (!q) { b->bad = 1; return; }
        b->p = q; b->cap = cap;
    }
    memcpy(b->p + b->n, p, n); b->n += n; b->p[b->n] = 0;
}
static void putf(Buf *b, const char *fmt, ...) {
    char t[1024]; va_list ap; va_start(ap, fmt); const int n = vsnprintf(t, sizeof(t), fmt, ap); va_end(ap);
    if (n > 0) put(b, t, n < (int)sizeof(t) ? (size_t)n : sizeof(t) - 1);
}

#define NAMES 32
static struct { char s[400]; size_t n; const char *to; int word; } s_name[NAMES]; static int s_nname;

static int low(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int word_ch(int c) { c &= 0xFF; return c >= 0x80 || c == '_' || (c >= '0' && c <= '9') || (low(c) >= 'a' && low(c) <= 'z'); }
static int same(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (low((unsigned char)a[i]) != low((unsigned char)b[i])) return 0;
    return 1;
}
static void name_add1(const char *s, const char *to, int word) {
    const size_t n = strlen(s);
    if (n < 3 || s_nname == NAMES || n >= sizeof(s_name[0].s)) return;   /* one or two letters: only as a folder (below) */
    for (int i = 0; i < s_nname; i++) if (s_name[i].n == n && same(s_name[i].s, s, n)) return;
    memcpy(s_name[s_nname].s, s, n + 1); s_name[s_nname].n = n; s_name[s_nname].to = to; s_name[s_nname++].word = word;
}
/* in the code page the log is written in and in UTF-8; a path with \, / and \\ between folders */
static void name_add(const WCHAR *w, const char *to, int word) {
    static const UINT cps[2] = { CP_ACP, CP_UTF8 };
    for (int c = 0; c < 2; c++) {
        char s[300], t[600];
        BOOL lost = FALSE;                              /* letters the code page doesn't have: "???" */
        if (!WideCharToMultiByte(cps[c], 0, w, -1, s, sizeof(s), NULL, c ? NULL : &lost) || lost) continue;
        name_add1(s, to, word);
        if (word) continue;
        /* separators from the wide string's: in some code pages a letter's second byte is a "\" */
        for (int v = 0; v < 2; v++) {
            WCHAR x[600]; int k = 0;
            for (const WCHAR *q = w; *q && k < 597; q++) {
                if (*q == L'\\') { x[k++] = v ? L'\\' : L'/'; if (v) x[k++] = L'\\'; }
                else x[k++] = *q;
            }
            x[k] = 0;
            if (WideCharToMultiByte(cps[c], 0, x, -1, t, sizeof(t), NULL, NULL) && strlen(t) < 400) name_add1(t, to, 0);
        }
    }
}
static void names_init(void) {
    s_nname = 0;
    WCHAR w[300]; DWORD n = GetEnvironmentVariableW(L"USERPROFILE", w, 300);
    if (n > 3 && n < 300) {
        while (n && (w[n - 1] == L'\\' || w[n - 1] == L'/')) w[--n] = 0;
        name_add(w, "%USERPROFILE%", 0);
        WCHAR sh[300]; const DWORD m = GetShortPathNameW(w, sh, 300);   /* C:\Users\JOHNSM~1 */
        if (m && m < 300) name_add(sh, "%USERPROFILE%", 0);
        const WCHAR *b = wcsrchr(w, L'\\'); if (b) name_add(b + 1, "<user>", 1);
        b = m && m < 300 ? wcsrchr(sh, L'\\') : NULL; if (b) name_add(b + 1, "<user>", 1);
    }
    n = 300; if (GetUserNameW(w, &n)) name_add(w, "<user>", 1);
    n = 300; if (GetComputerNameW(w, &n)) name_add(w, "<pc>", 1);
    WCHAR host[300]; n = 300; if (GetComputerNameExW(ComputerNameDnsHostname, host, &n)) name_add(host, "<pc>", 1);
}

static int slash(int c) { return c == '\\' || c == '/'; }
/* Append p[0..n) to b with every name replaced. */
static void put_clean(Buf *b, const char *p, size_t n) {
    size_t from = 0;                                    /* copied up to here */
    for (size_t i = 0; i < n; ) {
        size_t skip = 0; const char *to = NULL;
        for (int k = 0; k < s_nname && !to; k++) {
            const size_t m = s_name[k].n;
            if (m > n - i || low((unsigned char)p[i]) != low((unsigned char)s_name[k].s[0]) || !same(p + i, s_name[k].s, m)) continue;
            /* a whole word; the profile folder not as the start of another one (Ann / Anna) */
            if (i + m < n && word_ch(p[i + m])) continue;
            if (s_name[k].word && i > 0 && word_ch(p[i - 1])) continue;
            skip = m; to = s_name[k].to;
        }
        /* anybody's profile folder: \Users\<name> */
        if (!to && i > 6 && slash(p[i - 1]) && !slash(p[i])) {
            size_t q = i - 1; while (q > 0 && slash(p[q - 1])) q--;
            if (q >= 6 && same(p + q - 5, "users", 5) && slash(p[q - 6])) {
                size_t e = i, sp = 0;
                while (e < n && !slash(p[e]) && !strchr("\"'<>|:*?;\r\n", p[e])) { if (p[e] == ' ' && !sp) sp = e; e++; }
                if (sp && !(e < n && slash(p[e]))) e = sp;   /* no folder after it: the name ends at the space */
                const int pub = e - i == 6 && same(p + i, "public", 6);
                if (e > i && !pub) { skip = e - i; to = "<user>"; }
            }
        }
        if (!to) { i++; continue; }
        put(b, p + from, i - from); put(b, to, strlen(to));
        i += skip; from = i;
    }
    put(b, p + from, n - from);
}

/* - files - */

static int write_new(const char *dir, const char *name, const char *p, size_t n) {
    char path[400]; snprintf(path, sizeof(path), "%s\\%s", dir, name);
    FILE *f = fopen(path, "wbx");                       /* x: never over a file that is there */
    if (!f) return 0;
    const int ok = fwrite(p, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}
static int write_clean(const char *dir, const char *name, const Buf *raw) {
    Buf b = {0}; put_clean(&b, raw->p ? raw->p : "", raw->n);
    const int ok = !b.bad && !raw->bad && write_new(dir, name, b.p ? b.p : "", b.n);
    free(b.p); return ok;
}
static int copy_cfg(const char *dir, const char *path, const char *name) {
    FILE *f = fopen(path, "rb"); if (!f) return 1;      /* no such settings yet */
    Buf b = {0}; char t[4096]; size_t n;
    while (b.n < 64 * 1024 && (n = fread(t, 1, sizeof(t), f)) > 0) put(&b, t, n);
    fclose(f);
    const int ok = write_clean(dir, name, &b); free(b.p); return ok;
}

static size_t read_at(HANDLE h, uint64_t at, char *p, size_t n) {
    size_t got = 0;
    LARGE_INTEGER o; o.QuadPart = (LONGLONG)at;
    if (!SetFilePointerEx(h, o, NULL, FILE_BEGIN)) return 0;
    while (got < n) { DWORD r = 0; if (!ReadFile(h, p + got, (DWORD)(n - got), &r, NULL) || !r) break; got += r; }
    return got;
}
static int copy_log(const char *dir) {
    Buf b = {0};
    /* the log is wherever stderr goes (run.err): open that file a second time, for reading */
    HANDLE e = (HANDLE)_get_osfhandle(_fileno(stderr)), h = INVALID_HANDLE_VALUE;
    if (e != INVALID_HANDLE_VALUE && GetFileType(e) == FILE_TYPE_DISK)
        h = ReOpenFile(e, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (h == INVALID_HANDLE_VALUE) putf(&b, "(the log is not going to a file)\r\n");
    else {
        LARGE_INTEGER sz = {0}; GetFileSizeEx(h, &sz);
        const uint64_t n = (uint64_t)sz.QuadPart;
        char *t = malloc(LOG_HEAD + LOG_TAIL);
        if (!t) b.bad = 1;
        else if (n <= LOG_HEAD + LOG_TAIL) put(&b, t, read_at(h, 0, t, (size_t)n));
        else {                                          /* whole lines on both sides of the cut */
            size_t k = read_at(h, 0, t, LOG_HEAD), a = 0; while (k > 0 && t[k - 1] != '\n') k--;
            put(&b, t, k);
            putf(&b, "\r\n[... %llu KB of the log left out ...]\r\n\r\n", (unsigned long long)((n - LOG_HEAD - LOG_TAIL) / 1024));
            k = read_at(h, n - LOG_TAIL, t, LOG_TAIL); while (a < k && t[a] != '\n') a++;
            if (a < k) put(&b, t + a + 1, k - a - 1);
        }
        free(t); CloseHandle(h);
    }
    const int ok = write_clean(dir, "run.txt", &b); free(b.p); return ok;
}

static void reg_str(const char *key, const char *val, char *out, DWORD cap) {
    out[0] = 0;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, val, RRF_RT_REG_SZ, NULL, out, &cap) != ERROR_SUCCESS) out[0] = 0;
}
static void put_system(Buf *b) {
    static const char *const nt = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    char cpu[128], rel[64], ed[64]; DWORD ubr = 0, n = sizeof(ubr);
    reg_str("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", cpu, sizeof(cpu));
    reg_str(nt, "DisplayVersion", rel, sizeof(rel)); reg_str(nt, "EditionID", ed, sizeof(ed));
    RegGetValueA(HKEY_LOCAL_MACHINE, nt, "UBR", RRF_RT_REG_DWORD, NULL, &ubr, &n);
    OSVERSIONINFOW v = { sizeof(v) };                   /* GetVersionEx says 6.2 without a manifest */
    LONG (WINAPI *rv)(OSVERSIONINFOW *) = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (rv) rv(&v);
    SYSTEM_INFO si; GetSystemInfo(&si);
    MEMORYSTATUSEX m = { sizeof(m) }; GlobalMemoryStatusEx(&m);
    for (size_t i = strlen(cpu); i && cpu[i - 1] == ' '; ) cpu[--i] = 0;
    putf(b, "CPU:        %s (%lu threads)\r\n", cpu[0] ? cpu : "?", si.dwNumberOfProcessors);
    putf(b, "Memory:     %.1f GB, %.1f GB free\r\n", (double)m.ullTotalPhys / 1073741824.0, (double)m.ullAvailPhys / 1073741824.0);
    putf(b, "Windows:    %s %s %s, build %lu.%lu\r\n", v.dwBuildNumber >= 22000 ? "11" : v.dwMajorVersion == 10 ? "10" : "?",
         ed, rel, v.dwBuildNumber, ubr);
}

static void put_stats(Buf *b, const Job *j) {
    const unsigned n = j->nsec < SECS ? j->nsec : SECS;
    putf(b, "\r\nThe last %u seconds, oldest first (full speed: 60 vblanks a second; a second with no game frames\r\n"
            "is a loading screen, a movie or the Esc menu)\r\n\r\n"
            "   shown  game  vblanks  longest gap  late  sound gaps  ran dry  sound lead\r\n", n);
    for (unsigned i = j->nsec - n; i != j->nsec; i++) {
        const Sec *s = &j->sec[i % SECS];
        putf(b, "   %5u %5u %8u %9.0f ms %4.0f%% %11u %8u %+8d ms\r\n", s->shown, s->frames, s->vblanks, s->maxgap,
             s->late * 100.0f, s->gaps, s->dry, s->lead);
    }
}

/* camera.txt: numbers only. The lines are SR_VIEWLOG's and SR_MOVELOG's (tools/camera_jumps.py reads
 * them) with more at the end; ms = before the key press. */
static void put_history(Buf *b, const Job *j) {
    putf(b, "# The last seconds before the report: the view shown each game frame (viewlog) and each pad sample (movelog).\r\n"
            "# movelog: stick / btn = what the game got, raw = what was pressed, rs = right stick.\r\nMARK report\r\n");
    unsigned v = j->nview > VIEWS ? j->nview - VIEWS : 0, p = j->npad > HIST ? j->npad - HIST : 0;
    while (v != j->nview && p != j->npad && j->view[v % VIEWS].t < j->pad[p % HIST].t) v++;   /* both from the same moment */
    while (v != j->nview || p != j->npad) {
        const View *w = v != j->nview ? &j->view[v % VIEWS] : NULL; const Pad *q = p != j->npad ? &j->pad[p % HIST] : NULL;
        if (w && (!q || w->t <= q->t)) {
            v++;
            putf(b, "viewlog: tick %u yaw %.3f %s eye %.1f %.1f %.1f tgt %.1f %.1f %.1f aya %.1f %.1f %.1f lock %08x src %08x"
                    " fov %.3f head %.3f aim %x live %d ms %.1f\r\n", w->tick, atan2f(w->tgt[0] - w->eye[0], w->tgt[2] - w->eye[2]),
                 w->special ? "special" : "follow", w->eye[0], w->eye[1], w->eye[2], w->tgt[0], w->tgt[1], w->tgt[2],
                 w->aya[0], w->aya[1], w->aya[2], w->lock, w->cam, w->fov, w->head, w->aim, w->live, -qms(j->t - w->t));
        } else {
            p++;
            putf(b, "movelog: tick %u stick %d %d btn %04x head %.3f pos %.1f %.1f look %.3f raw %d %d %04x rs %.2f %.2f live %d ms %.1f\r\n",
                 q->tick, q->x, q->y, q->btn & 0xFFFFu, q->head, q->pos[0], q->pos[1], q->look, q->raw_x, q->raw_y,
                 q->raw_btn & 0xFFFFu, q->rx, q->ry, q->live, -qms(j->t - q->t));
        }
    }
}

static DWORD WINAPI writer(LPVOID arg) {
    Job *j = arg;
    const char *base = getenv("SR_REPORTDIR");          /* tests */
    if (!base || !*base) base = "bugreports";
    char stamp[64], dir[340] = ""; int made = 0;
    CreateDirectoryA(base, NULL);
    for (int i = 1; i < 100 && !made; i++) {            /* always a new folder, two in one second too */
        const int k = snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u_%02u-%02u-%02u", j->st.wYear, j->st.wMonth, j->st.wDay,
                               j->st.wHour, j->st.wMinute, j->st.wSecond);
        if (i > 1) snprintf(stamp + k, sizeof(stamp) - (size_t)k, "_%d", i);
        snprintf(dir, sizeof(dir), "%s\\%s", base, stamp);
        made = CreateDirectoryA(dir, NULL) != 0;
        if (!made && GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (!made) snprintf(s_msg, sizeof(s_msg), "Bug report not saved: can't write to the game's folder");
    else {
        names_init();
        int bad = 0;
        Buf b = {0};
        putf(&b, "The 3rd Birthday - PC port, bug report %04u-%02u-%02u %02u:%02u:%02u\r\n\r\n"
                 "Nothing was sent anywhere. To report a problem, open an issue and drag the files of this folder into it:\r\n"
                 "https://github.com/BasedYuki/the-3rd-birthday-recomp/issues\r\n"
                 "Say what you were doing and what went wrong. Your Windows user name was taken out of these files.\r\n\r\n",
             j->st.wYear, j->st.wMonth, j->st.wDay, j->st.wHour, j->st.wMinute, j->st.wSecond);
        putf(&b, "Version:    %s\r\n", sr_version());
        put_system(&b);
        put(&b, j->info, strlen(j->info));
        put_stats(&b, j);
        bad += !write_clean(dir, "report.txt", &b); free(b.p);
        memset(&b, 0, sizeof(b));
        put_history(&b, j);
        bad += b.bad || !write_new(dir, "camera.txt", b.p, b.n); free(b.p);
        bad += !copy_log(dir);
        const char *ctl = getenv("SR_CONTROLS_CFG"), *cht = getenv("SR_CHEATS_CFG");   /* test runs' own files */
        bad += !copy_cfg(dir, "graphics.cfg", "graphics.cfg.txt");
        bad += !copy_cfg(dir, "twinstick.cfg", "twinstick.cfg.txt");
        bad += !copy_cfg(dir, ctl && *ctl ? ctl : "controls.cfg", "controls.cfg.txt");
        bad += !copy_cfg(dir, cht && *cht ? cht : "cheats.cfg", "cheats.cfg.txt");
        if (j->px) {
            for (int i = 0; i < j->w * j->h; i++) {     /* opaque RGBA for the PNG writer */
                const uint32_t c = j->px[i];
                j->px[i] = 0xFF000000u | (c & 0x0000FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            }
            char path[400]; snprintf(path, sizeof(path), "%s\\screenshot.png", dir);
            bad += !sdl3vk_png_save(path, j->px, j->w, j->h);
        } else bad++;
        if (bad) snprintf(s_msg, sizeof(s_msg), "Bug report incomplete (disk full?): bugreports\\%s", stamp);
        else snprintf(s_msg, sizeof(s_msg), "Bug report saved: bugreports\\%s", stamp);
    }
    free(j->px); free(j);
    InterlockedExchange(&s_done, 1);
    return 0;
}

/* The scene / checkpoint number of the game's live state (what a save holds at 0xB9D8, the number
 * the tests patch: 25 = first street), -1 when there is none. In the heap next to the BP counter
 * (versions/<game>.toml "scene"; a release without it reports "not known"). */
static int scene_now(void) {
    if (!ADDR_SCENE) return -1;
    const uint32_t v = MEM_R32(ADDR_SCENE), hi = v >> 16;
    return (hi == 0 || hi == 0xFFFF) && (v & 0xFFFF) > 0 && (v & 0xFFFF) < 200 ? (int)(v & 0xFFFF) : -1;
}

static void job_info(Job *j) {          /* on the game's thread */
    extern int sr_cheat_count(void); extern void sr_cheat_text(int, char *, int);
    Buf b = {0}; char t[1200];
    sdl3vk_report_info(t, sizeof(t)); put(&b, t, strlen(t));
    const int sc = scene_now();
    putf(&b, "Game:       %s\r\n", g_game->name);
    if (sc >= 0) putf(&b, "Scene:      %d\r\n", sc); else putf(&b, "Scene:      not known\r\n");
    if (s_view_age <= 4 && s_aya) putf(&b, "Aya:        %.0f %.0f %.0f\r\n", rdf(s_aya + 0x50), rdf(s_aya + 0x54), rdf(s_aya + 0x58));
    putf(&b, "Running:    %.1f minutes\r\n", (double)sched_vblank_count() / 3600.0);
    putf(&b, "\r\nFrame rate setting: %s, glow %s, widescreen factor %.3f, frame %dx%d\r\n", gegpu_interp_enabled() ? "60" : "30",
         sdl3vk_glow() ? "on" : "off", sdl3vk_widescreen_factor(), j->w, j->h);
    static const char *const cs[3] = { "classic", "modern", "centred" };
    putf(&b, "Camera: %s, free aim %s, returns behind Aya %s\r\n", cs[(int)sr_twinstick_setting(SR_TS_STYLE) % 3],
         sr_twinstick_setting(SR_TS_FREE_AIM) != 0.0f ? "on" : "off", sr_twinstick_setting(SR_TS_RECENTER) != 0.0f ? "on" : "off");
    putf(&b, "Cheats:");
    int on = 0;
    for (int i = 0; i < sr_cheat_count(); i++) {
        sr_cheat_text(i, t, 96); char *tab = strchr(t, '\t');
        if (tab && !strcmp(tab + 1, "On")) { *tab = 0; putf(&b, "%s %s", on++ ? "," : "", t); }
    }
    putf(&b, "%s\r\n", on ? "" : " none");
    snprintf(j->info, sizeof(j->info), "%s", b.p ? b.p : ""); free(b.p);
}

/* Every present, before the frame is drawn (sdl3vk.c). A request goes 1 (asked) -> 2 (the frame is
 * being copied) -> the writer thread, one present later. */
void sr_report_present(void) {
    static int64_t t_want;
    const int64_t now = qpc();
    if (ring_on()) stats_present(now);
    if (s_done) {
        InterlockedExchange(&s_done, 0); InterlockedExchange(&s_busy, 0);
        fprintf(stderr, "report: %s\n", s_msg); sdl3vk_toast(s_msg, 6000);
    }
    if (s_want == 1) {
        t_want = now; InterlockedExchange(&s_want, 2);
        sdl3vk_toast("Saving a bug report...", 3000);
        fprintf(stderr, "report: asked for\n");
        return;
    }
    if (s_want != 2 || (!s_px && qms(now - t_want) < 500.0)) return;   /* no frame comes while minimized */
    InterlockedExchange(&s_want, 0);
    Job *j = calloc(1, sizeof(*j));
    if (j) {
        GetLocalTime(&j->st); j->t = now;
        memcpy(j->view, s_view, sizeof(s_view)); memcpy(j->pad, s_padr, sizeof(s_padr)); memcpy(j->sec, s_sec, sizeof(s_sec));
        j->nview = s_nview; j->npad = s_npad; j->nsec = s_nsec;
        j->px = s_px; j->w = s_px_w; j->h = s_px_h;
        job_info(j);
        InterlockedExchange(&s_busy, 1);
        HANDLE th = CreateThread(NULL, 0, writer, j, 0, NULL);
        if (th) { SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(th); s_px = NULL; return; }
        InterlockedExchange(&s_busy, 0); free(j);
    }
    free(s_px); s_px = NULL;
    sdl3vk_toast("Bug report not saved: out of memory", 4000);
}
#endif
