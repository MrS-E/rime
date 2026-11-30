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

static bool is_valid_brew_token(const char *s)
{
	bool ok = true;
	size_t i;

	if (!s || !*s || strlen(s) > 128 ||
	    !isalnum((unsigned char)s[0]) || strstr(s, "..") != NULL) {
		ok = false;
		goto out;
	}
	for (i = 0; s[i]; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!(isalnum(c) || c == '-' || c == '_' || c == '.' ||
		      c == '+')) {
			ok = false;
			goto out;
		}
	}
out:
	return ok;
}

static int dup_json_string(char **out, yyjson_val *val)
{
	int ret = 0;

	if (yyjson_is_str(val)) {
		*out = strdup(yyjson_get_str(val));
		if (!*out)
			ret = -ENOMEM;
	}
	return ret;
}

static bool is_valid_sha256_hex(const char *s)
{
	bool valid = true;
	size_t i;

	if (!s || strlen(s) != 64) {
		valid = false;
		goto out;
	}
	for (i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			valid = false;
			goto out;
		}
	}
out:
	return valid;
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

static int push_json_str_or_arr(struct rime_str_list *list, yyjson_val *val)
{
	int ret = 0;
	size_t idx;
	size_t max;
	yyjson_val *item;

	if (!val)
		goto out;
	if (yyjson_is_str(val)) {
		ret = rime_str_list_push(list, yyjson_get_str(val));
	} else if (yyjson_is_arr(val)) {
		yyjson_arr_foreach(val, idx, max, item) {
			if (yyjson_is_str(item)) {
				ret = rime_str_list_push(list,
							 yyjson_get_str(item));
				if (ret != 0)
					goto out;
			}
		}
	}
out:
	return ret;
}

static int parse_artifacts(yyjson_val *artifacts, struct rime_recipe *recipe,
			   bool *found_artifact,
			   struct rime_str_list *raw_binaries,
			   struct rime_str_list *binary_targets,
			   char **todos, size_t *todo_len, size_t *todo_cap)
{
	int ret = 0;
	size_t idx;
	size_t max;
	yyjson_val *entry;

	if (!artifacts || !yyjson_is_arr(artifacts))
		goto out;

	yyjson_arr_foreach(artifacts, idx, max, entry) {
		yyjson_val *v;

		if (!yyjson_is_obj(entry))
			continue;

		v = yyjson_obj_get(entry, "app");
		if (v && yyjson_is_arr(v) && yyjson_arr_size(v) > 0 &&
		    !*found_artifact) {
			yyjson_val *first = yyjson_arr_get_first(v);

			if (yyjson_is_str(first)) {
				char *artifact = strdup(yyjson_get_str(first));

				if (!artifact) {
					ret = -ENOMEM;
					goto out;
				}
				recipe->u.cask.install_type = RIME_CASK_APP;
				free(recipe->u.cask.artifact);
				recipe->u.cask.artifact = artifact;
				*found_artifact = true;
			}
		}

		v = yyjson_obj_get(entry, "pkg");
		if (v && yyjson_is_arr(v) && yyjson_arr_size(v) > 0 &&
		    !*found_artifact) {
			yyjson_val *first = yyjson_arr_get_first(v);

			if (yyjson_is_str(first)) {
				char *artifact = strdup(yyjson_get_str(first));

				if (!artifact) {
					ret = -ENOMEM;
					goto out;
				}
				recipe->u.cask.install_type = RIME_CASK_PKG;
				free(recipe->u.cask.artifact);
				recipe->u.cask.artifact = artifact;
				*found_artifact = true;
			}
		}

		v = yyjson_obj_get(entry, "binary");
		if (v && yyjson_is_arr(v)) {
			size_t bidx;
			size_t bmax;
			yyjson_val *bitem;

			yyjson_arr_foreach(v, bidx, bmax, bitem) {
				if (yyjson_is_str(bitem)) {
					ret = rime_str_list_push(raw_binaries,
								 yyjson_get_str(bitem));
				} else if (yyjson_is_obj(bitem)) {
					yyjson_val *target = yyjson_obj_get(bitem,
									    "target");

					if (yyjson_is_str(target))
						ret = rime_str_list_push(binary_targets,
									 yyjson_get_str(target));
				}
				if (ret != 0)
					goto out;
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
				ret = push_json_str_or_arr(
					&recipe->u.cask.pkgutil_ids,
					yyjson_obj_get(uitem, "pkgutil"));
				if (ret == 0)
					ret = push_json_str_or_arr(
						&recipe->u.cask.delete_paths,
						yyjson_obj_get(uitem, "delete"));
				if (ret != 0)
					goto out;
				if (yyjson_obj_get(uitem, "quit") ||
				    yyjson_obj_get(uitem, "launchctl") ||
				    yyjson_obj_get(uitem, "script")) {
					ret = append_todo(todos, todo_len, todo_cap,
						"# TODO(rime-import): review uninstall quit/launchctl/script directives");
					if (ret != 0)
						goto out;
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
				ret = push_json_str_or_arr(&recipe->u.cask.zap,
							   yyjson_obj_get(zitem, "trash"));
				if (ret == 0)
					ret = push_json_str_or_arr(
						&recipe->u.cask.zap,
						yyjson_obj_get(zitem, "rmdir"));
				if (ret == 0)
					ret = push_json_str_or_arr(
						&recipe->u.cask.zap,
						yyjson_obj_get(zitem, "delete"));
				if (ret != 0)
					goto out;
			}
		}
	}
out:
	return ret;
}

static int insert_source_todo(char **toml_buf, size_t *toml_len,
			      const char *comment)
{
	int ret = 0;
	char *section;
	char *updated;
	size_t offset;
	size_t comment_len;

	section = strstr(*toml_buf, "[source]\n");
	if (!section || !comment || !*comment)
		goto out;
	offset = (size_t)(section - *toml_buf) + strlen("[source]\n");
	comment_len = strlen(comment);
	updated = malloc(*toml_len + comment_len + 1);
	if (!updated) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(updated, *toml_buf, offset);
	memcpy(updated + offset, comment, comment_len);
	memcpy(updated + offset + comment_len, *toml_buf + offset,
	       *toml_len - offset);
	*toml_len += comment_len;
	updated[*toml_len] = '\0';
	free(*toml_buf);
	*toml_buf = updated;
out:
	return ret;
}

static int normalize_cask_binaries(struct rime_recipe *recipe,
				   const struct rime_str_list *raw_binaries,
				   const struct rime_str_list *targets,
				   char **todos, size_t *todo_len,
				   size_t *todo_cap)
{
	int ret = 0;
	size_t i;
	const char *appdir = "$APPDIR/";

	for (i = 0; i < raw_binaries->count; i++) {
		const char *raw = raw_binaries->items[i];
		const char *relative = raw;
		size_t appdir_len = strlen(appdir);

		if (strncmp(raw, appdir, appdir_len) == 0) {
			const char *artifact = recipe->u.cask.artifact;
			size_t artifact_len = artifact ? strlen(artifact) : 0;

			if (!artifact || strncmp(raw + appdir_len, artifact,
						 artifact_len) != 0 ||
			    raw[appdir_len + artifact_len] != '/') {
				ret = append_todo(todos, todo_len, todo_cap,
					"# TODO(rime-import): skipped binary outside the selected app artifact");
				if (ret != 0)
					goto out;
				continue;
			}
			relative = raw + appdir_len + artifact_len + 1;
		} else if (raw[0] == '/' || raw[0] == '$') {
			ret = append_todo(todos, todo_len, todo_cap,
				"# TODO(rime-import): skipped binary path not relative to the selected app artifact");
			if (ret != 0)
				goto out;
			continue;
		}

		if (!*relative || strstr(relative, "../") != NULL ||
		    strcmp(relative, "..") == 0) {
			ret = append_todo(todos, todo_len, todo_cap,
				"# TODO(rime-import): skipped unsafe cask binary path");
			if (ret != 0)
				goto out;
			continue;
		}
		ret = rime_str_list_push(&recipe->u.cask.binaries, relative);
		if (ret != 0)
			goto out;
	}

	for (i = 0; i < targets->count; i++) {
		const char *target = targets->items[i];
		const char *base = strrchr(target, '/');
		size_t j;
		bool matched = false;

		base = base ? base + 1 : target;
		for (j = 0; j < recipe->u.cask.binaries.count; j++) {
			const char *binary = recipe->u.cask.binaries.items[j];
			const char *binary_base = strrchr(binary, '/');

			binary_base = binary_base ? binary_base + 1 : binary;
			if (strcmp(base, binary_base) == 0) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			char line[512];

			snprintf(line, sizeof(line),
				 "# TODO(rime-import): Homebrew binary target '%s' is an alias that the recipe format cannot express",
				 target);
			ret = append_todo(todos, todo_len, todo_cap, line);
			if (ret != 0)
				goto out;
		}
	}
out:
	return ret;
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
	struct rime_str_list raw_binaries = { 0 };
	struct rime_str_list binary_targets = { 0 };
	char url_buf[512];
	char origin_buf[256];
	char *todos = NULL;
	size_t todo_len = 0;
	size_t todo_cap = 0;
	char *source_todo = NULL;
	size_t source_todo_len = 0;
	size_t source_todo_cap = 0;
	char *toml_buf = NULL;
	size_t toml_len = 0;
	bool found_artifact = false;
	const char *token_str = NULL;
	int n;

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
		if (!is_valid_brew_token(token_or_path)) {
			set_err(err, err_cap, "invalid Homebrew cask token '%s'",
				token_or_path);
			ret = -EINVAL;
			goto out_recipe;
		}
		n = snprintf(url_buf, sizeof(url_buf),
			     "https://formulae.brew.sh/api/cask/%s.json",
			     token_or_path);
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
	if (!is_valid_brew_token(token_str)) {
		set_err(err, err_cap, "invalid or missing Homebrew cask token");
		ret = -EINVAL;
		goto out_doc;
	}
	ret = dup_json_string(&recipe.package.name, v);
	if (ret == 0 && !recipe.package.name) {
		recipe.package.name = strdup(token_str);
		if (!recipe.package.name)
			ret = -ENOMEM;
	}
	if (ret != 0)
		goto out_doc;

	v = yyjson_obj_get(root, "version");
	ret = dup_json_string(&recipe.package.upstream_version, v);
	if (ret != 0)
		goto out_doc;

	v = yyjson_obj_get(root, "desc");
	ret = dup_json_string(&recipe.package.description, v);
	if (ret != 0)
		goto out_doc;

	v = yyjson_obj_get(root, "homepage");
	ret = dup_json_string(&recipe.package.homepage, v);
	if (ret != 0)
		goto out_doc;

	v = yyjson_obj_get(root, "url");
	ret = dup_json_string(&recipe.source.url, v);
	if (ret != 0)
		goto out_doc;

	v = yyjson_obj_get(root, "sha256");
	if (yyjson_is_str(v) && is_valid_sha256_hex(yyjson_get_str(v))) {
		recipe.source.sha256 = strdup(yyjson_get_str(v));
	} else {
		recipe.source.sha256 = strdup(PLACEHOLDER_SHA256);
		ret = append_todo(&source_todo, &source_todo_len,
				  &source_todo_cap,
				  "# TODO(rime-import): sha256 was missing or 'no_check'; replace placeholder with verified checksum before installing");
		if (ret != 0)
			goto out_doc;
	}
	if (!recipe.source.sha256) {
		ret = -ENOMEM;
		goto out_doc;
	}

	recipe.source.importer = strdup("brew-cask");
	if (!recipe.source.importer) {
		ret = -ENOMEM;
		goto out_doc;
	}
	n = snprintf(origin_buf, sizeof(origin_buf), "homebrew/cask:%s",
		     token_str);
	if (n < 0 || (size_t)n >= sizeof(origin_buf)) {
		ret = -ENAMETOOLONG;
		goto out_doc;
	}
	recipe.source.origin_ref = strdup(origin_buf);
	if (!recipe.source.origin_ref) {
		ret = -ENOMEM;
		goto out_doc;
	}

	v = yyjson_obj_get(root, "auto_updates");
	if (yyjson_is_bool(v))
		recipe.u.cask.auto_updates = yyjson_get_bool(v);

	ret = parse_artifacts(yyjson_obj_get(root, "artifacts"), &recipe,
			      &found_artifact, &raw_binaries, &binary_targets,
			      &todos, &todo_len, &todo_cap);
	if (ret != 0)
		goto out_doc;

	if (!found_artifact) {
		set_err(err, err_cap,
			"Homebrew cask '%s' has no supported app or pkg artifact",
			token_str);
		ret = -EINVAL;
		goto out_doc;
	}
	if (recipe.u.cask.install_type == RIME_CASK_APP) {
		ret = normalize_cask_binaries(&recipe, &raw_binaries,
					      &binary_targets, &todos,
					      &todo_len, &todo_cap);
		if (ret != 0)
			goto out_doc;
	}

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_doc;
	if (source_todo_len > 0) {
		ret = insert_source_todo(&toml_buf, &toml_len, source_todo);
		if (ret != 0)
			goto out_toml;
	}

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
	free(source_todo);
	free(json_buf);
	rime_str_list_free(&raw_binaries);
	rime_str_list_free(&binary_targets);
	rime_recipe_free(&recipe);
out:
	return ret;
}
