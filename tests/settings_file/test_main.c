/*
 * settings_file test: see CMakeLists.txt.
 */
#include "xr_ini.h"
#include "xr_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#endif

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    char s[256];
    snprintf(s, sizeof s, "%s=%s", name, value ? value : "");
    _putenv(s);
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

static char g_dir[1024];                /* beside the executable, as settings.ini is */

static const char *at(const char *name)
{
    static char path[4][1100];
    static int next;
    char *p = path[next++ & 3];

    snprintf(p, 1100, "%s%s", g_dir, name);
    return p;
}

static void put(const char *name, const char *text)
{
    FILE *f = fopen(at(name), "wb");

    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static char *got(const char *name)
{
    static char text[4096];
    FILE *f = fopen(at(name), "rb");

    if (!f)
        return NULL;
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    return text;
}

static int text_is(const XrIni *ini, const char *want)
{
    char *text = xr_ini_text(ini);
    int same = text && strcmp(text, want) == 0;

    if (!same)
        printf("text:\n%s---\nwanted:\n%s---\n", text ? text : "(none)", want);
    free(text);
    return same;
}

static void test_text(void)
{
    XrIni ini;

    /* Comments, blanks and unknown lines stay; spaces and \r are dropped. */
    xr_ini_parse(&ini, "# mine\r\n[video]\r\n scale = 3 \r\nodd line\r\n\r\n[sound]\nchannels=5.1\n");
    CHECK(!strcmp(xr_ini_get(&ini, "video", "scale"), "3"), "spaces around a value");
    CHECK(!xr_ini_get(&ini, "video", "channels"), "another section's name");
    CHECK(!xr_ini_get(&ini, "input", "keyboard") && !xr_ini_has(&ini, "input"), "no section");
    xr_ini_set(&ini, "video", "aspect", "4:3");         /* before the blank line */
    xr_ini_set(&ini, "video", "scale", "2");            /* in its place */
    xr_ini_set(&ini, "sound", "channels", NULL);        /* gone */
    xr_ini_set(&ini, "input", "keyboard", "on");        /* a new section, after a blank */
    xr_ini_set(&ini, "input", "missing", NULL);
    CHECK(text_is(&ini, "# mine\n[video]\nscale=2\nodd line\naspect=4:3\n\n[sound]\n\n"
                        "[input]\nkeyboard=on\n"), "kept around the changes");
    xr_ini_free(&ini);

    /* A name written twice: the first is the one read, and the one kept. */
    xr_ini_parse(&ini, "[video]\nscale=2\nx=1\nscale=4\n[sound]\nscale=5\n");
    CHECK(!strcmp(xr_ini_get(&ini, "video", "scale"), "2"), "the first");
    xr_ini_set(&ini, "video", "scale", "3");
    CHECK(text_is(&ini, "[video]\nscale=3\nx=1\n[sound]\nscale=5\n"), "one left");
    xr_ini_free(&ini);

    xr_ini_parse(&ini, NULL);
    xr_ini_set(&ini, "video", "scale", "3");
    CHECK(text_is(&ini, "[video]\nscale=3\n"), "from nothing");
    xr_ini_free(&ini);

    {
        char name[8];
        const char *value;

        CHECK(xr_ini_split(" sens = 1.5", name, sizeof name, &value)
              && !strcmp(name, "sens") && !strcmp(value, "1.5"), "split");
        CHECK(!xr_ini_split("# a=b", name, sizeof name, &value), "a comment");
        CHECK(!xr_ini_split("[a=b]", name, sizeof name, &value), "a section");
        CHECK(!xr_ini_split("=b", name, sizeof name, &value), "no name");
        CHECK(!xr_ini_split("much_too_long=b", name, sizeof name, &value), "a name too long");
    }
}

#if defined(_WIN32)
/* The files before it, once, at the first read; then gone. */
static void test_move_in(void)
{
    char *text;

    remove(at("settings.ini"));
    put("nv2a.ini", "# The renderer's settings.\nscale=3\nedge_smoothing=fxaa\n");
    put("launcher.ini", "# What the launcher passes.\nkeyboard=on\nsound=stereo\nrumble=console\n");
    put("mkb.ini", "sens = 1.5\ninvert_y=1\n");
    set_env("RECOMP_SETTINGS", NULL);
    CHECK(!strcmp(xr_settings_path(), at("settings.ini")), "beside the executable: %s",
          xr_settings_path());
    text = got("settings.ini");
    CHECK(text && !strcmp(strstr(text, "[video]"),
                          "[video]\nscale=3\nedge_smoothing=fxaa\n\n"
                          "[input]\nkeyboard=on\nrumble=console\n\n"
                          "[sound]\nchannels=stereo\n\n"
                          "[mouse]\nsens=1.5\ninvert_y=1\n"), "moved in: %s", text ? text : "none");
    CHECK(text && text[0] == '#', "a new file says what it is");
    CHECK(!got("nv2a.ini") && !got("launcher.ini") && !got("mkb.ini"), "the old files gone");
    remove(at("settings.ini"));
}
#endif

static void test_settings(void)
{
    static const char *const kOnOff[] = { "off", "on", NULL };
    char value[16];

    put("settings-test.ini", "[input]\nkeyboard=on\nrumble=sideways\n");
    xr_settings_use(at("settings-test.ini"));
    CHECK(xr_settings_has("input") && !xr_settings_has("video"), "sections");
    CHECK(xr_setting_get("input", "keyboard", value, sizeof value) && !strcmp(value, "on"), "get");
    CHECK(!xr_setting_get("input", "mouse", value, sizeof value), "not there");

    set_env("RECOMP_TEST_SWITCH", NULL);
    CHECK(xr_setting_word("input", "keyboard", "RECOMP_TEST_SWITCH", kOnOff, 0) == 1, "the file's");
    CHECK(xr_setting_word("input", "rumble", "RECOMP_TEST_SWITCH", kOnOff, 1) == 1,
          "the file's word unknown: the default");
    set_env("RECOMP_TEST_SWITCH", "off");
    CHECK(xr_setting_word("input", "keyboard", "RECOMP_TEST_SWITCH", kOnOff, 0) == 0,
          "the variable wins");
    set_env("RECOMP_TEST_SWITCH", "1");
    CHECK(xr_setting_word("input", "keyboard", "RECOMP_TEST_SWITCH", kOnOff, 0) == 1,
          "the variable's word unknown: the file's");

    xr_settings_set("video", "scale", "2");
    CHECK(xr_settings_write() && !strcmp(got("settings-test.ini"),
          "# This game's settings, written by its menus and the launcher.\n"
          "# An environment variable wins over its setting.\n"
          "[input]\nkeyboard=on\nrumble=sideways\n\n[video]\nscale=2\n"), "written: %s",
          got("settings-test.ini"));

    xr_settings_use(NULL);                              /* RECOMP_SETTINGS=0 */
    CHECK(!xr_settings_path()[0] && !xr_settings_has("input"), "no file");
    xr_settings_set("video", "scale", "4");
    CHECK(xr_settings_write() && strstr(got("settings-test.ini"), "scale=2"), "none written");
    remove(at("settings-test.ini"));
}

#if defined(_WIN32)
/* A folder whose name is outside the system's code page (Cyrillic here, on a
 * Western one): the file is still found, written and read. */
static void test_any_folder(void)
{
    static const wchar_t kName[] = L"\x0414\x0438\x043C\x0430";    /* Dima */
    wchar_t dir[1100], file[1200];
    char utf8[1200], back[1200], value[16];
    FILE *f;

    CHECK(xr_exe_dir(utf8, sizeof utf8) && !strcmp(utf8, g_dir), "the executable's folder: %s",
          utf8);
    MultiByteToWideChar(CP_UTF8, 0, g_dir, -1, dir, 1100);
    wcscat(dir, kName);
    CreateDirectoryW(dir, NULL);
    swprintf(file, 1200, L"%ls\\settings.ini", dir);
    WideCharToMultiByte(CP_UTF8, 0, file, -1, utf8, sizeof utf8, NULL, NULL);

    f = _wfopen(file, L"wb");
    CHECK(f != NULL, "made by hand");
    if (f) {
        fputs("[input]\nkeyboard=on\n", f);
        fclose(f);
    }
    xr_settings_use(utf8);
    CHECK(xr_setting_get("input", "keyboard", value, sizeof value) && !strcmp(value, "on"),
          "read there");
    xr_settings_set("sound", "channels", "stereo");
    CHECK(xr_settings_write(), "written there");
    xr_settings_use(utf8);
    CHECK(xr_setting_get("sound", "channels", value, sizeof value) && !strcmp(value, "stereo"),
          "and read back");

    _wputenv_s(L"RECOMP_TEST_PATH", file);
    CHECK(xr_env_path("RECOMP_TEST_PATH", back, sizeof back) && !strcmp(back, utf8),
          "a variable's path");
    _wputenv_s(L"RECOMP_TEST_PATH", L"");
    CHECK(!xr_env_path("RECOMP_TEST_PATH", back, sizeof back) && !back[0], "unset");

    xr_settings_use(NULL);
    CHECK(xr_remove(utf8) && !_wfopen(file, L"rb"), "removed");
    RemoveDirectoryW(dir);
}
#endif

int main(void)
{
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, g_dir, sizeof g_dir);
    char *end = n && n < sizeof g_dir ? strrchr(g_dir, '\\') : NULL;

    if (!end) {
        printf("FAIL: no folder for the executable\n");
        return 1;
    }
    end[1] = 0;
    test_move_in();                     /* first: the first read moves them in */
#endif
    test_text();
    test_settings();
#if defined(_WIN32)
    test_any_folder();
#endif
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
