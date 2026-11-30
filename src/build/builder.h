#ifndef RIME_BUILD_BUILDER_H
#define RIME_BUILD_BUILDER_H

#include "core/proc.h"
#include "core/scope.h"
#include "recipe/recipe.h"
#include "store/hash_input.h"

#include <stddef.h>

struct rime_build_dep {
	const char *name;
	const char *kind;	/* "build", "static", or "dynamic" */
	const char *store_id;
	const char *store_path;
};

struct rime_build_opts {
	const struct rime_recipe *recipe;
	const struct rime_paths *paths;
	const struct rime_input_identity *identity;
	const char *archive_path;
	const struct rime_build_dep *deps;
	size_t n_deps;
	const char *staging_dir;
};

int rime_build_prepare_env(const struct rime_build_opts *opts,
			   const char *work_dir,
			   struct rime_env_list *out_env,
			   char *err, size_t err_cap);

int rime_build_cli_package(const struct rime_build_opts *opts,
			   char *err, size_t err_cap);

#endif /* RIME_BUILD_BUILDER_H */
