#ifndef VE_TLS_PB_VALIDATION_H
#define VE_TLS_PB_VALIDATION_H

#include <stddef.h>
#include <stdint.h>

/* Both functions return 1 for valid input, otherwise 0. On failure bad_offset,
 * when non-NULL, receives the input-relative start of the offending field; an
 * unclosed group reports its enclosing message boundary, and a count mismatch
 * reports size. On success it is set to 0. Unknown group nesting is limited
 * to 100. Neither function allocates.
 *
 * Validate a complete LogGroupList. A negative expected_logs requires at least
 * one Log. Each Log must specify Time, including an explicit zero. */
int ve_tls_pb_validate_batch(const unsigned char * data, size_t size,
    int32_t expected_logs, size_t * bad_offset);

/* Validate exactly one length-delimited LogGroup.logs field, including its tag. */
int ve_tls_pb_validate_entry(const unsigned char * data, size_t size,
    size_t * bad_offset);

#endif
