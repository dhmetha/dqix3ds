/* SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104): checks the PC's commands to the console and
 * the builds it sends (net_3ds.c). */
#ifndef DQIX3DS_SHA256_H
#define DQIX3DS_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t length;      /* bytes hashed */
    uint8_t block[64];
    size_t used;          /* bytes waiting in block */
} Sha256;

void sha256_init(Sha256 *c);
void sha256_update(Sha256 *c, const void *data, size_t size);
void sha256_final(Sha256 *c, uint8_t out[32]);

/* HMAC-SHA256 of the concatenation of `parts` (count of them, with their sizes). */
void hmac_sha256(const uint8_t *key, size_t key_size, const void *const *parts, const size_t *sizes, int count,
                 uint8_t out[32]);

#endif
