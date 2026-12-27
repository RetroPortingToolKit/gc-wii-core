/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static bool function_code_matches(GcnNativeMachine* m, u32 offset, u32 size, u64 expected) {
    const u8* bytes=function_ram(m,offset,size);
    if(!bytes)return false;
    u64 digest=0xcbf29ce484222325ull;
    for(u32 i=0;i<size;++i)digest=(digest^bytes[i])*0x100000001b3ull;
    return digest==expected;
}
