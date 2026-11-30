#ifndef RIME_FETCH_FETCH_H
#define RIME_FETCH_FETCH_H

#include "core/scope.h"

#include <stddef.h>

/*
 * Downloads `url` into `<paths->cache_dir>/downloads/` (or reuses a cached
 * file whose SHA-256 already matches `expected_sha256`), verifies the digest,
 * and writes the cached file path to `out_path`.
 * Returns 0 on success or negative errno on failure.
 */
int rime_fetch_source(const struct rime_paths *paths, const char *url,
		      const char *expected_sha256,
		      char *out_path, size_t out_cap,
		      char *err, size_t err_cap);

/*
 * Downloads `url` into a heap-allocated NUL-terminated buffer `*out_buf`
 * (caller must free). Returns 0 on success or negative errno on failure.
 */
int rime_fetch_url_to_buf(const char *url, char **out_buf, size_t *out_len,
			  char *err, size_t err_cap);

#endif /* RIME_FETCH_FETCH_H */
