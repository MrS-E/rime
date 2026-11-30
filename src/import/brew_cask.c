#include "import/brew_cask.h"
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

static int append_todo(char **buf, size_t *len, size_t *cap, const char *line)
{
	int ret = 0;
	size_t add_len = strlen(line);
	char *nb;
	size_t ncap;

	if (*len + add_len + 2 > *cap) {
		ncap = *cap == 0 ? 512 : *cap * 2;
		while (ncap < *len + add_len + 2)
			ncap *= 2;
		nb = realloc(*buf, ncap);
		if (!nb) {
			ret = -ENOMEM;
			goto out;
		}
		*buf = nb;
		*cap = ncap;
	}

	memcpy(*buf + *len, line, add_len);
	*len += add_len;
	(*buf)[(*len)++] = '\n';
	(*buf)[*len] = '\0';
out:
	return ret;
}

static void push_json_str_or_arr(struct rime_str_list *list, yyjson_val *val)
{
	size_t idx;
	size_t max;
	yyjson_val *item;

	if (!val)
		return;
	if (yyjson_is_str(val)) {
		rime_str_list_push(list, yyjson_get_str(val));
	} else if (yyjson_is_arr(val)) {
		yyjson_arr_foreach(val, idx, max, item) {
			if (yyjson_is_str(item))
				rime_str_list_push(list, yyjson_get_str(item));
		}
	}
}

static void parse_artifacts(yyjson_val *artifacts, struct rime_recipe *recipe,
			    bool *found_artifact,
			    char **todos, size_t *todo_len, size_t *todo_cap)
{
	size_t idx;
	size_t max;
	yyjson_val *entry;

	if (!artifacts || !yyjson_is_arr(artifacts))
		return;

	yyjson_arr_foreach(artifacts, idx, max, entry) {
		yyjson_val *v;

		if (!yyjson_is_obj(entry))
			continue;

		v = yyjson_obj_get(entry, "app");
		if (v && yyjson_is_arr(v) && yyjson_arr_size(v) > 0 &&
		    !*found_artifact) {
			yyjson_val *first = yyjson_arr_get_first(v);

			if (yyjson_is_str(first)) {
				recipe->u.cask.install_type = RIME_CASK_APP;
				free(recipe->u.cask.artifact);
				recipe->u.cask.artifact =
					strdup(yyjson_get_str(first));
				*found_artifact = true;
			}
		}

		v = yyjson_obj_get(entry, "pkg");
		if (v && yyjson_is_arr(v) && yyjson_arr_size(v) > 0 &&
		    !*found_artifact) {
			yyjson_val *first = yyjson_arr_get_first(v);

			if (yyjson_is_str(first)) {
				recipe->u.cask.install_type = RIME_CASK_PKG;
				free(recipe->u.cask.artifact);
				recipe->u.cask.artifact =
					strdup(yyjson_get_str(first));
				*found_artifact = true;
			}
		}

		v = yyjson_obj_get(entry, "binary");
		if (v && yyjson_is_arr(v)) {
			size_t bidx;
			size_t bmax;
			yyjson_val *bitem;

			yyjson_arr_foreach(v, bidx, bmax, bitem) {
				if (yyjson_is_str(bitem))
					rime_str_list_push(&recipe->u.cask.binaries,
							   yyjson_get_str(bitem));
			}
		}

		v = yyjson_obj_get(entry, "uninstall");
		if (v && yyjson_is_arr(v)) {
			size_t uidx;
			size_t umax;
			yyjson_val *uitem;

			yyjson_arr_foreach(v, uidx, umax, uitem) {
				if (!yyjson_is_obj(uitem))
					continue;
				push_json_str_or_arr(&recipe->u.cask.pkgutil_ids,
						     yyjson_obj_get(uitem, "pkgutil"));
				push_json_str_or_arr(&recipe->u.cask.delete_paths,
						     yyjson_obj_get(uitem, "delete"));
				if (yyjson_obj_get(uitem, "quit") ||
				    yyjson_obj_get(uitem, "launchctl") ||
				    yyjson_obj_get(uitem, "script")) {
					append_todo(todos, todo_len, todo_cap,
						    "# TODO(rime-import): review uninstall quit/launchctl/script directives");
				}
			}
		}

		v = yyjson_obj_get(entry, "zap");
		if (v && yyjson_is_arr(v)) {
			size_t zidx;
			size_t zmax;
			yyjson_val *zitem;

			yyjson_arr_foreach(v, zidx, zmax, zitem) {
				if (!yyjson_is_obj(zitem))
					continue;
				push_json_str_or_arr(&recipe->u.cask.zap,
						     yyjson_obj_get(zitem, "trash"));
				push_json_str_or_arr(&recipe->u.cask.zap,
						     yyjson_obj_get(zitem, "rmdir"));
				push_json_str_or_arr(&recipe->u.cask.zap,
						     yyjson_obj_get(zitem, "delete"));
			}
		}
	}
}

int rime_import_brew_cask(const char *token_or_path,
			  char **out_toml, size_t *out_len,
			  char *err, size_t err_cap)
{
	int ret = 0;
	char *json_buf = NULL;
	size_t json_len = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *v;
	struct rime_recipe recipe;
	char url_buf[512];
	char origin_buf[256];
	char *todos = NULL;
	size_t todo_len = 0;
	size_t todo_cap = 0;
	char *toml_buf = NULL;
	size_t toml_len = 0;
	bool found_artifact = false;
	const char *token_str = NULL;

	if (!token_or_path || !*token_or_path || !out_toml) {
		ret = -EINVAL;
		goto out;
	}
	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	rime_recipe_init(&recipe, RIME_RECIPE_CASK);

	if (access(token_or_path, R_OK) == 0) {
		ret = rime_fs_read_file(token_or_path, &json_buf, &json_len);
		if (ret != 0) {
			set_err(err, err_cap, "failed to read %s: %s",
				token_or_path, strerror(-ret));
			goto out_recipe;
		}
	} else {
		snprintf(url_buf, sizeof(url_buf),
			 "https://formulae.brew.sh/api/cask/%s.json",
			 token_or_path);
		ret = rime_fetch_url_to_buf(url_buf, &json_buf, &json_len,
					    err, err_cap);
		if (ret != 0)
			goto out_recipe;
	}

	doc = yyjson_read(json_buf, json_len, 0);
	if (!doc) {
		set_err(err, err_cap, "failed to parse Homebrew cask JSON");
		ret = -EINVAL;
		goto out_recipe;
	}

	root = yyjson_doc_get_root(doc);
	if (!yyjson_is_obj(root)) {
		set_err(err, err_cap, "Homebrew cask JSON root is not an object");
		ret = -EINVAL;
		goto out_doc;
	}

	v = yyjson_obj_get(root, "token");
	token_str = yyjson_is_str(v) ? yyjson_get_str(v) : token_or_path;
	recipe.package.name = strdup(token_str);

	v = yyjson_obj_get(root, "version");
	if (yyjson_is_str(v))
		recipe.package.upstream_version = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "desc");
	if (yyjson_is_str(v))
		recipe.package.description = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "homepage");
	if (yyjson_is_str(v))
		recipe.package.homepage = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "url");
	if (yyjson_is_str(v))
		recipe.source.url = strdup(yyjson_get_str(v));

	v = yyjson_obj_get(root, "sha256");
	if (yyjson_is_str(v) && is_valid_sha256_hex(yyjson_get_str(v))) {
		recipe.source.sha256 = strdup(yyjson_get_str(v));
	} else {
		recipe.source.sha256 = strdup(PLACEHOLDER_SHA256);
		append_todo(&todos, &todo_len, &todo_cap,
			    "# TODO(rime-import): sha256 was missing or 'no_check'; verify checksum manually");
	}

	recipe.source.importer = strdup("brew-cask");
	snprintf(origin_buf, sizeof(origin_buf), "homebrew/cask:%s", token_str);
	recipe.source.origin_ref = strdup(origin_buf);

	v = yyjson_obj_get(root, "auto_updates");
	if (yyjson_is_bool(v))
		recipe.u.cask.auto_updates = yyjson_get_bool(v);

	parse_artifacts(yyjson_obj_get(root, "artifacts"), &recipe,
			&found_artifact, &todos, &todo_len, &todo_cap);

	if (!found_artifact) {
		set_err(err, err_cap,
			"Homebrew cask '%s' has no supported app or pkg artifact",
			token_str);
		ret = -EINVAL;
		goto out_doc;
	}

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_doc;

	if (todo_len > 0) {
		char *combined = malloc(toml_len + todo_len + 2);

		if (!combined) {
			ret = -ENOMEM;
			goto out_toml;
		}
		memcpy(combined, toml_buf, toml_len);
		combined[toml_len] = '\n';
		memcpy(combined + toml_len + 1, todos, todo_len);
		combined[toml_len + 1 + todo_len] = '\0';
		free(toml_buf);
		toml_buf = combined;
		toml_len += 1 + todo_len;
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
	free(json_buf);
	rime_recipe_free(&recipe);
out:
	return ret;
}
