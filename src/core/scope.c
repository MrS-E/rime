#include "core/scope.h"
#include "core/fs.h"

#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int copy_clean_root(char *dst, size_t cap, const char *src)
{
	int ret = 0;
	size_t len;

	if (!src || src[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	len = strlen(src);
	while (len > 1 && src[len - 1] == '/')
		len--;

	if (len >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	memcpy(dst, src, len);
	dst[len] = '\0';
out:
	return ret;
}

static int join_path(char *dst, size_t cap, const char *base, const char *rel)
{
	int ret = 0;
	int n;

	if (strcmp(base, "/") == 0)
		n = snprintf(dst, cap, "/%s", rel);
	else
		n = snprintf(dst, cap, "%s/%s", base, rel);

	if (n < 0 || (size_t)n >= cap)
		ret = -ENAMETOOLONG;

	return ret;
}

static int resolve_home_dir(char *dst, size_t cap)
{
	int ret = 0;
	const char *home = getenv("HOME");
	struct passwd *pw;

	if (home && home[0] != '\0') {
		ret = copy_clean_root(dst, cap, home);
		goto out;
	}

	pw = getpwuid(getuid());
	if (!pw || !pw->pw_dir || pw->pw_dir[0] == '\0') {
		ret = -ENOENT;
		goto out;
	}

	ret = copy_clean_root(dst, cap, pw->pw_dir);
out:
	return ret;
}

int rime_paths_init(struct rime_paths *out, enum rime_scope scope)
{
	int ret = 0;
	const char *env_root;
	char home[PATH_MAX];

	if (!out) {
		ret = -EINVAL;
		goto out;
	}

	memset(out, 0, sizeof(*out));
	out->scope = scope;

	if (scope == RIME_SCOPE_GLOBAL) {
		env_root = getenv("RIME_GLOBAL_ROOT");
		if (env_root && env_root[0] != '\0') {
			ret = copy_clean_root(out->prefix, sizeof(out->prefix),
					      env_root);
			if (ret < 0)
				goto out;
			ret = join_path(out->apps_dir, sizeof(out->apps_dir),
					out->prefix, "Applications");
			if (ret < 0)
				goto out;
		} else {
			ret = copy_clean_root(out->prefix, sizeof(out->prefix),
					      "/opt/rime");
			if (ret < 0)
				goto out;
			ret = copy_clean_root(out->apps_dir,
					      sizeof(out->apps_dir),
					      "/Applications");
			if (ret < 0)
				goto out;
		}
	} else if (scope == RIME_SCOPE_USER) {
		env_root = getenv("RIME_USER_ROOT");
		if (env_root && env_root[0] != '\0') {
			ret = copy_clean_root(out->prefix, sizeof(out->prefix),
					      env_root);
			if (ret < 0)
				goto out;
			ret = join_path(out->apps_dir, sizeof(out->apps_dir),
					out->prefix, "Applications");
			if (ret < 0)
				goto out;
		} else {
			ret = resolve_home_dir(home, sizeof(home));
			if (ret < 0)
				goto out;
			ret = join_path(out->prefix, sizeof(out->prefix),
					home, ".local/rime");
			if (ret < 0)
				goto out;
			ret = join_path(out->apps_dir, sizeof(out->apps_dir),
					home, "Applications");
			if (ret < 0)
				goto out;
		}
	} else {
		ret = -EINVAL;
		goto out;
	}

	ret = join_path(out->store_dir, sizeof(out->store_dir),
			out->prefix, "store");
	if (ret < 0)
		goto out;

	ret = join_path(out->bin_dir, sizeof(out->bin_dir),
			out->prefix, "bin");
	if (ret < 0)
		goto out;

	ret = join_path(out->var_dir, sizeof(out->var_dir),
			out->prefix, "var");
	if (ret < 0)
		goto out;

	ret = join_path(out->db_path, sizeof(out->db_path),
			out->var_dir, "rime.sqlite");
	if (ret < 0)
		goto out;

	ret = join_path(out->cache_dir, sizeof(out->cache_dir),
			out->prefix, "cache");
	if (ret < 0)
		goto out;

	ret = join_path(out->registry_dir, sizeof(out->registry_dir),
			out->prefix, "registry");
	if (ret < 0)
		goto out;

	ret = join_path(out->local_registry_dir,
			sizeof(out->local_registry_dir),
			out->registry_dir, "local");
	if (ret < 0)
		goto out;

	ret = join_path(out->registries_conf, sizeof(out->registries_conf),
			out->registry_dir, "registries.toml");
	if (ret < 0)
		goto out;

	ret = join_path(out->registry_cache_dir,
			sizeof(out->registry_cache_dir),
			out->cache_dir, "registries");
out:
	return ret;
}

int rime_paths_ensure_dirs(const struct rime_paths *paths)
{
	int ret = 0;

	if (!paths) {
		ret = -EINVAL;
		goto out;
	}

	ret = rime_fs_mkdir_p(paths->prefix, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->store_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->bin_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->var_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->cache_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->apps_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->registry_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->local_registry_dir, 0755);
	if (ret < 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->registry_cache_dir, 0755);
out:
	return ret;
}

enum rime_scope rime_scope_opposite(enum rime_scope scope)
{
	enum rime_scope opp = RIME_SCOPE_GLOBAL;

	if (scope == RIME_SCOPE_GLOBAL)
		opp = RIME_SCOPE_USER;

	return opp;
}

const char *rime_scope_name(enum rime_scope scope)
{
	const char *name = "unknown";

	if (scope == RIME_SCOPE_USER)
		name = "user";
	else if (scope == RIME_SCOPE_GLOBAL)
		name = "global";

	return name;
}
