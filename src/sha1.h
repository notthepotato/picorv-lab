#ifndef PICORV_SHA1_H
#define PICORV_SHA1_H
#include <stddef.h>
#include <stdint.h>

void sha1(const void *data, size_t len, uint8_t out[20]);
/* out must hold 4*ceil(n/3)+1 bytes; returns length without the NUL. */
size_t base64_encode(const uint8_t *in, size_t n, char *out);

#endif
