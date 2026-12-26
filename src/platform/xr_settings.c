/* settings.ini (xr_settings.h). */
#include "xr_settings.h"
#include "xr_ini.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#define LOCK()   AcquireSRWLockExclusive(&s_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#else
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&s_lock)
#define UNLOCK() pthread_mutex_unlock(&s_lock)
#endif

#define NAME "settings.ini"
static const char kHeader[] =
    "# This game's settings, written by its menus and the launcher.\n"
    "# An environment variable wins over its setting.\n";

/* ---- paths, in UTF-8: a folder's name may have any character ---- */

#if defined(_WIN32)
static int widen(const char *s, wchar_t *w, int n)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) > 0;
}

static int narrow(const wchar_t *w, char *s, size_t n)
{
    if (n && WideCharToMultiByte(CP_UTF8, 0, w, -1, s, (int)n, NULL, NULL) > 0)
        return 1;
    if (n)
        s[0] = 0;
    return 0;
}
#endif

int xr_exe_dir(char *out, size_t n)
{
#if defined(_WIN32)
    wchar_t w[1024], *end;
    DWORD k = GetModuleFileNameW(NULL, w, 1024);

    if (k && k < 1024 && (end = wcsrchr(w, L'\\')) != NULL) {
        end[1] = 0;
        if (narrow(w, out, n))
            return 1;
    }
#endif
    if (n)
        out[0] = 0;
    return 0;
}

int xr_env_path(const char *name, char *out, size_t n)
{
#if defined(_WIN32)
    wchar_t w[64];
    const wchar_t *v = widen(name, w, 64) ? _wgetenv(w) : NULL;

    if (v && *v)
        return narrow(v, out, n);
#else
    const char *v = getenv(name);

    if (v && *v && strlen(v) < n) {
        memcpy(out, v, strlen(v) + 1);
        return 1;
    }
#endif
    if (n)
        out[0] = 0;
    return 0;
}

FILE *xr_fopen(const char *path, const char *mode)
{
#if defined(_WIN32)
    wchar_t w[1100], m[8];

    return widen(path, w, 1100) && widen(mode, m, 8) ? _wfopen(w, m) : NULL;
#else
    return fopen(path, mode);
#endif
}

int xr_replace(const char *from, const char *to)
{
#if defined(_WIN32)
    wchar_t f[1100], t[1100];

    return widen(from, f, 1100) && widen(to, t, 1100)
           && MoveFileExW(f, t, MOVEFILE_REPLACE_EXISTING);
#else
    return rename(from, to) == 0;
#endif
}

int xr_remove(const char *path)
{
#if defined(_WIN32)
    wchar_t w[1100];

    return widen(path, w, 1100) && _wremove(w) == 0;
#else
    return remove(path) == 0;
#endif
}

int xr_folder_make(const char *path)
{
#if defined(_WIN32)
    wchar_t w[1100];
    DWORD is;

    if (!widen(path, w, 1100))
        return 0;
    if (CreateDirectoryW(w, NULL))
        return 1;
    is = GetFileAttributesW(w);
    return is != INVALID_FILE_ATTRIBUTES && (is & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;

    return mkdir(path, 0777) == 0 || (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
#endif
}

void xr_folder_list(const char *path, void (*file)(const char *name, void *arg), void *arg)
{
#if defined(_WIN32)
    WIN32_FIND_DATAW d;
    wchar_t w[1100];
    char name[3 * MAX_PATH + 1];
    HANDLE h;

    if (!widen(path, w, 1099))
        return;
    wcscat(w, L"*");
    h = FindFirstFileW(w, &d);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            && narrow(d.cFileName, name, sizeof name))
            file(name, arg);
    } while (FindNextFileW(h, &d));
    FindClose(h);
#else
    DIR *d = opendir(path);
    struct dirent *e;
    struct stat st;
    char full[2048];

    while (d && (e = readdir(d)) != NULL)
        if (snprintf(full, sizeof full, "%s%s", path, e->d_name) < (int)sizeof full
            && stat(full, &st) == 0 && S_ISREG(st.st_mode))
            file(e->d_name, arg);
    if (d)
        closedir(d);
#endif
}

static XrIni s_ini;
static char s_path[1024], s_dir[1024];  /* s_dir: beside the executable, or "" */
static int s_read;

static char *read_text(const char *path)
{
    FILE *f = path[0] ? xr_fopen(path, "rb") : NULL;
    char *text = NULL;
    long n;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0
        && (text = malloc((size_t)n + 1)) != NULL)
        text[fread(text, 1, (size_t)n, f)] = 0;
    fclose(f);
    return text;
}

/* Whole, or the old one stays: written beside it, then moved over it. */
static int write_text(const char *path, const char *text)
{
    char part[1040];
    FILE *f;
    int ok;

    snprintf(part, sizeof part, "%s.new", path);
    if (!(f = xr_fopen(part, "wb")))
        return 0;
    ok = fputs(text, f) >= 0;
    ok = !fclose(f) && ok;
    if (ok && xr_replace(part, path))
        return 1;
    xr_remove(part);
    return 0;
}

static int write_locked(void)
{
    const char *head = s_ini.lines && s_ini.line[0][0] == '#' ? "" : kHeader;
    char *text;
    int ok = 0;

    if (!s_path[0])
        return 1;
    if ((text = xr_ini_text(&s_ini)) != NULL) {
        size_t n = strlen(head);
        char *whole = malloc(n + strlen(text) + 1);

        if (whole) {
            memcpy(whole, head, n);
            strcpy(whole + n, text);
            ok = write_text(s_path, whole);
            free(whole);
        }
        free(text);
    }
    if (!ok) {
        static int said;

        if (!said++)
            fprintf(stderr, "[SETTINGS] cannot write %s\n", s_path);
    }
    return ok;
}

/* ---- the files before it, moved in once ---- */

static int old_file(const char *name, XrIni *ini, char *path, size_t n)
{
    char *text;

    snprintf(path, n, "%s%s", s_dir, name);
    if (!(text = read_text(path)))
        return 0;
    xr_ini_parse(ini, text);
    free(text);
    return 1;
}

static void move_in(const char *name, const char *section, const char *const *rename)
{
    char path[1040], key[64];
    const char *value;
    XrIni old;
    int i, r;

    if (!old_file(name, &old, path, sizeof path))
        return;
    for (i = 0; i < old.lines; i++) {
        if (!xr_ini_split(old.line[i], key, sizeof key, &value))
            continue;
        for (r = 0; rename && rename[r] && strcmp(rename[r], key); r += 3)
            ;
        if (!rename)
            xr_ini_set(&s_ini, section, key, value);
        else if (rename[r])
            xr_ini_set(&s_ini, rename[r + 1], rename[r + 2], value);
    }
    xr_ini_free(&old);
}

static void move_in_old_files(void)
{
    /* launcher.ini's switches: name, then where each goes. Its sound= is left out:
     * 5.1 there was the default and never reached the title, [sound] output's does. */
    static const char *const kLauncher[] = {
        "keyboard", "input", "keyboard",
        "rumble", "input", "rumble",
        NULL };
    static const char *const kOld[] = { "nv2a.ini", "launcher.ini", "mkb.ini" };
    char path[1040];
    FILE *f;
    int i, any = 0;

    for (i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s%s", s_dir, kOld[i]);
        if ((f = xr_fopen(path, "rb")) != NULL) {
            fclose(f);
            any = 1;
        }
    }
    if (!any)
        return;
    move_in("nv2a.ini", "video", NULL);
    move_in("launcher.ini", NULL, kLauncher);
    move_in("mkb.ini", "mouse", NULL);
    if (!write_locked())
        return;
    for (i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s%s", s_dir, kOld[i]);
        xr_remove(path);
    }
    fprintf(stderr, "[SETTINGS] nv2a.ini, launcher.ini and mkb.ini moved into %s\n", s_path);
}

/* ---- reading it ---- */

static void read_locked(void)
{
    char e[1024];
    int given = xr_env_path("RECOMP_SETTINGS", e, sizeof e);
    char *text;

    xr_ini_free(&s_ini);
    s_dir[0] = 0;
    if (given && strcmp(e, "0") == 0) {
        s_path[0] = 0;
    } else if (given) {
        snprintf(s_path, sizeof s_path, "%s", e);
    } else {
        xr_exe_dir(s_dir, sizeof s_dir - sizeof NAME);
        snprintf(s_path, sizeof s_path, "%s%s", s_dir, NAME);
    }
    if ((text = read_text(s_path)) != NULL) {
        xr_ini_parse(&s_ini, text);
        free(text);
    } else if (s_path[0] && !given) {
        move_in_old_files();
    }
    s_read = 1;
}

static void need(void)
{
    if (!s_read)
        read_locked();
}

void xr_settings_read(void)
{
    LOCK();
    need();
    UNLOCK();
}

const char *xr_settings_path(void)
{
    xr_settings_read();
    return s_path;
}

void xr_settings_use(const char *path)
{
    char *text;

    LOCK();
    xr_ini_free(&s_ini);
    snprintf(s_path, sizeof s_path, "%s", path ? path : "");
    if ((text = read_text(s_path)) != NULL) {
        xr_ini_parse(&s_ini, text);
        free(text);
    }
    s_read = 1;
    UNLOCK();
}

int xr_settings_has(const char *section)
{
    int has;

    LOCK();
    need();
    has = xr_ini_has(&s_ini, section);
    UNLOCK();
    return has;
}

int xr_setting_get(const char *section, const char *name, char *out, size_t n)
{
    const char *value;

    LOCK();
    need();
    value = xr_ini_get(&s_ini, section, name);
    if (value && n)
        snprintf(out, n, "%s", value);
    UNLOCK();
    return value != NULL;
}

static int word_of(const char *s, const char *const *words)
{
    int i;

    for (i = 0; s && words[i]; i++)
        if (strcmp(s, words[i]) == 0)
            return i;
    return -1;
}

int xr_setting_word(const char *section, const char *name, const char *env,
                    const char *const *words, int def)
{
    static const char *said[16];
    const char *e = env ? getenv(env) : NULL;
    char value[64];
    int i, v = word_of(e, words);

    if (v >= 0)
        return v;
    if (e && *e) {
        LOCK();
        for (i = 0; i < 16 && said[i] && strcmp(said[i], env); i++)
            ;
        if (i < 16 && !said[i]) {
            said[i] = env;
            fprintf(stderr, "[SETTINGS] %s=%s ignored: it takes", env, e);
            for (v = 0; words[v]; v++)
                fprintf(stderr, " %s", words[v]);
            fputc('\n', stderr);
        }
        UNLOCK();
    }
    v = xr_setting_get(section, name, value, sizeof value) ? word_of(value, words) : -1;
    return v >= 0 ? v : def;
}

void xr_settings_set(const char *section, const char *name, const char *value)
{
    LOCK();
    need();
    xr_ini_set(&s_ini, section, name, value);
    UNLOCK();
}

int xr_settings_write(void)
{
    int ok;

    LOCK();
    need();
    ok = write_locked();
    UNLOCK();
    return ok;
}
