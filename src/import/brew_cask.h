#ifndef RIME_IMPORT_BREW_CASK_H
#define RIME_IMPORT_BREW_CASK_H

#include <stddef.h>

/*
 * Imports a Homebrew Cask from a local JSON file (if `token_or_path` exists
 * on disk) or from `https://formulae.brew.sh/api/cask/<token>.json`.
 * Emits a canonical `.toml` cask recipe into `*out_toml` (caller must free).
 * Returns 0 on success or negative errno on failure.
 */
int rime_import_brew_cask(const char *token_or_path,
			  char **out_toml, size_t *out_len,
			  char *err, size_t err_cap);

#endif /* RIME_IMPORT_BREW_CASK_H */
