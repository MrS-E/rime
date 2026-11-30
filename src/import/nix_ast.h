#ifndef RIME_IMPORT_NIX_AST_H
#define RIME_IMPORT_NIX_AST_H

#include <stddef.h>

/*
 * Parses a local `package.nix` or `flake.nix` file using `tree-sitter-nix`
 * AST traversal and emits a draft `.toml` CLI recipe into `*out_toml`
 * (caller must free). Emits `# TODO(rime-import): ...` comments for
 * unsupported Nix constructs.
 * Returns 0 on success or negative errno on failure.
 */
int rime_import_nix(const char *path,
		    char **out_toml, size_t *out_len,
		    char *err, size_t err_cap);

#endif /* RIME_IMPORT_NIX_AST_H */
