// The part of <string.h> that zstd and decompress.c use; the module has no libc.
#pragma once

#include <stddef.h>

void* memcpy(void* dst, const void* src, size_t size);
void* memmove(void* dst, const void* src, size_t size);
void* memset(void* dst, int value, size_t size);
int memcmp(const void* a, const void* b, size_t size);
