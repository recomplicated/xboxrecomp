/* settings.ini's text (xr_ini.h). */
#include "xr_ini.h"

#include <stdlib.h>
#include <string.h>

static char *copy(const char *s, size_t n)
{
    char *c = malloc(n + 1);

    if (c) {
        memcpy(c, s, n);
        c[n] = 0;
    }
    return c;
}

/* Line at i, made from s (taken); dropped without memory. */
static void insert(XrIni *ini, int i, char *s)
{
    if (!s)
        return;
    if (ini->lines == ini->room) {
        int room = ini->room ? ini->room * 2 : 32;
        char **line = realloc(ini->line, (size_t)room * sizeof *line);

        if (!line) {
            free(s);
            return;
        }
        ini->line = line;
        ini->room = room;
    }
    memmove(&ini->line[i + 1], &ini->line[i], (size_t)(ini->lines - i) * sizeof *ini->line);
    ini->line[i] = s;
    ini->lines++;
}

void xr_ini_parse(XrIni *ini, const char *text)
{
    memset(ini, 0, sizeof *ini);
    while (text && *text) {
        size_t n = strcspn(text, "\n"), end = n;

        while (end && (text[end - 1] == '\r' || text[end - 1] == ' ' || text[end - 1] == '\t'))
            end--;
        insert(ini, ini->lines, copy(text, end));
        text += n + (text[n] == '\n');
    }
}

void xr_ini_free(XrIni *ini)
{
    while (ini->lines)
        free(ini->line[--ini->lines]);
    free(ini->line);
    memset(ini, 0, sizeof *ini);
}

static const char *skip(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

/* "[name]" (spaces allowed inside) is that section's header. */
static int header_is(const char *line, const char *section)
{
    size_t n = strlen(section);

    line = skip(line);
    if (*line != '[')
        return 0;
    line = skip(line + 1);
    return strncmp(line, section, n) == 0 && *skip(line + n) == ']';
}

static int is_header(const char *line) { return *skip(line) == '['; }

int xr_ini_split(const char *line, char *name, int n, const char **value)
{
    const char *eq = strchr(line, '='), *end;

    line = skip(line);
    if (!eq || *line == '#' || *line == ';' || *line == '[' || eq == line)
        return 0;
    for (end = eq; end > line && (end[-1] == ' ' || end[-1] == '\t'); end--)
        ;
    if (end - line >= n)
        return 0;
    memcpy(name, line, (size_t)(end - line));
    name[end - line] = 0;
    *value = skip(eq + 1);
    return 1;
}

/* The section's first line after its header, and its end; -1 without it. */
static int range(const XrIni *ini, const char *section, int *end)
{
    int i, start = -1;

    for (i = 0; i < ini->lines; i++)
        if (header_is(ini->line[i], section)) {
            start = i + 1;
            break;
        }
    for (i = start; start >= 0 && i < ini->lines && !is_header(ini->line[i]); i++)
        ;
    *end = i;
    return start;
}

static int find(const XrIni *ini, const char *section, const char *name, const char **value)
{
    char key[128];
    int i, end, start = range(ini, section, &end);

    for (i = start; start >= 0 && i < end; i++)
        if (xr_ini_split(ini->line[i], key, sizeof key, value) && strcmp(key, name) == 0)
            return i;
    return -1;
}

const char *xr_ini_get(const XrIni *ini, const char *section, const char *name)
{
    const char *value;

    return find(ini, section, name, &value) >= 0 ? value : NULL;
}

int xr_ini_has(const XrIni *ini, const char *section)
{
    int end;

    return range(ini, section, &end) >= 0;
}

static char *pair(const char *name, const char *value)
{
    size_t n = strlen(name), v = strlen(value);
    char *s = malloc(n + v + 2);

    if (s) {
        memcpy(s, name, n);
        s[n] = '=';
        memcpy(s + n + 1, value, v + 1);
    }
    return s;
}

static void drop(XrIni *ini, int i)
{
    free(ini->line[i]);
    memmove(&ini->line[i], &ini->line[i + 1], (size_t)(--ini->lines - i) * sizeof *ini->line);
}

static int is_name(const char *line, const char *name)
{
    char key[128];
    const char *value;

    return xr_ini_split(line, key, sizeof key, &value) && strcmp(key, name) == 0;
}

void xr_ini_set(XrIni *ini, const char *section, const char *name, const char *value)
{
    const char *was;
    char *line;
    int i = find(ini, section, name, &was), j, start, end;

    if (i >= 0) {
        start = range(ini, section, &end);
        for (j = end - 1; j > i; j--)   /* a name written twice: the first was the one read */
            if (is_name(ini->line[j], name))
                drop(ini, j);
        if (value && (line = pair(name, value)) != NULL) {
            free(ini->line[i]);
            ini->line[i] = line;
        } else {
            drop(ini, i);
        }
        return;
    }
    if (!value)
        return;
    start = range(ini, section, &end);
    if (start < 0) {
        size_t n = strlen(section);
        char *header = malloc(n + 3);

        if (ini->lines && *ini->line[ini->lines - 1])
            insert(ini, ini->lines, copy("", 0));      /* a blank line between sections */
        if (header) {
            header[0] = '[';
            memcpy(header + 1, section, n);
            memcpy(header + n + 1, "]", 2);
        }
        insert(ini, ini->lines, header);
        start = end = ini->lines;
    }
    while (end > start && !*ini->line[end - 1])         /* before the blank lines after it */
        end--;
    insert(ini, end, pair(name, value));
}

char *xr_ini_text(const XrIni *ini)
{
    size_t size = 1;
    char *text, *p;
    int i;

    for (i = 0; i < ini->lines; i++)
        size += strlen(ini->line[i]) + 1;
    if (!(p = text = malloc(size)))
        return NULL;
    for (i = 0; i < ini->lines; i++) {
        size_t n = strlen(ini->line[i]);

        memcpy(p, ini->line[i], n);
        p[n] = '\n';
        p += n + 1;
    }
    *p = 0;
    return text;
}
