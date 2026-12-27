/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
/* SDK copies this stub to each vector. The exception number and the address
 * of its nonrecoverable handler vary between linked executables. The native
 * delivery below owns only recoverable exceptions; all other instructions,
 * including the context layout and handler-table dispatch, must match. */
static bool function_sdk_vector(GcnNativeMachine* m,u32 vector,u32 exception) {
    const u8* code=function_ram(m,vector,FUNCTION_OS_VECTOR_SIZE);
    if(!code || dr_native_read_be(code+0x68u,4)!=(0x38600000u|exception))return false;
    u64 digest=0xcbf29ce484222325ull;
    for(u32 i=0;i<FUNCTION_OS_VECTOR_SIZE;++i) {
        const bool operand=(i>=0x6au && i<0x6cu) || (i>=0x7au && i<0x7cu) ||
                           (i>=0x7eu && i<0x80u);
        digest=(digest^(operand ? 0u : code[i]))*0x100000001b3ull;
    }
    return digest==0x65096ac1e52e226cull;
}

static void function_verify_vector(DrNativeCpu* native, u32 pc, u32 vector, u32 size,
                                   u64 digest, u8 flag) {
    GcnNativeMachine* m=native->host;
    if(!(m->function_vectors&flag)) {
        const u32 exception=vector==FUNCTION_EXTERNAL_VECTOR ? 4u : 8u;
        const bool sdk=size==FUNCTION_OS_VECTOR_SIZE &&
            (vector==FUNCTION_EXTERNAL_VECTOR || vector==FUNCTION_DECREMENTER_VECTOR) &&
            function_sdk_vector(m,vector,exception);
        if(!sdk && !function_code_matches(m,vector,size,digest))function_fallback(native,pc,vector,DR_NATIVE_MISS_CODE);
        m->function_vectors|=flag;
    }
}
