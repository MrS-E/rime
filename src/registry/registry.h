#ifndef RIME_REGISTRY_REGISTRY_H
#define RIME_REGISTRY_REGISTRY_H

#include "core/scope.h"

#include <stdbool.h>
#include <stddef.h>

enum rime_registry_type {
	RIME_REGISTRY_HTTP = 0,
	RIME_REGISTRY_BREW = 1,
	RIME_REGISTRY_NIXPKGS = 2,
};

struct rime_registry_entry {
	char *name;
	char *url;
	enum rime_registry_type type;
	bool enabled;
};

const char *rime_registry_type_str(enum rime_registry_type type);
int rime_registry_type_from_str(const char *s, enum rime_registry_type *out);

void rime_registry_entries_free(struct rime_registry_entry *entries,
				size_t count);

int rime_registry_list(const struct rime_paths *paths,
		       struct rime_registry_entry **out_entries,
		       size_t *out_count, char *err, size_t err_cap);

int rime_registry_add(const struct rime_paths *paths, const char *name,
		      const char *url, char *err, size_t err_cap);

int rime_registry_add_typed(const struct rime_paths *paths, const char *name,
			    const char *url, enum rime_registry_type type,
			    char *err, size_t err_cap);

int rime_registry_remove(const struct rime_paths *paths, const char *name,
			 char *err, size_t err_cap);

int rime_registry_local_add(const struct rime_paths *paths,
			    const char *toml_text, char *out_path,
			    size_t out_cap, char *err, size_t err_cap);

int rime_registry_local_list(const struct rime_paths *paths, char ***out_names,
			     size_t *out_count, char *err, size_t err_cap);

void rime_registry_local_list_free(char **names, size_t count);

int rime_registry_sync_remote(const struct rime_paths *paths,
			      const char *registry_name,
			      char *err, size_t err_cap);

int rime_registry_resolve(const struct rime_paths *paths,
			  const char *pkg_name,
			  char *out_recipe_path, size_t out_cap,
			  char *err, size_t err_cap);

enum rime_update_kind {
	RIME_UPDATE_LOCAL = 0,
	RIME_UPDATE_REMOTE = 1,
};

enum rime_update_status {
	RIME_UPDATE_UP_TO_DATE = 0,
	RIME_UPDATE_UPDATED = 1,
	RIME_UPDATE_SKIPPED = 2,
	RIME_UPDATE_ERROR = 3,
};

struct rime_update_result {
	enum rime_update_kind kind;
	enum rime_update_status status;
	char *name;
	char *old_version;
	char *new_version;
	char *message;
};

void rime_update_results_free(struct rime_update_result *results, size_t count);

int rime_registry_update_all(const struct rime_paths *paths,
			     struct rime_update_result **out_results,
			     size_t *out_count, char *err, size_t err_cap);

#endif /* RIME_REGISTRY_REGISTRY_H */
