/* In-launcher update (included by launcher.c).
 *
 * The update check (update_thread) also notes the release's package (The3rdBirthday-<v>.zip)
 * and its size. "Update now" downloads it into _update\ next to the launcher, unpacks it there
 * (zlib; the zip comes from PowerShell's Compress-Archive, whose names use backslashes) and lays
 * it over this folder: every file of the package replaces the one here, nothing else is touched
 * (saves in memstick\, the .cfg settings, game.dll, texture packs and patches are not in the
 * package). The running launcher can't be overwritten but can be renamed: it becomes
 * "<name>.old" and the new one starts with --updated <old version>, deletes the .old and
 * _update\ and says what happened. If the kit changed, game_ready() turns Play into
 * "Prepare game" as with a fresh download.
 *
 * Tests: SR_UPDATE_API=<base url> (instead of https://api.github.com), SR_UPDATE_AUTO=1 (start
 * the update as soon as one is found, no question). */

#include <zlib.h>

#define UPD_DIR "_update"
#define WM_APP_UPD (WM_APP + 3)        /* wparam: 0-100 download %, 200 unpacking, 201 installing, 300 done, -1 failed */
static char s_dl_url[512];             /* the release's package, from update_thread */
static long long s_dl_size;
static int s_updating;                 /* 1 downloading / unpacking, 2 installing (can't stop) */
static volatile LONG s_upd_cancel;
static char s_restart[MAX_PATH];       /* the launcher to start when done */

static void upd_fail(const char *fmt, const char *a) { snprintf(s_upd_err, sizeof(s_upd_err), fmt, a ? a : ""); }

/* GET url (http or https); returns the open request after a 200, else NULL */
static HINTERNET http_get(HINTERNET ses, const char *url, HINTERNET *con, const wchar_t *accept) {
    *con = NULL;
    wchar_t wurl[1024], host[256], path[1024], extra[512];
    if (!MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024)) return NULL;
    URL_COMPONENTS uc; memset(&uc, 0, sizeof(uc)); uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 1024;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 512;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return NULL;
    if (uc.dwExtraInfoLength && wcslen(path) + wcslen(extra) < 1023) wcscat(path, extra);
    *con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!*con) return NULL;
    HINTERNET req = WinHttpOpenRequest(*con, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return NULL;
    if (WinHttpSendRequest(req, accept, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, NULL)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &sz, NULL);
        if (status == 200) return req;
        char b[32]; snprintf(b, sizeof(b), "%lu", (unsigned long)status);
        upd_fail("The download answered with HTTP %s.", b);
    } else upd_fail("Could not reach GitHub%s.", " (offline?)");
    WinHttpCloseHandle(req);
    return NULL;
}

/* The release's package in the latest-release JSON: the .zip asset's download url and size. */
static void upd_note_asset(const char *body) {
    s_dl_url[0] = 0; s_dl_size = 0;
    for (const char *p = body; (p = strstr(p, "\"browser_download_url\"")) != NULL; p++) {
        const char *q = strchr(p + 22, '"');
        if (!q) break;
        q++;
        const char *e = strchr(q, '"');
        if (!e || e - q >= (int)sizeof(s_dl_url)) continue;
        if (e - q < 4 || _strnicmp(e - 4, ".zip", 4) || !strstr(q, "The3rdBirthday-") || strstr(q, "The3rdBirthday-") > e) continue;
        memcpy(s_dl_url, q, (size_t)(e - q)); s_dl_url[e - q] = 0;
        const char *sz = NULL;                       /* the asset's "size" is the last one before its url */
        for (const char *s = body; (s = strstr(s, "\"size\"")) != NULL && s < p; s++) sz = s;
        if (sz) { sz = strchr(sz, ':'); if (sz) s_dl_size = _atoi64(sz + 1); }
        return;
    }
}

/* ---- files ---- */

static void mkdirs(const char *path) {                 /* every folder of a relative file path */
    char b[MAX_PATH]; snprintf(b, sizeof(b), "%s", path);
    for (char *p = b; *p; p++) if (*p == '/' || *p == '\\') { char c = *p; *p = 0; if (b[0]) CreateDirectoryA(b, NULL); *p = c; }
}

static void rm_tree(const char *dir) {                 /* only used on _update\ */
    char pat[MAX_PATH]; snprintf(pat, sizeof(pat), "%s\\*", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char p[MAX_PATH]; snprintf(p, sizeof(p), "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rm_tree(p);
            else { SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); DeleteFileA(p); }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

static unsigned rd16(const unsigned char *p) { return p[0] | p[1] << 8; }
static unsigned rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

/* Unpack zip (whole file in memory) into dst, dropping the package's top folder. */
static int unzip_to(const char *zip, const char *dst) {
    FILE *f = fopen(zip, "rb");
    if (!f) { upd_fail("Could not open the download%s.", ""); return 0; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *z = n > 22 ? (unsigned char *)malloc((size_t)n) : NULL;
    if (!z || fread(z, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(z); upd_fail("Could not read the download%s.", ""); return 0; }
    fclose(f);
    long eocd = -1;
    for (long i = n - 22; i >= 0 && i >= n - 65557; i--) if (rd32(z + i) == 0x06054b50u) { eocd = i; break; }
    if (eocd < 0) { free(z); upd_fail("The download is not a zip file%s.", ""); return 0; }
    const unsigned entries = rd16(z + eocd + 10);
    long cd = (long)rd32(z + eocd + 16);
    int ok = 1, files = 0;
    for (unsigned e = 0; e < entries && ok; e++) {
        if (cd + 46 > n || rd32(z + cd) != 0x02014b50u) { ok = 0; break; }
        const unsigned method = rd16(z + cd + 10), crc = rd32(z + cd + 16);
        const unsigned csize = rd32(z + cd + 20), usize = rd32(z + cd + 24);
        const unsigned nl = rd16(z + cd + 28), xl = rd16(z + cd + 30), cl = rd16(z + cd + 32);
        const long loc = (long)rd32(z + cd + 42);
        char name[MAX_PATH];
        if (nl >= sizeof(name) || cd + 46 + (long)nl > n) { ok = 0; break; }
        memcpy(name, z + cd + 46, nl); name[nl] = 0;
        cd += 46 + nl + xl + cl;
        for (char *p = name; *p; p++) if (*p == '\\') *p = '/';
        const char *rel = strchr(name, '/');            /* drop "The3rdBirthday-<v>/" */
        if (!rel || !rel[1]) continue;
        rel++;
        if (strstr(rel, "..") || strchr(rel, ':') || rel[0] == '/') { ok = 0; upd_fail("The download has a bad file name (%s).", rel); break; }
        char out[MAX_PATH * 2]; snprintf(out, sizeof(out), "%s/%s", dst, rel);
        mkdirs(out);
        if (out[strlen(out) - 1] == '/') continue;      /* a folder */
        if (loc + 30 > n || rd32(z + loc) != 0x04034b50u) { ok = 0; break; }
        const long data = loc + 30 + rd16(z + loc + 26) + rd16(z + loc + 28);
        if (data + (long)csize > n) { ok = 0; break; }
        unsigned char *u = (unsigned char *)malloc(usize ? usize : 1);
        if (!u) { ok = 0; break; }
        if (method == 0 && csize == usize) memcpy(u, z + data, usize);
        else if (method == 8) {
            z_stream s; memset(&s, 0, sizeof(s));
            if (inflateInit2(&s, -MAX_WBITS) != Z_OK) { free(u); ok = 0; break; }
            s.next_in = z + data; s.avail_in = csize; s.next_out = u; s.avail_out = usize;
            const int r = inflate(&s, Z_FINISH);
            inflateEnd(&s);
            if (r != Z_STREAM_END || s.total_out != usize) { free(u); ok = 0; break; }
        } else { free(u); ok = 0; break; }
        if ((unsigned)crc32(0L, u, usize) != crc) { free(u); ok = 0; upd_fail("The download is damaged (%s).", rel); break; }
        FILE *o = fopen(out, "wb");
        const int wrote = o && fwrite(u, 1, usize, o) == usize;
        if (o) fclose(o);
        free(u);
        if (!wrote) { ok = 0; upd_fail("Could not write %s.", out); break; }
        files++;
    }
    free(z);
    if (ok && files == 0) { ok = 0; upd_fail("The download is empty%s.", ""); }
    if (!ok && !s_upd_err[0]) upd_fail("The download is damaged%s.", "");
    return ok;
}

/* Every file under dir (relative names, '\\'), for the install. */
typedef struct { char (*name)[MAX_PATH]; int n, cap; } FileList;
static void list_files(const char *root, const char *sub, FileList *l) {
    char pat[MAX_PATH * 2]; snprintf(pat, sizeof(pat), "%s%s%s\\*", root, sub[0] ? "\\" : "", sub);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        char rel[MAX_PATH]; snprintf(rel, sizeof(rel), "%s%s%s", sub, sub[0] ? "\\" : "", fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { list_files(root, rel, l); continue; }
        if (l->n == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 1024;
            void *g = realloc(l->name, (size_t)l->cap * sizeof(*l->name));
            if (!g) break;
            l->name = g;
        }
        snprintf(l->name[l->n++], MAX_PATH, "%s", rel);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* the package's files that must never replace what the player has */
static int keep_players(const char *rel) {
    if (!_strnicmp(rel, "memstick\\", 9)) return 1;
    const size_t L = strlen(rel);
    if (L > 4 && !_stricmp(rel + L - 4, ".cfg") && GetFileAttributesA(rel) != INVALID_FILE_ATTRIBUTES) return 1;
    return 0;
}

static int install_from(const char *src) {
    FileList l = { 0 };
    list_files(src, "", &l);
    if (!l.n) { upd_fail("Nothing to install%s.", ""); return 0; }
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, sizeof(self));
    const char *self_name = strrchr(self, '\\'); self_name = self_name ? self_name + 1 : self;
    /* first make sure nothing is in use (the game still running), so it doesn't stop half way */
    for (int i = 0; i < l.n; i++) {
        const char *rel = l.name[i];
        if (keep_players(rel) || !_stricmp(rel, self_name)) continue;
        if (GetFileAttributesA(rel) == INVALID_FILE_ATTRIBUTES) continue;
        SetFileAttributesA(rel, FILE_ATTRIBUTE_NORMAL);
        HANDLE h = CreateFileA(rel, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {             /* the message first: rel lives in l */
            upd_fail(GetLastError() == ERROR_SHARING_VIOLATION ? "%s is in use. Close the game and try again."
                                                                 : "Can't replace %s (no permission to write in this folder?).", rel);
            free(l.name);
            return 0;
        }
        CloseHandle(h);
    }
    s_updating = 2;
    PostMessageA(s_win, WM_APP_UPD, 201, 0);
    s_restart[0] = 0;
    for (int i = 0; i < l.n; i++) {
        const char *rel = l.name[i];
        if (keep_players(rel)) continue;
        char from[MAX_PATH * 2]; snprintf(from, sizeof(from), "%s\\%s", src, rel);
        mkdirs(rel);
        const int is_launcher = !_stricmp(rel, "The 3rd Birthday.exe");
        if (!_stricmp(rel, self_name)) {            /* this launcher: running, so rename it out of the way */
            char old[MAX_PATH + 8]; snprintf(old, sizeof(old), "%s.old", self);
            DeleteFileA(old);
            if (!MoveFileExA(self, old, MOVEFILE_REPLACE_EXISTING)) { free(l.name); upd_fail("Could not move the old launcher aside%s.", ""); return 0; }
        }
        if (!MoveFileExA(from, rel, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            upd_fail("Could not install %s. Download the update from the Releases page instead.", rel); free(l.name); return 0;
        }
        if (is_launcher) GetFullPathNameA(rel, sizeof(s_restart), s_restart, NULL);
    }
    free(l.name);
    if (!s_restart[0]) snprintf(s_restart, sizeof(s_restart), "%s", self);
    return 1;
}

static DWORD WINAPI upd_thread(void *arg) {
    (void)arg;
    s_upd_err[0] = 0;
    rm_tree(UPD_DIR);
    CreateDirectoryA(UPD_DIR, NULL);
    const char *part = UPD_DIR "\\package.zip.part", *zip = UPD_DIR "\\package.zip";
    FILE *o = fopen(part, "wb");
    if (!o) { upd_fail("Can't write in this folder. Move the game folder somewhere you can write (like Documents), "
                       "or download the update from the Releases page%s.", ""); PostMessageA(s_win, WM_APP_UPD, (WPARAM)-1, 0); return 0; }
    int ok = 0;
    HINTERNET ses = WinHttpOpen(L"ThirdBirthdayPC-Launcher/" SR_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses) {
        WinHttpSetTimeouts(ses, 10000, 10000, 15000, 30000);
        HINTERNET con, req = http_get(ses, s_dl_url, &con, L"Accept: application/octet-stream\r\n");
        if (req) {
            long long total = s_dl_size;
            { wchar_t b[32]; DWORD sz = sizeof(b);
              if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, NULL, b, &sz, NULL)) total = _wtoi64(b); }
            static char buf[1 << 16]; DWORD n = 0; long long got = 0; int last = -1;
            ok = 1;
            while (!s_upd_cancel) {
                if (!WinHttpReadData(req, buf, sizeof(buf), &n)) { ok = 0; upd_fail("The download stopped%s. Try again.", ""); break; }
                if (!n) break;
                if (fwrite(buf, 1, n, o) != n) { ok = 0; upd_fail("Could not write the download%s (disk full?).", ""); break; }
                got += n;
                const int pct = total > 0 ? (int)(got * 100 / total) : 0;
                if (pct != last) { last = pct; PostMessageA(s_win, WM_APP_UPD, (WPARAM)(pct > 100 ? 100 : pct), 0); }
            }
            if (s_upd_cancel) ok = 0;
            if (ok && total > 0 && got != total) { ok = 0; upd_fail("The download was cut short%s. Try again.", ""); }
            WinHttpCloseHandle(req);
        }
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
    } else upd_fail("Could not start the download%s.", "");
    fclose(o);
    if (ok) ok = MoveFileExA(part, zip, MOVEFILE_REPLACE_EXISTING);
    if (ok && !s_upd_cancel) {
        PostMessageA(s_win, WM_APP_UPD, 200, 0);
        ok = unzip_to(zip, UPD_DIR "\\new");
    }
    if (ok && !s_upd_cancel) ok = install_from(UPD_DIR "\\new");
    else if (s_upd_cancel) ok = 0;
    PostMessageA(s_win, WM_APP_UPD, ok ? 300 : (WPARAM)-1, 0);
    return 0;
}

static void update_start(int ask) {
    if (s_updating || s_preparing || !s_dl_url[0]) return;
    if (ask) {
        char q[400];
        snprintf(q, sizeof(q), "Download %s (%.0f MB) from GitHub and install it in this folder?\n\n"
                 "Your saves, settings, texture packs and patches stay as they are.\n"
                 "The launcher restarts when it is done.", s_latest, (double)s_dl_size / (1024.0 * 1024.0));
        if (MessageBoxA(s_win, q, "Update", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    }
    save_settings();
    s_updating = 1; s_upd_cancel = 0;
    EnableWindow(GetDlgItem(s_win, ID_PLAY), FALSE);
    EnableWindow(GetDlgItem(s_win, ID_UPDATE), FALSE);
    EnableWindow(GetDlgItem(s_win, ID_ISO_BROWSE), FALSE);
    SendMessageA(GetDlgItem(s_win, ID_PROGRESS), PBM_SETPOS, 0, 0);
    ShowWindow(GetDlgItem(s_win, ID_PROGRESS), SW_SHOW);
    SetWindowTextA(s_status, "Downloading the update...");
    HANDLE t = CreateThread(NULL, 0, upd_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else { s_updating = 0; upd_fail("Could not start the download%s.", ""); PostMessageA(s_win, WM_APP_UPD, (WPARAM)-1, 0); }
}

/* the window procedure's WM_APP_UPD */
static void update_progress(int v) {
    char t[160];
    if (v >= 0 && v <= 100) {
        SendMessageA(GetDlgItem(s_win, ID_PROGRESS), PBM_SETPOS, (WPARAM)v, 0);
        snprintf(t, sizeof(t), "Downloading %s: %d%%", s_latest, v); SetWindowTextA(s_status, t); return;
    }
    if (v == 200) { SetWindowTextA(s_status, "Unpacking the update..."); return; }
    if (v == 201) { SetWindowTextA(s_status, "Installing the update..."); return; }
    if (v == 300) {   /* start the new launcher; it cleans up */
        rm_tree(UPD_DIR);
        STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
        char cmd[MAX_PATH * 2 + 32]; snprintf(cmd, sizeof(cmd), "\"%s\" --updated %s", s_restart, SR_VERSION);
        if (CreateProcessA(s_restart, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            s_updating = 0;
            DestroyWindow(s_win);
            return;
        }
        s_updating = 0;
        MessageBoxA(s_win, "The update is installed. Start the launcher again.", "Update", MB_ICONINFORMATION);
        DestroyWindow(s_win);
        return;
    }
    s_updating = 0;                                  /* failed or stopped */
    ShowWindow(GetDlgItem(s_win, ID_PROGRESS), SW_HIDE);
    EnableWindow(GetDlgItem(s_win, ID_UPDATE), TRUE);
    EnableWindow(GetDlgItem(s_win, ID_ISO_BROWSE), TRUE);
    iso_show();
    play_button_text();
    rm_tree(UPD_DIR);
    if (s_upd_cancel) return;
    if (getenv("SR_UPDATE_AUTO")) {                 /* tests: no dialog, the reason in the status line */
        char t[700]; snprintf(t, sizeof(t), "The update failed: %s", s_upd_err[0] ? s_upd_err : "(no details)");
        SetWindowTextA(s_status, t); return;
    }
    SetWindowTextA(s_status, "The update failed - see the message.");
    char m[800]; snprintf(m, sizeof(m), "The update didn't finish.\n\n%s", s_upd_err[0] ? s_upd_err : "(no details)");
    MessageBoxA(s_win, m, "Update", MB_ICONERROR);
}

/* at start: the old launcher and the download folder from an update just made */
static char s_updated_from[32];
static void update_after_start(const char *cmdline) {
    const char *u = cmdline ? strstr(cmdline, "--updated ") : NULL;
    if (u) {
        u += 10; int i = 0;
        while (u[i] && u[i] != ' ' && i < 31) { s_updated_from[i] = u[i]; i++; }
        s_updated_from[i] = 0;
    }
    char self[MAX_PATH], old[MAX_PATH + 8]; GetModuleFileNameA(NULL, self, sizeof(self));
    snprintf(old, sizeof(old), "%s.old", self);
    for (int t = 0; t < 25 && GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES; t++) {   /* the old one may still be closing */
        if (DeleteFileA(old)) break;
        Sleep(200);
    }
    if (GetFileAttributesA(UPD_DIR) != INVALID_FILE_ATTRIBUTES) rm_tree(UPD_DIR);
}
