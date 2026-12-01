#ifndef RIME_CORE_SCOPE_H
#define RIME_CORE_SCOPE_H

#include <limits.h>

enum rime_scope {
	RIME_SCOPE_USER = 0,
	RIME_SCOPE_GLOBAL = 1,
};

struct rime_paths {
	enum rime_scope scope;
	char prefix[PATH_MAX];		/* ~/.local/rime or /opt/rime */
	char store_dir[PATH_MAX];	/* <prefix>/store */
	char bin_dir[PATH_MAX];		/* <prefix>/bin */
	char var_dir[PATH_MAX];		/* <prefix>/var */
	char db_path[PATH_MAX];		/* <prefix>/var/rime.sqlite */
	char cache_dir[PATH_MAX];	/* <prefix>/cache */
	char apps_dir[PATH_MAX];	/* ~/Applications or /Applications */
	char registry_dir[PATH_MAX];	/* <prefix>/registry */
	char local_registry_dir[PATH_MAX]; /* <prefix>/registry/local */
	char registries_conf[PATH_MAX];	/* <prefix>/registry/registries.toml */
	char registry_cache_dir[PATH_MAX]; /* <prefix>/cache/registries */
};

int rime_paths_init(struct rime_paths *out, enum rime_scope scope);
int rime_paths_ensure_dirs(const struct rime_paths *paths);
enum rime_scope rime_scope_opposite(enum rime_scope scope);
const char *rime_scope_name(enum rime_scope scope);

#endif /* RIME_CORE_SCOPE_H */
