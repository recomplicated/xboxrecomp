/*
 * setjmp, longjmp and C++ exceptions of the title: guest jumps out of a
 * function, which the host's stack has to make too.
 */
#include "xbox_memory_layout.h"
#include "memory_layout_private.h"
#include "kernel.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* ---- C++ exceptions: the native half of a catch -----------------------
 *
 * A catch resumes mid-function in the frame that installed the handler, so
 * the native stack is unwound to it with longjmp. Each C++ EH function arms
 * a jmp_buf keyed by its fs:[0] node (recomp_cxx_eh_arm); recomp_cxx_throw
 * (kernel_bridge.c) longjmps there with the continuation in
 * g_cxx_eh_resume. Slots are per thread and re-armed on every entry; only
 * nodes on the live fs:[0] chain are looked up.
 */
#define RECOMP_CXX_EH_SLOTS 1024u

typedef struct {
    uint32_t node_va;
    jmp_buf  native;
} recomp_cxx_eh_slot;

static RECOMP_TLS recomp_cxx_eh_slot *s_eh;
RECOMP_TLS uint32_t g_cxx_eh_resume;

static recomp_cxx_eh_slot *cxx_eh_probe(uint32_t node_va, int create)
{
    uint32_t h, i;

    if (!s_eh) {
        if (!create)
            return NULL;
        s_eh = (recomp_cxx_eh_slot *)calloc(RECOMP_CXX_EH_SLOTS, sizeof *s_eh);
        if (!s_eh) {
            fprintf(stderr, "[CXX-EH] out of memory for the frame table\n");
            abort();
        }
    }
    h = ((node_va >> 2) * 2654435761u) >> 22;   /* 10 bits */
    for (i = 0; i < RECOMP_CXX_EH_SLOTS; i++) {
        recomp_cxx_eh_slot *s = &s_eh[(h + i) & (RECOMP_CXX_EH_SLOTS - 1)];
        if (s->node_va == node_va)
            return s;
        if (!s->node_va) {
            if (!create)
                return NULL;
            s->node_va = node_va;
            return s;
        }
    }
    if (!create)
        return NULL;
    {
        static int warned;
        if (!warned++) {
            fprintf(stderr, "[CXX-EH] frame table full; reusing slots\n");
            fflush(stderr);
        }
    }
    s_eh[h].node_va = node_va;
    return &s_eh[h];
}

jmp_buf *recomp_cxx_eh_arm(uint32_t node_va)
{
    return &cxx_eh_probe(node_va, 1)->native;
}

jmp_buf *recomp_cxx_eh_find(uint32_t node_va)
{
    recomp_cxx_eh_slot *s = cxx_eh_probe(node_va, 0);
    return s ? &s->native : NULL;
}

void recomp_cxx_eh_lost(uint32_t func_va, uint32_t resume_va)
{
    fprintf(stderr, "[CXX-EH] sub_%08X has no label for continuation 0x%08X;"
            " returning from it instead\n", func_va, resume_va);
    fflush(stderr);
}
