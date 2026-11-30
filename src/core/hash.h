#ifndef RIME_CORE_HASH_H
#define RIME_CORE_HASH_H

#include <stddef.h>

#define RIME_SHA256_DIGEST_LEN	32
#define RIME_SHA256_HEX_LEN	64

int rime_sha256_buf(const void *data, size_t len,
		    char hex_out[RIME_SHA256_HEX_LEN + 1]);
int rime_sha256_file(const char *path,
		     char hex_out[RIME_SHA256_HEX_LEN + 1]);
int rime_sha256_verify_file(const char *path, const char *expected_hex);

#endif /* RIME_CORE_HASH_H */
