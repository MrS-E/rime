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
#include <sys/stat.h>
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

static bool is_json_file_name(const char *s)
{
	size_t len = strlen(s);

	return len > 5 && strcmp(s + len - 5, ".json") == 0;
}

static bool is_local_path(const char *s)
{
	return strchr(s, '/') != NULL || is_json_file_name(s);
}

static bool is_regular_file(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool is_valid_sha256_hex(const char *s)
{
	bool ok = true;
	size_t i;

	if (!s || strlen(s) != 64) {
		ok = false;
		goto out;
	}
	for (i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			ok = false;
			goto out;
		}
	}
out:
	return ok;
}

static bool is_valid_brew_token(const char *s)
{
	bool ok = true;
	size_t i;

	if (!s || !*s || strlen(s) > 128 || !isalnum((unsigned char)s[0])) {
		ok = false;
		goto out;
	}
	if (strstr(s, "..") != NULL) {
		ok = false;
		goto out;
	}
	for (i = 0; s[i]; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!(isalnum(c) || c == '-' || c == '_' || c == '.' ||
		      c == '+' || c == '@')) {
			ok = false;
			goto out;
		}
	}
out:
	return ok;
}

static int normalize_brew_name(const char *orig, char **out_norm, bool *changed)
{
	int ret = 0;
	char *buf;
	size_t i;

	*out_norm = NULL;
	*changed = false;
	buf = strdup(orig);
	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; buf[i]; i++) {
		if (buf[i] == '@') {
			buf[i] = '-';
			*changed = true;
		}
	}
	*out_norm = buf;
out:
	return ret;
}

static int append_todo(char **buf, size_t *len, size_t *cap, const char *line)
{
	int ret = 0;
	size_t line_len = strlen(line);
	size_t needed = *len + line_len + 1;
	char *nb;

	if (needed > *cap) {
		size_t ncap = *cap == 0 ? 512 : *cap * 2;

		while (ncap < needed)
			ncap *= 2;
		nb = realloc(*buf, ncap);
		if (!nb) {
			ret = -ENOMEM;
			goto out;
		}
		*buf = nb;
		*cap = ncap;
	}
	memcpy(*buf + *len, line, line_len);
	*len += line_len;
	(*buf)[*len] = '\0';
out:
	return ret;
}

static int insert_comment_after_section(char **toml_buf, size_t *toml_len,
					const char *section_hdr,
					const char *comment)
{
	int ret = 0;
	char *pos;
	size_t c_len;
	size_t offset;
	char *nb;

	if (!comment || !*comment)
		goto out;

	pos = strstr(*toml_buf, section_hdr);
	if (!pos)
		goto out;

	offset = (size_t)(pos - *toml_buf) + strlen(section_hdr);
	c_len = strlen(comment);
	nb = malloc(*toml_len + c_len + 1);
	if (!nb) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(nb, *toml_buf, offset);
	memcpy(nb + offset, comment, c_len);
	memcpy(nb + offset + c_len, *toml_buf + offset, *toml_len - offset);
	*toml_len += c_len;
	nb[*toml_len] = '\0';
	free(*toml_buf);
	*toml_buf = nb;
out:
	return ret;
}

static enum rime_build_preset infer_preset(const struct rime_str_list *build_deps)
{
	enum rime_build_preset preset = RIME_BUILD_MAKE;
	size_t i;

	for (i = 0; i < build_deps->count; i++) {
		const char *d = build_deps->items[i];

		if (strcmp(d, "cmake") == 0) {
			preset = RIME_BUILD_CMAKE;
			goto out;
		}
		if (strcmp(d, "meson") == 0) {
			preset = RIME_BUILD_MESON;
			goto out;
		}
		if (strcmp(d, "rust") == 0) {
			preset = RIME_BUILD_CARGO;
			goto out;
		}
	}
out:
	return preset;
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
	char *norm_name = NULL;
	bool name_changed = false;
	char *todos = NULL;
	size_t todos_len = 0;
	size_t todos_cap = 0;
	char *source_todo = NULL;
	size_t source_todo_len = 0;
	size_t source_todo_cap = 0;
	char todo_line[512];
	int n;

	if (!name_or_path || !*name_or_path || !out_toml) {
		ret = -EINVAL;
		goto out;
	}
	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	rime_recipe_init(&recipe, RIME_RECIPE_CLI);

	if (is_local_path(name_or_path) && is_regular_file(name_or_path)) {
		ret = rime_fs_read_file(name_or_path, &json_buf, &json_len);
		if (ret != 0) {
			set_err(err, err_cap, "failed to read %s: %s",
				name_or_path, strerror(-ret));
			goto out_recipe;
		}
	} else if (is_json_file_name(name_or_path)) {
		set_err(err, err_cap, "JSON file not found: %s", name_or_path);
		ret = -ENOENT;
		goto out_recipe;
	} else {
		if (!is_valid_brew_token(name_or_path)) {
			set_err(err, err_cap, "invalid Homebrew formula token '%s'",
				name_or_path);
			ret = -EINVAL;
			goto out_recipe;
		}
		n = snprintf(url_buf, sizeof(url_buf),
			     "https://formulae.brew.sh/api/formula/%s.json",
			     name_or_path);
		if (n < 0 || (size_t)n >= sizeof(url_buf)) {
			ret = -ENAMETOOLONG;
			goto out_recipe;
		}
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
	ret = normalize_brew_name(name_str, &norm_name, &name_changed);
	if (ret != 0)
		goto out_doc;
	recipe.package.name = norm_name;
	norm_name = NULL;
	if (name_changed) {
		snprintf(todo_line, sizeof(todo_line),
			 "# TODO(rime-import): normalized Homebrew name '%s' -> '%s'\n",
			 name_str, recipe.package.name);
		ret = append_todo(&todos, &todos_len, &todos_cap, todo_line);
		if (ret != 0)
			goto out_doc;
	}

	versions = yyjson_obj_get(root, "versions");
	v = versions ? yyjson_obj_get(versions, "stable") : NULL;
	if (yyjson_is_str(v)) {
		recipe.package.upstream_version = strdup(yyjson_get_str(v));
		if (!recipe.package.upstream_version) {
			ret = -ENOMEM;
			goto out_doc;
		}
	}

	v = yyjson_obj_get(root, "license");
	if (yyjson_is_str(v)) {
		recipe.package.license = strdup(yyjson_get_str(v));
		if (!recipe.package.license) {
			ret = -ENOMEM;
			goto out_doc;
		}
	}

	v = yyjson_obj_get(root, "desc");
	if (yyjson_is_str(v)) {
		recipe.package.description = strdup(yyjson_get_str(v));
		if (!recipe.package.description) {
			ret = -ENOMEM;
			goto out_doc;
		}
	}

	v = yyjson_obj_get(root, "homepage");
	if (yyjson_is_str(v)) {
		recipe.package.homepage = strdup(yyjson_get_str(v));
		if (!recipe.package.homepage) {
			ret = -ENOMEM;
			goto out_doc;
		}
	}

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
	if (!recipe.source.url) {
		ret = -ENOMEM;
		goto out_doc;
	}

	v = yyjson_obj_get(stable, "using");
	if (yyjson_is_str(v) && strcmp(yyjson_get_str(v), "git") == 0) {
		yyjson_val *tag_v = yyjson_obj_get(stable, "tag");
		yyjson_val *rev_v = yyjson_obj_get(stable, "revision");
		const char *ref = yyjson_is_str(tag_v) ? yyjson_get_str(tag_v) :
				  (yyjson_is_str(rev_v) ? yyjson_get_str(rev_v) : "HEAD");

		snprintf(todo_line, sizeof(todo_line),
			 "# TODO(rime-import): source uses git (ref '%s') with no tarball checksum; replace url and sha256 before installing\n",
			 ref);
		ret = append_todo(&source_todo, &source_todo_len,
				  &source_todo_cap, todo_line);
		if (ret != 0)
			goto out_doc;
	}

	v = yyjson_obj_get(stable, "checksum");
	if (yyjson_is_str(v) && is_valid_sha256_hex(yyjson_get_str(v))) {
		recipe.source.sha256 = strdup(yyjson_get_str(v));
	} else {
		recipe.source.sha256 = strdup(PLACEHOLDER_SHA256);
		if (!source_todo) {
			ret = append_todo(&source_todo, &source_todo_len,
					  &source_todo_cap,
					  "# TODO(rime-import): missing or non-sha256 checksum; replace placeholder sha256 before installing\n");
			if (ret != 0)
				goto out_doc;
		}
	}
	if (!recipe.source.sha256) {
		ret = -ENOMEM;
		goto out_doc;
	}

	recipe.source.importer = strdup("brew-formula");
	if (!recipe.source.importer) {
		ret = -ENOMEM;
		goto out_doc;
	}
	n = snprintf(origin_buf, sizeof(origin_buf), "homebrew/core:%s",
		     name_str);
	if (n < 0 || (size_t)n >= sizeof(origin_buf)) {
		ret = -ENAMETOOLONG;
		goto out_doc;
	}
	recipe.source.origin_ref = strdup(origin_buf);
	if (!recipe.source.origin_ref) {
		ret = -ENOMEM;
		goto out_doc;
	}

	deps = yyjson_obj_get(root, "build_dependencies");
	if (deps && yyjson_is_arr(deps)) {
		size_t idx;
		size_t max;
		yyjson_val *item;

		yyjson_arr_foreach(deps, idx, max, item) {
			if (yyjson_is_str(item)) {
				const char *orig = yyjson_get_str(item);
				char *norm = NULL;
				bool chg = false;

				ret = normalize_brew_name(orig, &norm, &chg);
				if (ret != 0)
					goto out_doc;
				ret = rime_str_list_push(&recipe.u.cli.deps.build,
							 norm);
				if (ret != 0) {
					free(norm);
					goto out_doc;
				}
				if (chg) {
					snprintf(todo_line, sizeof(todo_line),
						 "# TODO(rime-import): normalized build dep '%s' -> '%s'\n",
						 orig, norm);
					ret = append_todo(&todos, &todos_len,
							  &todos_cap, todo_line);
					if (ret != 0) {
						free(norm);
						goto out_doc;
					}
				}
				free(norm);
			}
		}
	}

	deps = yyjson_obj_get(root, "dependencies");
	if (deps && yyjson_is_arr(deps)) {
		size_t idx;
		size_t max;
		yyjson_val *item;

		yyjson_arr_foreach(deps, idx, max, item) {
			if (yyjson_is_str(item)) {
				const char *orig = yyjson_get_str(item);
				char *norm = NULL;
				bool chg = false;

				ret = normalize_brew_name(orig, &norm, &chg);
				if (ret != 0)
					goto out_doc;
				ret = rime_str_list_push(&recipe.u.cli.deps.dynamic,
							 norm);
				if (ret != 0) {
					free(norm);
					goto out_doc;
				}
				if (chg) {
					snprintf(todo_line, sizeof(todo_line),
						 "# TODO(rime-import): normalized dynamic dep '%s' -> '%s'\n",
						 orig, norm);
					ret = append_todo(&todos, &todos_len,
							  &todos_cap, todo_line);
					if (ret != 0) {
						free(norm);
						goto out_doc;
					}
				}
				free(norm);
			}
		}
	}

	recipe.u.cli.build.preset = infer_preset(&recipe.u.cli.deps.build);
	snprintf(bin_buf, sizeof(bin_buf), "bin/%s", recipe.package.name);
	ret = rime_str_list_push(&recipe.u.cli.outputs.bins, bin_buf);
	if (ret != 0)
		goto out_doc;

	ret = append_todo(&todos, &todos_len, &todos_cap,
			"# TODO(rime-import): Homebrew bottles are ignored; build preset was inferred from build_dependencies (cmake, meson, rust, else make); verify preset, flags, and [outputs].bins\n");
	if (ret != 0)
		goto out_doc;

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_doc;

	if (source_todo_len > 0) {
		ret = insert_comment_after_section(&toml_buf, &toml_len,
						   "[source]\n", source_todo);
		if (ret != 0)
			goto out_toml;
	}

	if (todos_len > 0) {
		char *combined = malloc(toml_len + todos_len + 2);

		if (!combined) {
			ret = -ENOMEM;
			goto out_toml;
		}
		memcpy(combined, toml_buf, toml_len);
		combined[toml_len] = '\n';
		memcpy(combined + toml_len + 1, todos, todos_len);
		combined[toml_len + 1 + todos_len] = '\0';
		free(toml_buf);
		toml_buf = combined;
		toml_len += todos_len + 1;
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
	free(todos);
	free(source_todo);
	free(json_buf);
	rime_recipe_free(&recipe);
out:
	return ret;
}
