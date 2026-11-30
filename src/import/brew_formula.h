#ifndef RIME_IMPORT_BREW_FORMULA_H
#define RIME_IMPORT_BREW_FORMULA_H

#include <stddef.h>

/*
 * Imports a Homebrew Formula (source-only, explicitly ignoring bottles) from
 * a local JSON file or from `https://formulae.brew.sh/api/formula/<name>.json`.
 * Emits a draft `.toml` CLI recipe into `*out_toml` (caller must free).
 * Returns 0 on success or negative errno on failure.
 */
int rime_import_brew_formula(const char *name_or_path,
			     char **out_toml, size_t *out_len,
			     char *err, size_t err_cap);

#endif /* RIME_IMPORT_BREW_FORMULA_H */
