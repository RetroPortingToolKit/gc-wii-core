/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Relocatable text publication, from gcnllr's function_publish_rel. The
 * loader validates its own container and fixups before committing the batch.
 * Entries, operand words and continuations belong to one live mapping. */
static bool function_module_available(GcnNativeMachine* m,const DrNativeRelCode* code,u32 address) {
    const u32 start=address-GC_RAM_BASE;
    if(!code->bias || *code->bias || address==code->canonical || !code->entries || !code->entry_count ||
       (start&3u) || start>=m->cpu->ram_size || code->size>m->cpu->ram_size-start ||
       (code->operand_count && (!code->operand_offsets || !code->operands)))return false;
    u32 last=0;
    for(size_t j=0;j<code->entry_count;++j) {
        const DrNativeEntry* entry=code->entries+j;
        const u32 offset=entry->address-code->canonical;
        if(!entry->run || (offset&3u) || offset>=code->size || (j && offset<=last) ||
           entry->size>code->size-offset || m->function_entries[(start+offset)/4u])return false;
        last=offset;
    }
    for(size_t j=0;j<code->operand_count;++j) {
        const u32 offset=code->operand_offsets[j];
        if((offset&3u) || offset>=code->size)return false;
    }
    return true;
}

static void function_publish_module(GcnNativeMachine* m,const DrNativeRelCode* code,u32 address,bool loading) {
    const u32 start=address-GC_RAM_BASE,bias=address-code->canonical;
    if(loading) {
        for(size_t j=0;j<code->operand_count;++j)
            code->operands[j]=dr_native_read_be(m->cpu->ram+start+code->operand_offsets[j],4);
        *code->bias=bias;
    } else *code->bias=0;
    for(size_t j=0;j<code->entry_count;++j) {
        const DrNativeEntry* entry=code->entries+j;
        m->function_entries[(start+entry->address-code->canonical)/4u]=loading ? entry->run : NULL;
        function_points_mark(m,entry->continuations,bias,loading);
    }
}
