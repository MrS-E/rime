#ifndef RIME_DB_DB_H
#define RIME_DB_DB_H

#include "core/scope.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RIME_DB_SCHEMA_VERSION	1

struct rime_db;

struct rime_db_package {
	char *store_id;
	char *name;
	char *upstream_version;
	int revision;
	char *arch;
	char *macos_sdk;
	char *input_hash;
	char *store_path;
	char *importer;
	char *origin_ref;
	char *src_url;
	char *src_sha256;
	bool installed_on_request;
	char *exposed_bins_json;
	int64_t installed_at;
};

struct rime_db_dep {
	char *dep_store_id;
	char *dep_name;
	char *dep_hash;
	char *dep_kind;		/* "dynamic", "static", or "build" */
};

struct rime_db_app {
	char *token;
	char *install_type;	/* "app" or "pkg" */
	char *target_path;
	char *bundle_id;
	char *upstream_version;
	char *recorded_bundle_short_version;
	char *recorded_bundle_version;
	char *importer;
	char *origin_ref;
	char *src_url;
	char *src_sha256;
	bool auto_updates;
	int64_t installed_at;
};

struct rime_db_uninstall_rule {
	char *rule_kind;	/* "pkgutil", "delete", "zap", or "binary" */
	char *value;
};

int rime_db_open(struct rime_db **out, const char *db_path, bool read_only);
int rime_db_open_opposite(struct rime_db **out, enum rime_scope active_scope);
void rime_db_close(struct rime_db *db);

int rime_db_schema_version(struct rime_db *db, int *out_version);

int rime_db_begin(struct rime_db *db);
int rime_db_commit(struct rime_db *db);
int rime_db_rollback(struct rime_db *db);

int rime_db_insert_package(struct rime_db *db,
			   const struct rime_db_package *pkg,
			   const struct rime_db_dep *deps, size_t n_deps,
			   const char *const *sys_deps, size_t n_sys_deps);
int rime_db_get_package(struct rime_db *db, const char *store_id,
			struct rime_db_package *out, bool *out_found);
int rime_db_get_package_deps(struct rime_db *db, const char *store_id,
			     struct rime_db_dep **out_deps, size_t *out_count);
int rime_db_get_package_system_deps(struct rime_db *db, const char *store_id,
				    char ***out_libs, size_t *out_count);
int rime_db_list_packages(struct rime_db *db,
			  struct rime_db_package **out_pkgs, size_t *out_count);
int rime_db_set_installed_on_request(struct rime_db *db, const char *store_id,
				     bool installed_on_request);
int rime_db_update_package_bins(struct rime_db *db, const char *store_id,
				const char *exposed_bins_json);
int rime_db_delete_package(struct rime_db *db, const char *store_id);

int rime_db_insert_app(struct rime_db *db, const struct rime_db_app *app,
		       const struct rime_db_uninstall_rule *rules,
		       size_t n_rules);
int rime_db_get_app(struct rime_db *db, const char *token,
		    struct rime_db_app *out, bool *out_found);
int rime_db_find_app_by_bundle_id(struct rime_db *db, const char *bundle_id,
				  struct rime_db_app *out, bool *out_found);
int rime_db_get_app_uninstall_rules(struct rime_db *db, const char *token,
				    struct rime_db_uninstall_rule **out_rules,
				    size_t *out_count);
int rime_db_list_apps(struct rime_db *db, struct rime_db_app **out_apps,
		      size_t *out_count);
int rime_db_delete_app(struct rime_db *db, const char *token);

int rime_db_check_opposite_bundle_id(enum rime_scope active_scope,
				      const char *bundle_id,
				      struct rime_db_app *out_conflict,
				      bool *out_found);

void rime_db_package_free(struct rime_db_package *pkg);
void rime_db_package_list_free(struct rime_db_package *pkgs, size_t count);
void rime_db_dep_list_free(struct rime_db_dep *deps, size_t count);
void rime_db_string_list_free(char **strs, size_t count);
void rime_db_app_free(struct rime_db_app *app);
void rime_db_app_list_free(struct rime_db_app *apps, size_t count);
void rime_db_uninstall_rule_list_free(struct rime_db_uninstall_rule *rules,
				      size_t count);

#endif /* RIME_DB_DB_H */
