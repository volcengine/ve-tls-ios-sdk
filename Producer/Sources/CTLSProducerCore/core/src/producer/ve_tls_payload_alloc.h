#ifndef VE_TLS_PAYLOAD_ALLOC_H
#define VE_TLS_PAYLOAD_ALLOC_H

#include <stddef.h>

void * ve_tls_payload_malloc(size_t size);
void * ve_tls_payload_realloc(void * ptr, size_t size);
void ve_tls_payload_free(void * ptr);
size_t ve_tls_payload_alloc_size(const void * ptr);
void ve_tls_payload_trim_idle(void);

typedef struct {
    size_t active_blocks;
    size_t mapped_chunks; /* Slab chunks plus dedicated large mappings. */
    size_t mapped_bytes;
    size_t fallback_allocations;
} ve_tls_payload_stats;

/* Internal counters. Mapping totals are exact once allocator activity stops. */
void ve_tls_payload_alloc_stats(ve_tls_payload_stats * out);

#endif
