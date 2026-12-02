// Harissa64 - a newer release on GitHub, and its installation (see
// xb_update.h; after HarissaDC's xb_update.cpp, same author).
//
// The check asks GitHub's API for the latest release
// (GET /repos/kernel64/Harissa64/releases/latest: the newest one that is not
// a pre-release): its version (tag_name) and its zip asset's address, size
// and SHA-256 ("digest", computed by GitHub when the file was uploaded). When
// the API does not answer (it allows 60 requests an hour per address), the
// version is taken from the redirect of github.com/.../releases/latest as
// before (its Location header; the page itself is never downloaded), and
// only the news is shown.
//
// The install downloads the zip, checks its size and SHA-256 against the
// API's (xb_net.h: TLS certificates are not checked on the console, so the
// hash catches a damaged or cut download, not a forged answer), takes
// Harissa64\default.xex and Harissa64\cheats\mupencheat.txt out of it into
// game:\update (core/cart/h64_zip: CRC checked), and only then replaces
// game:\default.xex (kept as default_previous.xex) and the cheat database.
// Any failure before the swap leaves the install as it was; a failed swap
// puts the old default.xex back.

#include <xtl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../core/cart/h64_zip.h"
#include "../../core/common/h64_log.h"
#include "xb_net.h"
#include "xb_update.h"

#define UPDATE_HOST "github.com"
#define UPDATE_PATH "/kernel64/Harissa64/releases/latest"
#define UPDATE_API_HOST "api.github.com"
#define UPDATE_API_PATH "/repos/kernel64/Harissa64/releases/latest"

#define UPDATE_DIR "game:\\update"
#define INSTALL_XEX "game:\\default.xex"
#define PREVIOUS_XEX "game:\\default_previous.xex"
#define NEW_XEX UPDATE_DIR "\\default.xex"
#define NEW_CHEATS UPDATE_DIR "\\mupencheat.txt"
#define CHEATS_DIR "game:\\cheats"
#define CHEATS_FILE CHEATS_DIR "\\mupencheat.txt"
// In the release zip (build_release.ps1), below its top folder Harissa64\.
#define ZIP_XEX "default.xex"
#define ZIP_CHEATS "cheats/mupencheat.txt"

static volatile LONG s_started, s_found;
static char s_current[32], s_latest[32];
static HANDLE s_thread;

// The release found (filled by the check thread before s_found is set).
static char s_url[384], s_sha[65];
static u32 s_size;
static int s_installable;

// "v2.0.1", "2.0.2-dev" -> 2, 0, 1 (missing parts 0).
static void parse_version(const char *s, int v[3])
{
    int i;
    if (*s == 'v' || *s == 'V') s++;
    for (i = 0; i < 3; i++)
    {
        v[i] = atoi(s);
        while (*s >= '0' && *s <= '9') s++;
        if (*s == '.') s++;
    }
}

static int newer(const char *latest, const char *current)
{
    int a[3], b[3], i;
    parse_version(latest, a);
    parse_version(current, b);
    for (i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] > b[i];
    return 0;
}

// Fills `version` from the Location header of the redirect; 0 on failure.
static int fetch_latest(char *version, size_t size)
{
    char loc[512];
    const char *p, *e;
    int status = NetGet(UPDATE_HOST, UPDATE_PATH, 0, NULL, NULL, 0, loc, sizeof(loc));
    if (!status) return 0;
    // "Location: https://github.com/kernel64/Harissa64/releases/tag/v2.0.1"
    p = strstr(loc, "/releases/tag/");
    if (p)
    {
        p += 14;
        for (e = p; *e && *e != '"' && *e != '/'; e++) ;
        if (e > p && (size_t)(e - p) < size)
        {
            memcpy(version, p, e - p);
            version[e - p] = 0;
            if (*version == 'v' || *version == 'V') memmove(version, version + 1, strlen(version));
            if (version[0] >= '0' && version[0] <= '9') return 1;
        }
    }
    H64_INFO("[update] no release in the answer (status %d, %.60s)", status, loc);
    return 0;
}

// The string value of "key" at or after `from` (before `end` when given),
// copied to `out`; 0 if missing or too long. JSON escapes are not expected in
// the fields read here (versions, addresses, hex digests).
static int json_str(const char *from, const char *end, const char *key, char *out, size_t size)
{
    char pat[48];
    const char *p, *q;
    _snprintf(pat, sizeof(pat) - 1, "\"%s\":", key);
    pat[sizeof(pat) - 1] = 0;
    p = strstr(from, pat);
    if (!p || (end && p >= end)) return 0;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    q = strchr(++p, '"');
    if (!q || (size_t)(q - p) >= size) return 0;
    memcpy(out, p, q - p);
    out[q - p] = 0;
    return 1;
}

// The last "key" between `after` and `before`; NULL if none.
static const char *json_last(const char *after, const char *before, const char *key)
{
    char pat[48];
    const char *p, *last = NULL;
    _snprintf(pat, sizeof(pat) - 1, "\"%s\":", key);
    pat[sizeof(pat) - 1] = 0;
    for (p = strstr(after, pat); p && p < before; p = strstr(p + 1, pat)) last = p;
    return last;
}

// The latest release from the API: its version, and its zip's address, size
// and SHA-256 (installable). Returns 0 when the API gave no version.
static int fetch_api(char *version, size_t size)
{
    u8 *body = NULL;
    u32 len = 0;
    const char *text, *assets, *p;
    int status = NetGet(UPDATE_API_HOST, UPDATE_API_PATH, 1, &body, &len, 1u << 20, NULL, 0);
    if (status != 200 || !body)
    {
        H64_INFO("[update] the release API did not answer (status %d)", status);
        free(body);
        return 0;
    }
    text = (const char *)body;
    if (!json_str(text, NULL, "tag_name", version, size))
    {
        free(body);
        return 0;
    }
    if (*version == 'v' || *version == 'V') memmove(version, version + 1, strlen(version));
    // Each asset's fields end with "browser_download_url"; its "size" and
    // "digest" come before it (after the previous asset's address).
    assets = strstr(text, "\"assets\":");
    for (p = assets ? strstr(assets, "\"browser_download_url\":") : NULL; p; p = strstr(p + 1, "\"browser_download_url\":"))
    {
        char url[sizeof(s_url)], digest[80];
        const char *sz, *dg;
        size_t n;
        if (!json_str(p, NULL, "browser_download_url", url, sizeof(url))) continue;
        n = strlen(url);
        if (n < 4 || _stricmp(url + n - 4, ".zip") || strncmp(url, "https://github.com/", 19)) continue;
        sz = json_last(assets, p, "size");
        dg = json_last(assets, p, "digest");
        if (!sz || !dg || !json_str(dg, p, "digest", digest, sizeof(digest)) || strncmp(digest, "sha256:", 7) || strlen(digest + 7) != 64)
        {
            H64_INFO("[update] %s: no size or SHA-256 given: not installable from here", url);
            break;
        }
        s_size = (u32)strtoul(sz + 7, NULL, 10);
        strcpy(s_url, url);
        strcpy(s_sha, digest + 7);
        _strlwr(s_sha);
        s_installable = s_size > 0;
        break;
    }
    free(body);
    return 1;
}

static DWORD WINAPI update_thread(LPVOID)
{
    char latest[32];
    DWORD t0 = GetTickCount();
    if (!NetStart(0)) return 0;
    if (!fetch_api(latest, sizeof(latest)) && !fetch_latest(latest, sizeof(latest))) return 0;
    H64_INFO("[update] latest release %s, running %s (%u ms)%s", latest, s_current, (unsigned)(GetTickCount() - t0),
             s_installable ? ", installable" : "");
    if (newer(latest, s_current))
    {
        strncpy(s_latest, latest, sizeof(s_latest) - 1);
        InterlockedExchange(&s_found, 1);
    }
    return 0;
}

void UpdateCheckStart(const char *current)
{
    if (InterlockedExchange(&s_started, 1)) return;
    strncpy(s_current, current, sizeof(s_current) - 1);
    // A big stack for the TLS handshake (RSA/ECDHE); hardware thread 3, away
    // from the CPU (0) and graphics (2, 5) threads.
    s_thread = CreateThread(NULL, 256 * 1024, update_thread, NULL, CREATE_SUSPENDED, NULL);
    if (!s_thread) return;
    XSetThreadProcessor(s_thread, 3);
    SetThreadPriority(s_thread, THREAD_PRIORITY_BELOW_NORMAL);
    ResumeThread(s_thread);
}

int UpdateCheckTake(char *version, size_t size, int *installable)
{
    if (!InterlockedExchange(&s_found, 0)) return 0;
    strncpy(version, s_latest, size - 1);
    version[size - 1] = 0;
    *installable = s_installable;
    return 1;
}

// ---- Installation ----
static volatile LONG s_stage, s_cancel;
static volatile u64 s_done, s_total;
static char s_error[128];
static HANDLE s_install;

static void set_stage(int stage, u64 total)
{
    s_done = 0;
    s_total = total;
    InterlockedExchange(&s_stage, stage);
}

static int fail(const char *why)
{
    strncpy(s_error, why, sizeof(s_error) - 1);
    H64_ERROR("[update] %s", why);
    InterlockedExchange(&s_stage, UPDATE_FAILED);
    return 0;
}

static int net_progress(void *, u32 done, u32 total)
{
    s_done = done;
    if (total) s_total = total;
    return s_cancel ? 1 : 0;
}

static int exists(const char *path)
{
    return GetFileAttributesA(path) != (DWORD)-1;   // INVALID_FILE_ATTRIBUTES (not in the XDK headers)
}

static u64 file_size(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return 0;
    return ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

// Deletes the files of the update folder except `keep` (NULL: all of them,
// then the folder). Only files are written there.
static void clean_update_dir(const char *keep)
{
    WIN32_FIND_DATAA fd;
    char path[MAX_PATH];
    HANDLE h = FindFirstFileA(UPDATE_DIR "\\*", &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            _snprintf(path, sizeof(path) - 1, UPDATE_DIR "\\%s", fd.cFileName);
            path[sizeof(path) - 1] = 0;
            if (keep && !_stricmp(path, keep)) continue;
            DeleteFileA(path);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!keep) RemoveDirectoryA(UPDATE_DIR);
}

// An Xbox 360 executable: "XEX2" at its start, at least 1 MB.
static int looks_like_xex(const char *path)
{
    FILE *f = fopen(path, "rb");
    char magic[4];
    int ok = f && fread(magic, 1, 4, f) == 4 && !memcmp(magic, "XEX2", 4);
    if (f) fclose(f);
    return ok && file_size(path) >= (1u << 20);
}

// ---- The two files out of the zip ----
struct ZipWant
{
    H64ZipEntry xex, cheats;
    int haveXex, haveCheats;
};

static u32 zip_file_read(void *user, u32 offset, void *buf, u32 len)
{
    FILE *f = (FILE *)user;
    if (fseek(f, (long)offset, SEEK_SET)) return 0;
    return (u32)fread(buf, 1, len, f);
}

// An entry's name below the zip's top folder ("Harissa64\default.xex" ->
// "default.xex"), lower case, with '/' separators.
static void zip_rel_name(const char *name, char *out, size_t size)
{
    size_t i;
    const char *s = name;
    if (!_strnicmp(s, "Harissa64/", 10) || !_strnicmp(s, "Harissa64\\", 10)) s += 10;
    for (i = 0; s[i] && i + 1 < size; i++)
    {
        char ch = s[i] == '\\' ? '/' : s[i];
        out[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
    }
    out[i] = 0;
}

static int zip_pick(void *user, const H64ZipEntry *e)
{
    ZipWant *w = (ZipWant *)user;
    char rel[256];
    zip_rel_name(e->name, rel, sizeof(rel));
    if (!strcmp(rel, ZIP_XEX)) { w->xex = *e; w->haveXex = 1; }
    else if (!strcmp(rel, ZIP_CHEATS)) { w->cheats = *e; w->haveCheats = 1; }
    return 0;
}

// Inflates `e` into `path`. Returns 1, or 0 with `err` filled.
static int zip_save(const H64ZipReader *r, const H64ZipEntry *e, const char *path, char *err, size_t errSize)
{
    u8 *buf = (u8 *)malloc(e->size ? e->size : 1);
    FILE *f;
    int ok;
    if (!buf)
    {
        _snprintf(err, errSize - 1, "not enough memory to unpack %s (%u bytes)", e->name, e->size);
        return 0;
    }
    if (h64_zip_extract(r, e, buf, e->size) != 0)
    {
        free(buf);
        _snprintf(err, errSize - 1, "cannot unpack %s (damaged)", e->name);
        return 0;
    }
    f = fopen(path, "wb");
    ok = f && fwrite(buf, 1, e->size, f) == e->size;
    if (f && fclose(f)) ok = 0;
    free(buf);
    if (!ok)
    {
        DeleteFileA(path);
        _snprintf(err, errSize - 1, "cannot write %s", path);
        return 0;
    }
    return 1;
}

static int extract_release(const char *zip, int *haveCheats, char *err, size_t errSize)
{
    FILE *f = fopen(zip, "rb");
    H64ZipReader r;
    ZipWant w;
    int ok = 0;
    memset(&w, 0, sizeof(w));
    err[0] = 0;
    if (!f)
    {
        _snprintf(err, errSize - 1, "cannot open the download");
        return 0;
    }
    r.user = f;
    r.size = (u32)file_size(zip);
    r.read = zip_file_read;
    if (h64_zip_each(&r, zip_pick, &w) < 0) _snprintf(err, errSize - 1, "the download is not a zip");
    else if (!w.haveXex) _snprintf(err, errSize - 1, "no Harissa64\\default.xex in the release");
    else if (zip_save(&r, &w.xex, NEW_XEX, err, errSize))
    {
        ok = 1;
        *haveCheats = w.haveCheats && zip_save(&r, &w.cheats, NEW_CHEATS, err, errSize);
        if (w.haveCheats && !*haveCheats) H64_WARN("[update] %s: the cheat database stays as it is", err);
        err[0] = 0;
    }
    fclose(f);
    err[errSize - 1] = 0;
    return ok;
}

static DWORD WINAPI install_thread(LPVOID)
{
    char zip[96], hex[65], err[128];
    int r, haveCheats = 0;
    _snprintf(zip, sizeof(zip) - 1, UPDATE_DIR "\\Harissa64-%s.zip", s_latest);
    zip[sizeof(zip) - 1] = 0;
    // The running copy must be game:\default.xex (a release's name): a copy
    // under another name (a developer's) is left alone.
    if (!exists(INSTALL_XEX)) return fail("game:\\default.xex not found: this copy has another name");
    // The folder: a download of this version left by an earlier try is
    // resumed; anything else in it goes.
    CreateDirectoryA(UPDATE_DIR, NULL);
    clean_update_dir(zip);

    set_stage(UPDATE_DOWNLOAD, s_size);
    H64_INFO("[update] downloading %s (%u bytes)", s_url, s_size);
    r = NetDownload(s_url, zip, s_size, net_progress, NULL);
    if (r < 0 || s_cancel)
    {
        H64_INFO("[update] download stopped by the player");
        InterlockedExchange(&s_stage, UPDATE_CANCELLED);   // the part downloaded stays for the next try
        return 0;
    }
    if (r == 0) return fail("the download failed");
    if (file_size(zip) != s_size)
    {
        DeleteFileA(zip);
        return fail("the download has the wrong size");
    }

    set_stage(UPDATE_VERIFY, s_size);
    if (NetSha256File(zip, hex, net_progress, NULL) != 1) return fail("cannot read the download");
    if (strcmp(hex, s_sha))
    {
        H64_ERROR("[update] SHA-256 %s, expected %s", hex, s_sha);
        DeleteFileA(zip);
        return fail("the download is damaged (SHA-256)");
    }

    set_stage(UPDATE_EXTRACT, 0);
    if (!extract_release(zip, &haveCheats, err, sizeof(err)))
    {
        clean_update_dir(NULL);
        return fail(err);
    }
    if (!looks_like_xex(NEW_XEX))
    {
        clean_update_dir(NULL);
        return fail("the release's default.xex is not an Xbox 360 executable");
    }

    // The swap: only these files change.
    set_stage(UPDATE_INSTALL, 0);
    DeleteFileA(PREVIOUS_XEX);
    if (!MoveFileA(INSTALL_XEX, PREVIOUS_XEX))
    {
        _snprintf(err, sizeof(err) - 1, "cannot set the running default.xex aside (error %lu)", GetLastError());
        err[sizeof(err) - 1] = 0;
        clean_update_dir(NULL);
        return fail(err);
    }
    if (!MoveFileA(NEW_XEX, INSTALL_XEX))
    {
        _snprintf(err, sizeof(err) - 1, "cannot put the new default.xex in place (error %lu)", GetLastError());
        err[sizeof(err) - 1] = 0;
        MoveFileA(PREVIOUS_XEX, INSTALL_XEX);
        clean_update_dir(NULL);
        return fail(err);
    }
    if (haveCheats)
    {
        // The database the emulator reads; the player's own <game>.txt files stay.
        CreateDirectoryA(CHEATS_DIR, NULL);
        if (!CopyFileA(NEW_CHEATS, CHEATS_FILE, FALSE)) H64_WARN("[update] the cheat database was not replaced (error %lu)", GetLastError());
    }
    clean_update_dir(NULL);
    H64_INFO("[update] Harissa64 %s installed (the previous version kept as default_previous.xex)", s_latest);
    InterlockedExchange(&s_stage, UPDATE_DONE);
    return 0;
}

void UpdateInstallStart(void)
{
    if (!s_installable || s_install) return;
    s_cancel = 0;
    s_error[0] = 0;
    set_stage(UPDATE_DOWNLOAD, s_size);
    s_install = CreateThread(NULL, 256 * 1024, install_thread, NULL, CREATE_SUSPENDED, NULL);
    if (!s_install)
    {
        fail("cannot start the installer");
        return;
    }
    XSetThreadProcessor(s_install, 3);
    ResumeThread(s_install);
}

void UpdateInstallState(UpdateProgress *p)
{
    p->stage = (int)s_stage;
    p->done = s_done;
    p->total = s_total;
    strncpy(p->error, s_error, sizeof(p->error) - 1);
    p->error[sizeof(p->error) - 1] = 0;
}

void UpdateInstallCancel(void)
{
    InterlockedExchange(&s_cancel, 1);
}

void UpdateRestart(void)
{
    H64_WARN("[update] restarting into %s", INSTALL_XEX);   // a warning: written to the log at once
    XLaunchNewImage(INSTALL_XEX, 0);
}
