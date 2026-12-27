/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static void function_refresh_dol(GcnNativeMachine* m) {
    size_t invalid=0;
    for(size_t i=0;i<dr_native_dol_count;++i) {
        const DrNativeEntry* entry=dr_native_dol_entries+i;
        const u32 offset=entry->address-GC_RAM_BASE;
        const bool valid=function_code_matches(m,offset,entry->size,entry->digest);
        m->function_entries[offset/4u]=valid ? entry->run : NULL;
        if(!valid)function_enter_page(m,entry->address);
        invalid+=!valid;
    }
    m->function_invalid_entries=invalid;
}
