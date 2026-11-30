#ifndef RIME_STORE_STORE_H
#define RIME_STORE_STORE_H

#include "core/scope.h"

#include <stdbool.h>
#include <stddef.h>

struct rime_gc_result {
	char **removed_ids;
	size_t removed_count;
	size_t kept_count;
};

struct rime_verify_result {
	size_t packages_checked;
	size_t failures;
};

void rime_gc_result_free(struct rime_gc_result *res);

int rime_store_install_recipe_file(const struct rime_paths *paths,
				   const char *recipe_path,
				   bool force,
				   char *err, size_t err_cap);

int rime_store_remove_pkg(const struct rime_paths *paths,
			  const char *target,
			  bool force,
			  char *err, size_t err_cap);

int rime_store_gc(const struct rime_paths *paths,
		  struct rime_gc_result *out,
		  char *err, size_t err_cap);

int rime_store_verify(const struct rime_paths *paths,
		      struct rime_verify_result *out,
		      char *err, size_t err_cap);

#endif /* RIME_STORE_STORE_H */
