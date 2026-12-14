// The part of <stdlib.h> that zstd uses; decompress.c defines it over qdb_alloc.
#pragma once

#include <stddef.h>

void* malloc(size_t size);
void* calloc(size_t count, size_t size);
void free(void* ptr);
