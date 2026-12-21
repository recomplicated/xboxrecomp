#include "kernel.h"
#include <stdio.h>
#include <stdlib.h>
/* This settings-only test must never dispatch guest code. */
void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }

static void set_env(const char *name, const char *value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* XC_AUDIO with the player's output and the word a test gives ("": none). */
static int check(const char *output, const char *word, ULONG want)
{
    ULONG value = 0xdeadbeef, type = 0, length = 0;
    NTSTATUS status;

    set_env("RECOMP_AUDIO_OUTPUT", output);
    set_env("RECOMP_AUDIO_SETTING", word);
    status = xbox_ExQueryNonVolatileSetting(XC_AUDIO, &type, &value, sizeof value, &length);
    if (!status && value == want && type == 4 && length == sizeof value)
        return 0;
    fprintf(stderr, "output=%s word=%s: status=%lx value=%lx (want %lx) type=%lu length=%lu\n",
            output, word, (unsigned long)status, (unsigned long)value, (unsigned long)want,
            (unsigned long)type, (unsigned long)length);
    return 1;
}

int main(void)
{
#if defined(_WIN32)
    const ULONG surround = 0x10002;     /* surround with Dolby Digital */
#else
    const ULONG surround = 0;           /* SDL2's output is stereo only */
#endif
    int bad = 0;

    set_env("RECOMP_SETTINGS", "0");
    bad += check("", "", 0);
    bad += check("stereo", "", 0);
    bad += check("5.1", "", surround);
    bad += check("stereo", "2", 2);
    bad += check("5.1", "0", 0);
    if (bad)
        return 1;
    puts("PASS: the title reads stereo, or surround with Dolby Digital in 5.1.");
    return 0;
}
