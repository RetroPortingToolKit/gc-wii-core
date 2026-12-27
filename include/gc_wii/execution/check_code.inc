/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static void function_check_code(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    const bool changed=m->function_code_dirty;
    function_refresh_entries(m);
    /* A changed caller may be suspended below an unchanged callee. Drop the
     * entire C stack once, then re-enter only verified bodies from dispatch. */
    if(changed)function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
    /* Services may observe an interior PC. Its containing DOL body must still
     * match; calls into REL bodies are guarded by their live linked catalog. */
    size_t low=0,high=dr_native_dol_count;
    while(low<high) {
        const size_t mid=low+(high-low)/2u;
        if(dr_native_dol_entries[mid].address<=pc)low=mid+1u;else high=mid;
    }
    if(low) {
        const DrNativeEntry* entry=dr_native_dol_entries+low-1u;
        if(pc-entry->address<entry->size && !m->function_entries[(entry->address-GC_RAM_BASE)/4u])
            function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
    }
}
