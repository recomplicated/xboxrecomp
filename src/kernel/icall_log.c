/* What the generated code reports about calls that lead nowhere. */
#include "missing_calls.h"
#include "memory_layout_private.h"
#include "platform/host_log.h"
#include <stdio.h>

/* The last targets of indirect calls, latest first, without `va` itself. */
static void before(uint32_t va, char *out, size_t size)
{
    uint32_t at = g_icall_trace_idx;
    size_t n = 0;
    int k;

    out[0] = 0;
    for (k = 1; k <= 16 && n + 12 < size; k++) {
        uint32_t to = g_icall_trace[(at - (uint32_t)k) & 15];

        if (to && !(k == 1 && to == va))
            n += (size_t)snprintf(out + n, size - n, " %08X", (unsigned)to);
    }
}

/* recomp_types.h: an indirect call to an address in the code. */
void recomp_icall_fail_log(uint32_t va)
{
    char recent[200];

    before(va, recent, sizeof recent);
    xbox_MissingCall(va, "indirect call", recent);
}

/* The generated recomp_stubs_unresolved.c: a direct call or jump. */
void recomp_stub_reached(uint32_t va)
{
    char recent[200];

    before(va, recent, sizeof recent);
    xbox_MissingCall(va, "direct call", recent);
}

/* recomp_types.h: a null or wild function pointer. In the log only: some
 * titles make such calls at every start. */
void recomp_icall_not_code_log(uint32_t va)
{
    uint64_t calls = xbox_CountCall(va, 1);

    if (calls)
        xbox_HostLog("[ICALL] target 0x%08X is not code -- skipped %llu time(s)"
                     " (null or wild function pointer, at call #%llu)\n", (unsigned)va,
                     (unsigned long long)calls, (unsigned long long)g_icall_count);
}
