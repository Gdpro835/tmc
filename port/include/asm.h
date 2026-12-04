/*
 * port/include/asm.h
 *
 * Native-port shadow of include/asm.h.
 *
 * The original declares the ~57 C-visible functions that live in the
 * undecompiled ARM assembly (asm/src/*.s). Most are ported to C or stubbed
 * in port/asm_stubs.c. The only construct that needs redefinition here is
 * GetFuserIdAndFuserTextId: the original unpacks two 32-bit results from
 * GetFuserId via a function-pointer cast that relies on the ARM calling
 * convention (r0/r1). The native port calls an explicit helper returning
 * the packed u64 instead.
 */
#ifndef PORT_ASM_H
#define PORT_ASM_H

#include_next "asm.h"

/* Packed fuser id + fuser text id, as the ARM routine returns in r0/r1. */
extern u64 Port_GetFuserIdAndText(struct Entity_* ent);

#undef GetFuserIdAndFuserTextId
#define GetFuserIdAndFuserTextId(ent) ((union SplitDWord)Port_GetFuserIdAndText(ent))

#endif // PORT_ASM_H
