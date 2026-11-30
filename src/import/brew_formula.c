#include "import/brew_formula.h"
#include "core/fs.h"
#include "fetch/fetch.h"
#include "recipe/recipe.h"
#include "yyjson/yyjson.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLACEHOLDER_SHA256 \
	"0000000000000000000000000000000000000000000000000000000000000000"

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static bool is_valid_sha256_hex(const char *s)
{
	size_t i;

	if (!s || strlen(s) != 64)
		return false;
	for (i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return false;
	}
	return true;
}

static enum rime_build_preset infer_preset(const struct rime_str_list *build_deps)
{
	size_t i;

	for (i = 0; i < build_deps->count; i++) {
		const char *d = build_deps->items[i];

		if (strcmp(d, "cmake") == 0)
			return RIME_BUILD_CMAKE;
		if (strcmp(d, "meson") == 0)
			return RIME_BUILD_MESON;
		if (strcmp(d, "rust") == 0)
			return RIME_BUILD_CARGO;
	}
	return RIME_BUILD_MAKE;
}

int rime_import_brew_formula(const char *name_or_path,
			     char **out_toml, size_t *out_len,
			     char *err, size_t err_cap)
{
	int ret = 0;
	char *json_buf = NULL;
	size_t json_len = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *v;
	yyjson_val *versions;
	yyjson_val *urls;
	yyjson_val *stable;
	yyjson_val *deps;
	struct rime_recipe recipe;
	char url_buf[512];
	char origin_buf[256];
	char bin_buf[256];
	char *toml_buf = NULL;
	size_t toml_len = 0;
	const char *name_str = NULL;
	const char *todo_comment =
		"\n# TODO(rime-import): Homebrew bottles are ignored; verify build preset, flags, and [outputs].bins\n";
	size_t todo_len = strlen(todo_comment);

	if (!name_or_path || !*name_or_path || !out_toml) {
		ret = -EINVAL;
		goto out;
	}
	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	rime_recipe_init(&recipe, RIME_RECIPE_CLI);

	if (access(name_or_path, R_OK) == 0) {
		ret = rime_fs_read_file(name_or_path, &json_buf, &json_len);
		if (ret != 0) {
			set_err(err, err_cap, "failed to read %s: %s",
				name_or_path, strerror(-ret));
			goto out_recipe;
		}
	} else {
		snprintf(url_buf, sizeof(url_buf),
			 "https://formulae.brew.sh/api/formula/%s.json",
			 name_or_path);
		ret = rime_fetch_url_to_buf(url_buf, &json_buf, &json_len,
					    err, err_cap);
		if (ret != 0)
			goto out_recipe;
	}

	doc = yyjson_read(json_buf, json_len, 0);
	if (!doc) {
		set_err(err, err_cap, "failed to parse Homebrew formula JSON");
		ret = -EINVAL;
		goto out_recipe;
	}

	root = yyjson_doc_get_root(doc);
	if (!yyjson_is_obj(root)) {
		set_err(err, err_cap, "Homebrew formula JSON root is not an object");
		ret = -EINVAL;
		goto out_doc;
	}

	v = yyjson_obj_get(root, "name");
	name_str = yyjson_is_str(v) ? yyjson_get_str(v) : name_or_path;
	recipe.package.name = strdup(name_str);

	versions = yyjson_obj_get(root, "versions");
	v = versions ? yyjson_obj_get(versions, "stable") : NULL;
	if (yyjson_is_str(v))
		recipe.package.upstream_version = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "license");
	if (yyjson_is_str(v))
		recipe.package.license = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "desc");
	if (yyjson_is_str(v))
		recipe.package.description = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "homepage");
	if (yyjson_is_str(v))
		recipe.package.homepage = strdup(yyjson_get_str(v));

	/* Explicitly ignore `bottle`; extract source tarball only. */
	urls = yyjson_obj_get(root, "urls");
	stable = urls ? yyjson_obj_get(urls, "stable") : NULL;
	v = stable ? yyjson_obj_get(stable, "url") : NULL;
	if (!yyjson_is_str(v)) {
		set_err(err, err_cap,
			"Homebrew formula '%s' has no urls.stable.url", name_str);
		ret = -EINVAL;
		goto out_doc;
	}
	recipe.source.url = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(stable, "checksum");
	if (yyjson_is_str(v) && is_valid_sha256_hex(yyjson_get_str(v)))
		recipe.source.sha256 = strdup(yyjson_get_str(v));
	else
		recipe.source.sha256 = strdup(PLACEHOLDER_SHA256);

	recipe.source.importer = strdup("brew-formula");
	snprintf(origin_buf, sizeof(origin_buf), "homebrew/core:%s", name_str);
	recipe.source.origin_ref = strdup(origin_buf);

	deps = yyjson_obj_get(root, "build_dependencies");
	if (deps && yyjson_is_arr(deps)) {
		size_t idx;
		size_t max;
		yyjson_val *item;

		yyjson_arr_foreach(deps, idx, max, item) {
			if (yyjson_is_str(item))
				rime_str_list_push(&recipe.u.cli.deps.build,
						   yyjson_get_str(item));
		}
	}

	deps = yyjson_obj_get(root, "dependencies");
	if (deps && yyjson_is_arr(deps)) {
		size_t idx;
		size_t max;
		yyjson_val *item;

		yyjson_arr_foreach(deps, idx, max, item) {
			if (yyjson_is_str(item))
				rime_str_list_push(&recipe.u.cli.deps.dynamic,
						   yyjson_get_str(item));
		}
	}

	recipe.u.cli.build.preset = infer_preset(&recipe.u.cli.deps.build);
	snprintf(bin_buf, sizeof(bin_buf), "bin/%s", name_str);
	rime_str_list_push(&recipe.u.cli.outputs.bins, bin_buf);

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_doc;

	{
		char *combined = malloc(toml_len + todo_len + 1);

		if (!combined) {
			ret = -ENOMEM;
			goto out_toml;
		}
		memcpy(combined, toml_buf, toml_len);
		memcpy(combined + toml_len, todo_comment, todo_len);
		combined[toml_len + todo_len] = '\0';
		free(toml_buf);
		toml_buf = combined;
		toml_len += todo_len;
	}

	*out_toml = toml_buf;
	if (out_len)
		*out_len = toml_len;
	toml_buf = NULL;

out_toml:
	free(toml_buf);
out_doc:
	yyjson_doc_free(doc);
out_recipe:
	free(json_buf);
	rime_recipe_free(&recipe);
out:
	return ret;
}
