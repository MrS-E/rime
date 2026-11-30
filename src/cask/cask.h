#ifndef RIME_CASK_CASK_H
#define RIME_CASK_CASK_H

#include "core/scope.h"

#include <stdbool.h>
#include <stddef.h>

struct rime_cask_verify_result {
	size_t apps_checked;
	size_t apps_drifted;
	size_t failures;
};

struct rime_outdated_entry {
	char *token;
	char *install_type;
	char *target_path;
	char *bundle_id;
	char *installed_upstream_version;
	char *recipe_upstream_version;
	char *recorded_short_version;
	char *recorded_bundle_version;
	char *live_short_version;
	char *live_bundle_version;
	bool auto_updates;
	bool self_updated;
	bool outdated;
	bool downgrade_blocked;
	bool missing;
	char *status;
};

int rime_version_cmp(const char *a, const char *b);

int rime_cask_validate_zap_path(const struct rime_paths *paths,
				const char *raw_path,
				char *out_resolved, size_t out_cap,
				char *err, size_t err_cap);

int rime_cask_resolve_pkgutil_path(const char *volume,
				   const char *install_location,
				   const char *rel_file,
				   const char *root_override,
				   char *out_path, size_t out_cap,
				   char *err, size_t err_cap);

int rime_cask_install_recipe_file(const struct rime_paths *paths,
				  const char *recipe_path,
				  bool force, bool no_quarantine,
				  char *err, size_t err_cap);

int rime_cask_remove(const struct rime_paths *paths,
		     const char *token,
		     bool force, bool zap,
		     char *err, size_t err_cap);

int rime_cask_verify(const struct rime_paths *paths,
		     struct rime_cask_verify_result *out,
		     char *err, size_t err_cap);

int rime_cask_outdated(const struct rime_paths *paths,
		       const char *const *recipe_paths, size_t n_recipes,
		       struct rime_outdated_entry **out_entries,
		       size_t *out_count,
		       char *err, size_t err_cap);

void rime_outdated_entry_list_free(struct rime_outdated_entry *entries,
				   size_t count);

#endif /* RIME_CASK_CASK_H */
