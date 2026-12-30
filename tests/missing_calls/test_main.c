/* missing_calls.c: each address counted, and added once to the file. */
#include "missing_calls.h"
#include <stdio.h>
#include <string.h>

volatile uint32_t g_icall_trace[16];
volatile uint32_t g_icall_trace_idx;
volatile uint64_t g_icall_count;

void recomp_icall_fail_log(uint32_t va);
void recomp_stub_reached(uint32_t va);
void recomp_icall_not_code_log(uint32_t va);

static int s_failed;

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); s_failed = 1; } } while (0)

static void called(uint32_t va)
{
    g_icall_trace[g_icall_trace_idx++ & 15] = va;
}

int main(void)
{
    const char *path = xbox_MissingCallsFile();
    char text[8192] = "";
    MissingCall got[100];
    FILE *f;
    int i, lines = 0;

    CHECK(strstr(path, "missing-calls.txt") != NULL);
    remove(path);
    CHECK(xbox_MissingCalls(got, 100) == 0);
    called(0x00012340);
    called(0x0004B52D);
    for (i = 0; i < 25; i++)
        recomp_icall_fail_log(0x0004B52D);
    recomp_stub_reached(0x00130000);
    recomp_icall_not_code_log(0x27);            /* the log only */
    CHECK(xbox_MissingCalls(got, 100) == 2);
    CHECK(got[0].va == 0x0004B52D && got[0].calls == 25);
    CHECK(got[1].va == 0x00130000 && got[1].calls == 1);
    CHECK(xbox_MissingCalls(got, 1) == 1);

    f = fopen(path, "r");
    CHECK(f != NULL);
    if (f) {
        text[fread(text, 1, sizeof text - 1, f)] = 0;
        fclose(f);
    }
    for (i = 0; text[i]; i++)
        lines += text[i] == '\n';
    CHECK(lines == 2);
    CHECK(strstr(text, "0x0004B52D  indirect call, after 00012340\n") != NULL);
    CHECK(strstr(text, "0x00130000  direct call, after 0004B52D 00012340\n") != NULL);

    for (i = 0; i < 100; i++)                   /* more than it has room for */
        recomp_icall_fail_log(0x00200000u + (uint32_t)i);
    CHECK(xbox_MissingCalls(got, 100) == 64);
    remove(path);
    printf(s_failed ? "FAILED\n" : "ok\n");
    return s_failed;
}
