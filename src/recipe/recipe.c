#include "recipe/recipe.h"
#include "core/fs.h"
#include "core/hash.h"
#include "tomlc99/toml.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static bool has_ctrl_chars(const char *s)
{
	bool bad = false;
	const unsigned char *p;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		if (*p < 0x20 || *p == 0x7f) {
			bad = true;
			break;
		}
	}

	return bad;
}

static bool has_whitespace_or_ctrl(const char *s)
{
	bool bad = false;
	const unsigned char *p;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		if (*p <= 0x20 || *p == 0x7f) {
			bad = true;
			break;
		}
	}

	return bad;
}

static bool is_valid_pkg_name(const char *name)
{
	bool ok = true;
	size_t i;
	size_t len;

	if (!name || name[0] == '\0') {
		ok = false;
		goto out;
	}

	len = strlen(name);
	if (len > 128) {
		ok = false;
		goto out;
	}

	if (!isalnum((unsigned char)name[0])) {
		ok = false;
		goto out;
	}

	if (strstr(name, "..") != NULL) {
		ok = false;
		goto out;
	}

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (!isalnum(c) && c != '.' && c != '_' &&
		    c != '+' && c != '-') {
			ok = false;
			break;
		}
	}
out:
	return ok;
}

static bool is_valid_version(const char *ver)
{
	bool ok = true;
	size_t len;

	if (!ver || ver[0] == '\0') {
		ok = false;
		goto out;
	}

	len = strlen(ver);
	if (len > 128 || has_whitespace_or_ctrl(ver) ||
	    strchr(ver, '/') != NULL || strstr(ver, "..") != NULL) {
		ok = false;
	}
out:
	return ok;
}

static bool is_valid_url(const char *url)
{
	bool ok = false;

	if (!url || url[0] == '\0' || has_whitespace_or_ctrl(url))
		goto out;

	if (strncmp(url, "https://", 8) == 0 && url[8] != '\0')
		ok = true;
	else if (strncmp(url, "http://", 7) == 0 && url[7] != '\0')
		ok = true;
	else if (strncmp(url, "file://", 7) == 0 && url[7] != '\0')
		ok = true;
out:
	return ok;
}

static bool is_valid_sha256_hex(const char *hex)
{
	bool ok = true;
	size_t i;

	if (!hex || strlen(hex) != RIME_SHA256_HEX_LEN) {
		ok = false;
		goto out;
	}

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		if (!isxdigit((unsigned char)hex[i])) {
			ok = false;
			break;
		}
	}
out:
	return ok;
}

static bool is_safe_rel_path(const char *rel)
{
	bool ok = true;
	const char *seg;
	const char *slash;

	if (!rel || rel[0] == '\0' || rel[0] == '/' || has_ctrl_chars(rel)) {
		ok = false;
		goto out;
	}

	seg = rel;
	while (*seg != '\0') {
		size_t seglen;

		slash = strchr(seg, '/');
		seglen = slash ? (size_t)(slash - seg) : strlen(seg);
		if (seglen == 0 ||
		    (seglen == 1 && seg[0] == '.') ||
		    (seglen == 2 && seg[0] == '.' && seg[1] == '.')) {
			ok = false;
			break;
		}
		if (!slash)
			break;
		seg = slash + 1;
	}
out:
	return ok;
}

static bool ends_with(const char *s, const char *suffix)
{
	bool match = false;
	size_t slen;
	size_t suflen;

	if (!s || !suffix)
		goto out;

	slen = strlen(s);
	suflen = strlen(suffix);
	if (slen >= suflen && strcmp(s + slen - suflen, suffix) == 0)
		match = true;
out:
	return match;
}

static bool list_has_duplicates(const struct rime_str_list *list)
{
	bool dup = false;
	size_t i;
	size_t j;

	for (i = 0; i < list->count && !dup; i++) {
		for (j = i + 1; j < list->count; j++) {
			if (strcmp(list->items[i], list->items[j]) == 0) {
				dup = true;
				break;
			}
		}
	}

	return dup;
}

static void lowercase_str(char *s)
{
	size_t i;

	if (s) {
		for (i = 0; s[i] != '\0'; i++)
			s[i] = (char)tolower((unsigned char)s[i]);
	}
}

void rime_recipe_init(struct rime_recipe *recipe, enum rime_recipe_kind kind)
{
	if (recipe) {
		memset(recipe, 0, sizeof(*recipe));
		recipe->package.kind = kind;
		recipe->package.revision = 1;
		if (kind == RIME_RECIPE_CLI)
			recipe->u.cli.build.preset = RIME_BUILD_CARGO;
		else
			recipe->u.cask.install_type = RIME_CASK_APP;
	}
}

void rime_str_list_free(struct rime_str_list *list)
{
	size_t i;

	if (list) {
		for (i = 0; i < list->count; i++)
			free(list->items[i]);

		free(list->items);
		list->items = NULL;
		list->count = 0;
	}
}

int rime_str_list_push(struct rime_str_list *list, const char *val)
{
	int ret = 0;
	char **grown;
	char *dup;

	if (!list || !val) {
		ret = -EINVAL;
		goto out;
	}

	dup = strdup(val);
	if (!dup) {
		ret = -ENOMEM;
		goto out;
	}

	grown = realloc(list->items, (list->count + 1) * sizeof(*grown));
	if (!grown) {
		free(dup);
		ret = -ENOMEM;
		goto out;
	}

	list->items = grown;
	list->items[list->count++] = dup;
out:
	return ret;
}

void rime_recipe_free(struct rime_recipe *recipe)
{
	if (recipe) {
		free(recipe->package.name);
		free(recipe->package.upstream_version);
		free(recipe->package.license);
		free(recipe->package.description);
		free(recipe->package.homepage);

		free(recipe->source.url);
		free(recipe->source.sha256);
		free(recipe->source.importer);
		free(recipe->source.origin_ref);

		if (recipe->package.kind == RIME_RECIPE_CLI) {
			rime_str_list_free(&recipe->u.cli.deps.build);
			rime_str_list_free(&recipe->u.cli.deps.static_deps);
			rime_str_list_free(&recipe->u.cli.deps.dynamic);
			rime_str_list_free(&recipe->u.cli.build.flags);
			free(recipe->u.cli.build.pre_build);
			free(recipe->u.cli.build.build);
			free(recipe->u.cli.build.install);
			rime_str_list_free(&recipe->u.cli.outputs.bins);
		} else {
			free(recipe->u.cask.artifact);
			rime_str_list_free(&recipe->u.cask.pkgutil_ids);
			rime_str_list_free(&recipe->u.cask.delete_paths);
			rime_str_list_free(&recipe->u.cask.binaries);
			rime_str_list_free(&recipe->u.cask.zap);
		}

		memset(recipe, 0, sizeof(*recipe));
	}
}

const char *rime_recipe_kind_str(enum rime_recipe_kind kind)
{
	const char *s = "unknown";

	if (kind == RIME_RECIPE_CLI)
		s = "cli";
	else if (kind == RIME_RECIPE_CASK)
		s = "cask";

	return s;
}

const char *rime_build_preset_str(enum rime_build_preset preset)
{
	const char *s = "unknown";

	switch (preset) {
	case RIME_BUILD_CARGO:
		s = "cargo";
		break;
	case RIME_BUILD_CMAKE:
		s = "cmake";
		break;
	case RIME_BUILD_MESON:
		s = "meson";
		break;
	case RIME_BUILD_MAKE:
		s = "make";
		break;
	case RIME_BUILD_CUSTOM:
		s = "custom";
		break;
	}

	return s;
}

const char *rime_cask_install_type_str(enum rime_cask_install_type type)
{
	const char *s = "unknown";

	if (type == RIME_CASK_APP)
		s = "app";
	else if (type == RIME_CASK_PKG)
		s = "pkg";

	return s;
}

static int validate_dep_list(const struct rime_str_list *list,
			     const char *field, char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;

	for (i = 0; i < list->count; i++) {
		if (!is_valid_pkg_name(list->items[i])) {
			set_err(err, err_cap,
				"invalid package name '%s' in %s",
				list->items[i] ? list->items[i] : "", field);
			ret = -EINVAL;
			goto out;
		}
	}

	if (list_has_duplicates(list)) {
		set_err(err, err_cap, "duplicate dependency in %s", field);
		ret = -EINVAL;
	}
out:
	return ret;
}

static int validate_cli(const struct rime_recipe *recipe,
			char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	const struct rime_recipe_build *bld = &recipe->u.cli.build;
	const struct rime_recipe_outputs *outs = &recipe->u.cli.outputs;

	ret = validate_dep_list(&recipe->u.cli.deps.build, "deps.build",
				err, err_cap);
	if (ret < 0)
		goto out;

	ret = validate_dep_list(&recipe->u.cli.deps.static_deps, "deps.static",
				err, err_cap);
	if (ret < 0)
		goto out;

	ret = validate_dep_list(&recipe->u.cli.deps.dynamic, "deps.dynamic",
				err, err_cap);
	if (ret < 0)
		goto out;

	if (bld->preset < RIME_BUILD_CARGO || bld->preset > RIME_BUILD_CUSTOM) {
		set_err(err, err_cap, "invalid build.preset");
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < bld->flags.count; i++) {
		if (!bld->flags.items[i] || bld->flags.items[i][0] == '\0' ||
		    has_ctrl_chars(bld->flags.items[i])) {
			set_err(err, err_cap, "invalid entry in build.flags");
			ret = -EINVAL;
			goto out;
		}
	}

	if (bld->preset == RIME_BUILD_CUSTOM &&
	    (!bld->build || bld->build[0] == '\0') &&
	    (!bld->install || bld->install[0] == '\0')) {
		set_err(err, err_cap,
			"build.preset = \"custom\" requires build or install script");
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < outs->bins.count; i++) {
		if (!is_safe_rel_path(outs->bins.items[i])) {
			set_err(err, err_cap,
				"invalid relative binary path '%s' in outputs.bins",
				outs->bins.items[i] ? outs->bins.items[i] : "");
			ret = -EINVAL;
			goto out;
		}
	}

	if (list_has_duplicates(&outs->bins)) {
		set_err(err, err_cap, "duplicate entry in outputs.bins");
		ret = -EINVAL;
	}
out:
	return ret;
}

static int validate_cask(const struct rime_recipe *recipe,
			 char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	const struct rime_recipe_cask *cask = &recipe->u.cask;

	if (cask->install_type != RIME_CASK_APP &&
	    cask->install_type != RIME_CASK_PKG) {
		set_err(err, err_cap, "invalid cask.install_type");
		ret = -EINVAL;
		goto out;
	}

	if (!is_safe_rel_path(cask->artifact)) {
		set_err(err, err_cap,
			"cask.artifact must be a safe relative path");
		ret = -EINVAL;
		goto out;
	}

	if (cask->install_type == RIME_CASK_APP &&
	    !ends_with(cask->artifact, ".app")) {
		set_err(err, err_cap,
			"cask.artifact must end with .app for install_type = \"app\"");
		ret = -EINVAL;
		goto out;
	}

	if (cask->install_type == RIME_CASK_PKG &&
	    !ends_with(cask->artifact, ".pkg")) {
		set_err(err, err_cap,
			"cask.artifact must end with .pkg for install_type = \"pkg\"");
		ret = -EINVAL;
		goto out;
	}

	if (cask->install_type == RIME_CASK_APP &&
	    cask->pkgutil_ids.count > 0) {
		set_err(err, err_cap,
			"cask.pkgutil_ids is only valid for install_type = \"pkg\"");
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < cask->pkgutil_ids.count; i++) {
		const char *id = cask->pkgutil_ids.items[i];

		if (!id || id[0] == '\0' || has_whitespace_or_ctrl(id)) {
			set_err(err, err_cap, "invalid entry in cask.pkgutil_ids");
			ret = -EINVAL;
			goto out;
		}
	}

	for (i = 0; i < cask->delete_paths.count; i++) {
		const char *p = cask->delete_paths.items[i];

		if (!p || p[0] == '\0' || has_ctrl_chars(p)) {
			set_err(err, err_cap, "invalid entry in cask.delete");
			ret = -EINVAL;
			goto out;
		}
	}

	for (i = 0; i < cask->binaries.count; i++) {
		if (!is_safe_rel_path(cask->binaries.items[i])) {
			set_err(err, err_cap,
				"invalid relative path in cask.binaries");
			ret = -EINVAL;
			goto out;
		}
	}

	for (i = 0; i < cask->zap.count; i++) {
		const char *p = cask->zap.items[i];

		if (!p || p[0] == '\0' || has_ctrl_chars(p)) {
			set_err(err, err_cap, "invalid entry in cask.zap");
			ret = -EINVAL;
			goto out;
		}
	}
out:
	return ret;
}

int rime_recipe_validate(const struct rime_recipe *recipe,
			 char *err, size_t err_cap)
{
	int ret = 0;

	if (!recipe) {
		set_err(err, err_cap, "null recipe");
		ret = -EINVAL;
		goto out;
	}

	if (!is_valid_pkg_name(recipe->package.name)) {
		set_err(err, err_cap, "invalid or missing package.name");
		ret = -EINVAL;
		goto out;
	}

	if (recipe->package.kind != RIME_RECIPE_CLI &&
	    recipe->package.kind != RIME_RECIPE_CASK) {
		set_err(err, err_cap, "invalid package.kind");
		ret = -EINVAL;
		goto out;
	}

	if (!is_valid_version(recipe->package.upstream_version)) {
		set_err(err, err_cap,
			"invalid or missing package.upstream_version");
		ret = -EINVAL;
		goto out;
	}

	if (recipe->package.revision < 1) {
		set_err(err, err_cap, "package.revision must be >= 1");
		ret = -EINVAL;
		goto out;
	}

	if (!is_valid_url(recipe->source.url)) {
		set_err(err, err_cap, "invalid or missing source.url");
		ret = -EINVAL;
		goto out;
	}

	if (!is_valid_sha256_hex(recipe->source.sha256)) {
		set_err(err, err_cap,
			"source.sha256 must be a 64-character hex digest");
		ret = -EINVAL;
		goto out;
	}

	if (recipe->package.kind == RIME_RECIPE_CLI)
		ret = validate_cli(recipe, err, err_cap);
	else
		ret = validate_cask(recipe, err, err_cap);
out:
	return ret;
}

static int read_toml_string(const toml_table_t *tab, const char *key,
			    const char *section, char **out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	toml_datum_t d;

	d = toml_string_in(tab, key);
	if (!d.ok) {
		set_err(err, err_cap, "%s.%s must be a string", section, key);
		ret = -EINVAL;
		goto out;
	}

	free(*out);
	*out = d.u.s;
out:
	return ret;
}

static int read_toml_str_array(const toml_table_t *tab, const char *key,
			       const char *section, struct rime_str_list *out,
			       char *err, size_t err_cap)
{
	int ret = 0;
	toml_array_t *arr;
	int n;
	int i;

	arr = toml_array_in(tab, key);
	if (!arr) {
		set_err(err, err_cap, "%s.%s must be an array of strings",
			section, key);
		ret = -EINVAL;
		goto out;
	}

	n = toml_array_nelem(arr);
	for (i = 0; i < n; i++) {
		toml_datum_t d = toml_string_at(arr, i);

		if (!d.ok) {
			set_err(err, err_cap,
				"%s.%s[%d] must be a string", section, key, i);
			ret = -EINVAL;
			goto out;
		}

		ret = rime_str_list_push(out, d.u.s);
		free(d.u.s);
		if (ret < 0) {
			set_err(err, err_cap, "out of memory");
			goto out;
		}
	}
out:
	return ret;
}

static int parse_package_table(const toml_table_t *tab,
			       struct rime_recipe *out, bool *seen_kind,
			       char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;
	char *kind_str = NULL;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "name") == 0) {
			ret = read_toml_string(tab, key, "package",
					       &out->package.name,
					       err, err_cap);
		} else if (strcmp(key, "kind") == 0) {
			ret = read_toml_string(tab, key, "package", &kind_str,
					       err, err_cap);
			if (ret == 0) {
				if (strcmp(kind_str, "cli") == 0) {
					out->package.kind = RIME_RECIPE_CLI;
					*seen_kind = true;
				} else if (strcmp(kind_str, "cask") == 0) {
					out->package.kind = RIME_RECIPE_CASK;
					*seen_kind = true;
				} else {
					set_err(err, err_cap,
						"unknown package.kind '%s'",
						kind_str);
					ret = -EINVAL;
				}
			}
			free(kind_str);
			kind_str = NULL;
		} else if (strcmp(key, "upstream_version") == 0) {
			ret = read_toml_string(tab, key, "package",
					       &out->package.upstream_version,
					       err, err_cap);
		} else if (strcmp(key, "revision") == 0) {
			toml_datum_t d = toml_int_in(tab, key);

			if (!d.ok) {
				set_err(err, err_cap,
					"package.revision must be an integer");
				ret = -EINVAL;
			} else {
				out->package.revision = d.u.i;
			}
		} else if (strcmp(key, "license") == 0) {
			ret = read_toml_string(tab, key, "package",
					       &out->package.license,
					       err, err_cap);
		} else if (strcmp(key, "description") == 0) {
			ret = read_toml_string(tab, key, "package",
					       &out->package.description,
					       err, err_cap);
		} else if (strcmp(key, "homepage") == 0) {
			ret = read_toml_string(tab, key, "package",
					       &out->package.homepage,
					       err, err_cap);
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [package]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}

	if (!*seen_kind) {
		set_err(err, err_cap, "missing required package.kind");
		ret = -EINVAL;
	}
out:
	return ret;
}

static int parse_source_table(const toml_table_t *tab,
			      struct rime_recipe *out,
			      char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "url") == 0) {
			ret = read_toml_string(tab, key, "source",
					       &out->source.url, err, err_cap);
		} else if (strcmp(key, "sha256") == 0) {
			ret = read_toml_string(tab, key, "source",
					       &out->source.sha256,
					       err, err_cap);
			if (ret == 0)
				lowercase_str(out->source.sha256);
		} else if (strcmp(key, "importer") == 0) {
			ret = read_toml_string(tab, key, "source",
					       &out->source.importer,
					       err, err_cap);
		} else if (strcmp(key, "origin_ref") == 0) {
			ret = read_toml_string(tab, key, "source",
					       &out->source.origin_ref,
					       err, err_cap);
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [source]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int parse_deps_table(const toml_table_t *tab,
			    struct rime_recipe *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "build") == 0) {
			ret = read_toml_str_array(tab, key, "deps",
						  &out->u.cli.deps.build,
						  err, err_cap);
		} else if (strcmp(key, "static") == 0) {
			ret = read_toml_str_array(tab, key, "deps",
						  &out->u.cli.deps.static_deps,
						  err, err_cap);
		} else if (strcmp(key, "dynamic") == 0) {
			ret = read_toml_str_array(tab, key, "deps",
						  &out->u.cli.deps.dynamic,
						  err, err_cap);
		} else {
			set_err(err, err_cap, "unknown key '%s' in [deps]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int parse_build_table(const toml_table_t *tab,
			     struct rime_recipe *out,
			     char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;
	bool seen_preset = false;
	char *preset_str = NULL;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "preset") == 0) {
			ret = read_toml_string(tab, key, "build", &preset_str,
					       err, err_cap);
			if (ret == 0) {
				seen_preset = true;
				if (strcmp(preset_str, "cargo") == 0)
					out->u.cli.build.preset = RIME_BUILD_CARGO;
				else if (strcmp(preset_str, "cmake") == 0)
					out->u.cli.build.preset = RIME_BUILD_CMAKE;
				else if (strcmp(preset_str, "meson") == 0)
					out->u.cli.build.preset = RIME_BUILD_MESON;
				else if (strcmp(preset_str, "make") == 0)
					out->u.cli.build.preset = RIME_BUILD_MAKE;
				else if (strcmp(preset_str, "custom") == 0)
					out->u.cli.build.preset = RIME_BUILD_CUSTOM;
				else {
					set_err(err, err_cap,
						"unknown build.preset '%s'",
						preset_str);
					ret = -EINVAL;
				}
			}
			free(preset_str);
			preset_str = NULL;
		} else if (strcmp(key, "flags") == 0) {
			ret = read_toml_str_array(tab, key, "build",
						  &out->u.cli.build.flags,
						  err, err_cap);
		} else if (strcmp(key, "pre_build") == 0) {
			ret = read_toml_string(tab, key, "build",
					       &out->u.cli.build.pre_build,
					       err, err_cap);
		} else if (strcmp(key, "build") == 0) {
			ret = read_toml_string(tab, key, "build",
					       &out->u.cli.build.build,
					       err, err_cap);
		} else if (strcmp(key, "install") == 0) {
			ret = read_toml_string(tab, key, "build",
					       &out->u.cli.build.install,
					       err, err_cap);
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [build]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}

	if (!seen_preset) {
		set_err(err, err_cap, "missing required build.preset");
		ret = -EINVAL;
	}
out:
	return ret;
}

static int parse_outputs_table(const toml_table_t *tab,
			       struct rime_recipe *out,
			       char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "bins") == 0) {
			ret = read_toml_str_array(tab, key, "outputs",
						  &out->u.cli.outputs.bins,
						  err, err_cap);
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [outputs]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int parse_cask_uninstall_table(const toml_table_t *tab,
				      struct rime_recipe *out,
				      bool seen_pkgutil, bool seen_delete,
				      char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "pkgutil") == 0) {
			if (seen_pkgutil) {
				set_err(err, err_cap,
					"duplicate pkgutil specification in [cask] and [cask.uninstall]");
				ret = -EINVAL;
			} else {
				ret = read_toml_str_array(tab, key,
							  "cask.uninstall",
							  &out->u.cask.pkgutil_ids,
							  err, err_cap);
			}
		} else if (strcmp(key, "delete") == 0) {
			if (seen_delete) {
				set_err(err, err_cap,
					"duplicate delete specification in [cask] and [cask.uninstall]");
				ret = -EINVAL;
			} else {
				ret = read_toml_str_array(tab, key,
							  "cask.uninstall",
							  &out->u.cask.delete_paths,
							  err, err_cap);
			}
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [cask.uninstall]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int parse_cask_table(const toml_table_t *tab,
			    struct rime_recipe *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;
	bool seen_type = false;
	bool seen_pkgutil = false;
	bool seen_delete = false;
	const toml_table_t *uninst_tab = NULL;
	char *type_str = NULL;

	for (i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
		if (strcmp(key, "install_type") == 0) {
			ret = read_toml_string(tab, key, "cask", &type_str,
					       err, err_cap);
			if (ret == 0) {
				seen_type = true;
				if (strcmp(type_str, "app") == 0) {
					out->u.cask.install_type = RIME_CASK_APP;
				} else if (strcmp(type_str, "pkg") == 0) {
					out->u.cask.install_type = RIME_CASK_PKG;
				} else {
					set_err(err, err_cap,
						"unknown cask.install_type '%s'",
						type_str);
					ret = -EINVAL;
				}
			}
			free(type_str);
			type_str = NULL;
		} else if (strcmp(key, "artifact") == 0) {
			ret = read_toml_string(tab, key, "cask",
					       &out->u.cask.artifact,
					       err, err_cap);
		} else if (strcmp(key, "auto_updates") == 0) {
			toml_datum_t d = toml_bool_in(tab, key);

			if (!d.ok) {
				set_err(err, err_cap,
					"cask.auto_updates must be a boolean");
				ret = -EINVAL;
			} else {
				out->u.cask.auto_updates = (d.u.b != 0);
			}
		} else if (strcmp(key, "pkgutil_ids") == 0) {
			seen_pkgutil = true;
			ret = read_toml_str_array(tab, key, "cask",
						  &out->u.cask.pkgutil_ids,
						  err, err_cap);
		} else if (strcmp(key, "delete") == 0) {
			seen_delete = true;
			ret = read_toml_str_array(tab, key, "cask",
						  &out->u.cask.delete_paths,
						  err, err_cap);
		} else if (strcmp(key, "binaries") == 0) {
			ret = read_toml_str_array(tab, key, "cask",
						  &out->u.cask.binaries,
						  err, err_cap);
		} else if (strcmp(key, "zap") == 0) {
			ret = read_toml_str_array(tab, key, "cask",
						  &out->u.cask.zap,
						  err, err_cap);
		} else if (strcmp(key, "uninstall") == 0) {
			uninst_tab = toml_table_in(tab, key);
			if (!uninst_tab) {
				set_err(err, err_cap,
					"cask.uninstall must be a table");
				ret = -EINVAL;
			}
		} else {
			set_err(err, err_cap,
				"unknown key '%s' in [cask]", key);
			ret = -EINVAL;
		}

		if (ret < 0)
			goto out;
	}

	if (uninst_tab) {
		ret = parse_cask_uninstall_table(uninst_tab, out,
						 seen_pkgutil, seen_delete,
						 err, err_cap);
		if (ret < 0)
			goto out;
	}

	if (!seen_type) {
		set_err(err, err_cap, "missing required cask.install_type");
		ret = -EINVAL;
	}
out:
	return ret;
}

static int parse_root_table(const toml_table_t *root, struct rime_recipe *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	int i;
	const char *key;
	const toml_table_t *pkg_tab;
	const toml_table_t *src_tab;
	const toml_table_t *deps_tab = NULL;
	const toml_table_t *build_tab = NULL;
	const toml_table_t *outputs_tab = NULL;
	const toml_table_t *cask_tab = NULL;
	bool seen_kind = false;

	for (i = 0; (key = toml_key_in(root, i)) != NULL; i++) {
		if (strcmp(key, "package") != 0 &&
		    strcmp(key, "source") != 0 &&
		    strcmp(key, "deps") != 0 &&
		    strcmp(key, "build") != 0 &&
		    strcmp(key, "outputs") != 0 &&
		    strcmp(key, "cask") != 0) {
			set_err(err, err_cap,
				"unknown top-level key or table '%s'", key);
			ret = -EINVAL;
			goto out;
		}
		if (!toml_table_in(root, key)) {
			set_err(err, err_cap, "'%s' must be a table", key);
			ret = -EINVAL;
			goto out;
		}
	}

	pkg_tab = toml_table_in(root, "package");
	if (!pkg_tab) {
		set_err(err, err_cap, "missing required [package] table");
		ret = -EINVAL;
		goto out;
	}

	src_tab = toml_table_in(root, "source");
	if (!src_tab) {
		set_err(err, err_cap, "missing required [source] table");
		ret = -EINVAL;
		goto out;
	}

	ret = parse_package_table(pkg_tab, out, &seen_kind, err, err_cap);
	if (ret < 0)
		goto out;

	/* Re-initialize kind-specific union defaults */
	memset(&out->u, 0, sizeof(out->u));
	if (out->package.kind == RIME_RECIPE_CASK)
		out->u.cask.install_type = RIME_CASK_APP;
	else
		out->u.cli.build.preset = RIME_BUILD_CARGO;

	ret = parse_source_table(src_tab, out, err, err_cap);
	if (ret < 0)
		goto out;

	deps_tab = toml_table_in(root, "deps");
	build_tab = toml_table_in(root, "build");
	outputs_tab = toml_table_in(root, "outputs");
	cask_tab = toml_table_in(root, "cask");

	if (out->package.kind == RIME_RECIPE_CLI) {
		if (cask_tab) {
			set_err(err, err_cap,
				"[cask] table is not allowed for package.kind = \"cli\"");
			ret = -EINVAL;
			goto out;
		}
		if (!build_tab) {
			set_err(err, err_cap,
				"missing required [build] table for cli recipe");
			ret = -EINVAL;
			goto out;
		}
		if (deps_tab) {
			ret = parse_deps_table(deps_tab, out, err, err_cap);
			if (ret < 0)
				goto out;
		}
		ret = parse_build_table(build_tab, out, err, err_cap);
		if (ret < 0)
			goto out;
		if (outputs_tab) {
			ret = parse_outputs_table(outputs_tab, out, err, err_cap);
			if (ret < 0)
				goto out;
		}
	} else {
		if (deps_tab || build_tab || outputs_tab) {
			set_err(err, err_cap,
				"[deps], [build], and [outputs] are not allowed for package.kind = \"cask\"");
			ret = -EINVAL;
			goto out;
		}
		if (!cask_tab) {
			set_err(err, err_cap,
				"missing required [cask] table for cask recipe");
			ret = -EINVAL;
			goto out;
		}
		ret = parse_cask_table(cask_tab, out, err, err_cap);
		if (ret < 0)
			goto out;
	}

	ret = rime_recipe_validate(out, err, err_cap);
out:
	return ret;
}

int rime_recipe_load_string(const char *toml_text, struct rime_recipe *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	char *mutable_buf = NULL;
	toml_table_t *root = NULL;
	char toml_err[256];
	struct rime_recipe tmp;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!toml_text || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	rime_recipe_init(&tmp, RIME_RECIPE_CLI);

	mutable_buf = strdup(toml_text);
	if (!mutable_buf) {
		set_err(err, err_cap, "out of memory");
		ret = -ENOMEM;
		goto out_free_tmp;
	}

	memset(toml_err, 0, sizeof(toml_err));
	root = toml_parse(mutable_buf, toml_err, (int)sizeof(toml_err));
	if (!root) {
		set_err(err, err_cap, "TOML parse error: %s",
			toml_err[0] != '\0' ? toml_err : "syntax error");
		ret = -EINVAL;
		goto out_free_buf;
	}

	ret = parse_root_table(root, &tmp, err, err_cap);
	if (ret < 0)
		goto out_free_toml;

	*out = tmp;
	memset(&tmp, 0, sizeof(tmp));

out_free_toml:
	toml_free(root);
out_free_buf:
	free(mutable_buf);
out_free_tmp:
	rime_recipe_free(&tmp);
out:
	return ret;
}

int rime_recipe_load_file(const char *path, struct rime_recipe *out,
			  char *err, size_t err_cap)
{
	int ret = 0;
	char *buf = NULL;
	size_t len = 0;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!path || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_fs_read_file(path, &buf, &len);
	if (ret < 0) {
		set_err(err, err_cap, "failed to read '%s': %s",
			path, strerror(-ret));
		goto out;
	}

	if (len > 0 && memchr(buf, '\0', len) != NULL) {
		set_err(err, err_cap, "recipe file contains NUL byte");
		ret = -EINVAL;
		goto out_free;
	}

	ret = rime_recipe_load_string(buf, out, err, err_cap);
out_free:
	free(buf);
out:
	return ret;
}
