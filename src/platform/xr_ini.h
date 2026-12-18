/*
 * settings.ini's text (xr_settings.h): name=value lines under [section] lines.
 * Every other line (a comment, a blank, one it does not know) is kept as it is,
 * so a file someone edited keeps their lines. Plain C on text in memory: the
 * runtime and the launcher both build it.
 */
#ifndef XR_INI_H
#define XR_INI_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XrIni {
    char **line;
    int lines, room;
} XrIni;

/* text NULL: none. Spaces around a name and its value, and \r, are dropped. */
void xr_ini_parse(XrIni *ini, const char *text);
void xr_ini_free(XrIni *ini);
/* Its value in that section; NULL if it is not there. */
const char *xr_ini_get(const XrIni *ini, const char *section, const char *name);
int xr_ini_has(const XrIni *ini, const char *section);
/* Changes it, or adds it at the end of its section (the section at the end of the
 * text); value NULL removes it. */
void xr_ini_set(XrIni *ini, const char *section, const char *name, const char *value);
/* A line's name (into name, n bytes) and value, if it is a name=value line; 0 if it
 * is not (a section, a comment, a blank). For going through a file's lines. */
int xr_ini_split(const char *line, char *name, int n, const char **value);
/* The whole text, lines ended with \n; malloc'd, NULL without memory. */
char *xr_ini_text(const XrIni *ini);

#ifdef __cplusplus
}
#endif

#endif
