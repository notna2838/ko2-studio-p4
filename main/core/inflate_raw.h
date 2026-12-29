#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Inflate an RFC 1951 raw DEFLATE stream (ZIP method 8).
 * Returns 0 on success and updates *dest_len with actual decompressed length.
 * Returns non-zero error code on failure.
 */
int inflate_raw(uint8_t *dest, size_t *dest_len, const uint8_t *source, size_t source_len);

#ifdef __cplusplus
}
#endif
