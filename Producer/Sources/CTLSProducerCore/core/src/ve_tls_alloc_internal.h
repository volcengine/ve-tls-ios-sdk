#ifndef VE_TLS_ALLOC_INTERNAL_H
#define VE_TLS_ALLOC_INTERNAL_H

#include "ve_tls_alloc.h"

/* Snapshot the matching heap callbacks and indicate whether the payload may
 * bypass them. A fallback block retains the free callback from this snapshot. */
int ve_tls_alloc_payload_snapshot(ve_tls_alloc_hooks * hooks);
void * ve_tls_alloc_payload_heap(const ve_tls_alloc_hooks * hooks, size_t size, int resize);

#endif
