#ifndef RIME_STORE_HASH_INPUT_H
#define RIME_STORE_HASH_INPUT_H

#include "core/hash.h"
#include "core/scope.h"
#include "recipe/recipe.h"

#include <limits.h>
#include <stddef.h>

#define RIME_SHORT_HASH_LEN	8

struct rime_input_dep {
	const char *name;
	const char *kind;	/* "build", "static", or "dynamic" */
	const char *input_hash;	/* 64-char hex digest */
};

struct rime_input_identity {
	char input_hash[RIME_SHA256_HEX_LEN + 1];
	char short_hash[RIME_SHORT_HASH_LEN + 1];
	char store_id[256];	/* <name>-<upstream_version>-<short_hash>-<arch> */
	char store_path[PATH_MAX];
};

const char *rime_host_arch(void);
int rime_detect_macos_sdk(char *out, size_t cap);

int rime_hash_input_compute(const struct rime_recipe *recipe,
			    const struct rime_paths *paths,
			    const char *arch,
			    const char *macos_sdk,
			    const struct rime_input_dep *deps,
			    size_t n_deps,
			    struct rime_input_identity *out,
			    char *err, size_t err_cap);

/*
 * Topologically orders `recipes[0..n_recipes-1]` via rime_dag and computes
 * deterministic identities for each recipe in `out_ids[0..n_recipes-1]`
 * (aligned by input index). All referenced deps must exist in `recipes`.
 */
int rime_hash_input_compute_dag(const struct rime_recipe *recipes,
				size_t n_recipes,
				const struct rime_paths *paths,
				const char *arch,
				const char *macos_sdk,
				struct rime_input_identity *out_ids,
				char *err, size_t err_cap);

#endif /* RIME_STORE_HASH_INPUT_H */
