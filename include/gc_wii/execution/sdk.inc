/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
enum {
    FUNCTION_EXTERNAL_VECTOR = 0x500u,
    FUNCTION_DECREMENTER_VECTOR = 0x900u,
    FUNCTION_OS_VECTOR_SIZE = 0x98u,
    FUNCTION_OS_CONTEXT_SIZE = 0x1c4u,
    FUNCTION_CHECKED_EXTERNAL = 1u,
    FUNCTION_CHECKED_DECREMENTER = 2u,
    FUNCTION_CHECKED_CACHE_SYNC = 4u,
    FUNCTION_CHECKED_FP = 8u,
    FUNCTION_FP_VECTOR = 0x800u,
    FUNCTION_FP_EXCEPTION = 7u,
};
