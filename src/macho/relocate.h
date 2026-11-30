#ifndef RIME_MACHO_RELOCATE_H
#define RIME_MACHO_RELOCATE_H

#include "core/scope.h"

#include <stdbool.h>
#include <stddef.h>

struct rime_macho_dep_target {
	const char *store_id;
	const char *store_path;
};

struct rime_macho_audit {
	char **system_deps;
	size_t n_system_deps;
	char **dynamic_store_deps;
	size_t n_dynamic_store_deps;
	size_t macho_count;
};

bool rime_macho_is_whitelisted_system_lib(const char *path);

void rime_macho_audit_free(struct rime_macho_audit *audit);

int rime_macho_relocate_and_audit(const char *staging_dir,
				  const char *final_store_dir,
				  const char *self_store_id,
				  const struct rime_paths *paths,
				  const struct rime_macho_dep_target *dyn_deps,
				  size_t n_dyn_deps,
				  struct rime_macho_audit *out,
				  char *err, size_t err_cap);

int rime_macho_audit_dir(const char *dir,
			 const char *self_store_id,
			 const struct rime_paths *paths,
			 const char *const *allowed_dyn_ids,
			 size_t n_allowed_dyn,
			 bool enforce_allowed_dyn,
			 struct rime_macho_audit *out,
			 char *err, size_t err_cap);

#endif /* RIME_MACHO_RELOCATE_H */
