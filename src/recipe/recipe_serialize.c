#include "recipe/recipe.h"
#include "core/fs.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sb {
	char *data;
	size_t len;
	size_t cap;
};

static int sb_reserve(struct sb *b, size_t extra)
{
	int ret = 0;
	size_t need;
	size_t new_cap;
	char *grown;

	if (extra > SIZE_MAX - b->len - 1) {
		ret = -ENOMEM;
		goto out;
	}

	need = b->len + extra + 1;
	if (need <= b->cap)
		goto out;

	new_cap = b->cap ? b->cap : 512;
	while (new_cap < need) {
		if (new_cap > SIZE_MAX / 2) {
			new_cap = need;
			break;
		}
		new_cap *= 2;
	}

	grown = realloc(b->data, new_cap);
	if (!grown) {
		ret = -ENOMEM;
		goto out;
	}

	b->data = grown;
	b->cap = new_cap;
out:
	return ret;
}

static int sb_append_n(struct sb *b, const char *s, size_t n)
{
	int ret = 0;

	if (n > 0) {
		ret = sb_reserve(b, n);
		if (ret < 0)
			goto out;
		memcpy(b->data + b->len, s, n);
		b->len += n;
		b->data[b->len] = '\0';
	} else if (!b->data) {
		ret = sb_reserve(b, 0);
		if (ret == 0)
			b->data[0] = '\0';
	}
out:
	return ret;
}

static int sb_append(struct sb *b, const char *s)
{
	return sb_append_n(b, s, strlen(s));
}

static int sb_printf(struct sb *b, const char *fmt, ...)
{
	int ret = 0;
	va_list ap;
	va_list ap_copy;
	int n;

	va_start(ap, fmt);
	va_copy(ap_copy, ap);
	n = vsnprintf(NULL, 0, fmt, ap_copy);
	va_end(ap_copy);

	if (n < 0) {
		ret = -EINVAL;
		goto out;
	}

	ret = sb_reserve(b, (size_t)n);
	if (ret < 0)
		goto out;

	vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
	b->len += (size_t)n;
out:
	va_end(ap);
	return ret;
}

static int sb_append_toml_str(struct sb *b, const char *s)
{
	int ret = 0;
	const unsigned char *p;

	ret = sb_append_n(b, "\"", 1);
	if (ret < 0)
		goto out;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		char esc[8];

		switch (*p) {
		case '\\':
			ret = sb_append_n(b, "\\\\", 2);
			break;
		case '"':
			ret = sb_append_n(b, "\\\"", 2);
			break;
		case '\b':
			ret = sb_append_n(b, "\\b", 2);
			break;
		case '\t':
			ret = sb_append_n(b, "\\t", 2);
			break;
		case '\n':
			ret = sb_append_n(b, "\\n", 2);
			break;
		case '\f':
			ret = sb_append_n(b, "\\f", 2);
			break;
		case '\r':
			ret = sb_append_n(b, "\\r", 2);
			break;
		default:
			if (*p < 0x20 || *p == 0x7f) {
				snprintf(esc, sizeof(esc), "\\u%04x", *p);
				ret = sb_append(b, esc);
			} else {
				ret = sb_append_n(b, (const char *)p, 1);
			}
			break;
		}
		if (ret < 0)
			goto out;
	}

	ret = sb_append_n(b, "\"", 1);
out:
	return ret;
}

static int sb_append_kv_str(struct sb *b, const char *key, const char *val)
{
	int ret = 0;

	ret = sb_printf(b, "%s = ", key);
	if (ret < 0)
		goto out;

	ret = sb_append_toml_str(b, val);
	if (ret < 0)
		goto out;

	ret = sb_append_n(b, "\n", 1);
out:
	return ret;
}

static int sb_append_kv_lower_hex(struct sb *b, const char *key,
				  const char *hex)
{
	int ret = 0;
	size_t i;
	char buf[128];
	size_t len;

	len = strlen(hex);
	if (len >= sizeof(buf)) {
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < len; i++)
		buf[i] = (char)tolower((unsigned char)hex[i]);
	buf[len] = '\0';

	ret = sb_append_kv_str(b, key, buf);
out:
	return ret;
}

static int sb_append_kv_list(struct sb *b, const char *key,
			     const struct rime_str_list *list)
{
	int ret = 0;
	size_t i;

	ret = sb_printf(b, "%s = [", key);
	if (ret < 0)
		goto out;

	for (i = 0; i < list->count; i++) {
		if (i > 0) {
			ret = sb_append_n(b, ", ", 2);
			if (ret < 0)
				goto out;
		}
		ret = sb_append_toml_str(b, list->items[i]);
		if (ret < 0)
			goto out;
	}

	ret = sb_append_n(b, "]\n", 2);
out:
	return ret;
}

static int serialize_cli(struct sb *b, const struct rime_recipe *recipe)
{
	int ret = 0;
	const struct rime_recipe_deps *deps = &recipe->u.cli.deps;
	const struct rime_recipe_build *bld = &recipe->u.cli.build;
	const struct rime_recipe_outputs *outs = &recipe->u.cli.outputs;

	ret = sb_append(b, "\n[deps]\n");
	if (ret < 0)
		goto out;
	ret = sb_append_kv_list(b, "build", &deps->build);
	if (ret < 0)
		goto out;
	ret = sb_append_kv_list(b, "static", &deps->static_deps);
	if (ret < 0)
		goto out;
	ret = sb_append_kv_list(b, "dynamic", &deps->dynamic);
	if (ret < 0)
		goto out;

	ret = sb_append(b, "\n[build]\n");
	if (ret < 0)
		goto out;
	ret = sb_append_kv_str(b, "preset", rime_build_preset_str(bld->preset));
	if (ret < 0)
		goto out;
	if (bld->flags.count > 0) {
		ret = sb_append_kv_list(b, "flags", &bld->flags);
		if (ret < 0)
			goto out;
	}
	if (bld->pre_build) {
		ret = sb_append_kv_str(b, "pre_build", bld->pre_build);
		if (ret < 0)
			goto out;
	}
	if (bld->build) {
		ret = sb_append_kv_str(b, "build", bld->build);
		if (ret < 0)
			goto out;
	}
	if (bld->install) {
		ret = sb_append_kv_str(b, "install", bld->install);
		if (ret < 0)
			goto out;
	}

	ret = sb_append(b, "\n[outputs]\n");
	if (ret < 0)
		goto out;
	ret = sb_append_kv_list(b, "bins", &outs->bins);
out:
	return ret;
}

static int serialize_cask(struct sb *b, const struct rime_recipe *recipe)
{
	int ret = 0;
	const struct rime_recipe_cask *cask = &recipe->u.cask;

	ret = sb_append(b, "\n[cask]\n");
	if (ret < 0)
		goto out;
	ret = sb_append_kv_str(b, "install_type",
			       rime_cask_install_type_str(cask->install_type));
	if (ret < 0)
		goto out;
	ret = sb_append_kv_str(b, "artifact", cask->artifact);
	if (ret < 0)
		goto out;
	ret = sb_printf(b, "auto_updates = %s\n",
			cask->auto_updates ? "true" : "false");
	if (ret < 0)
		goto out;

	if (cask->pkgutil_ids.count > 0) {
		ret = sb_append_kv_list(b, "pkgutil_ids", &cask->pkgutil_ids);
		if (ret < 0)
			goto out;
	}
	if (cask->delete_paths.count > 0) {
		ret = sb_append_kv_list(b, "delete", &cask->delete_paths);
		if (ret < 0)
			goto out;
	}
	if (cask->binaries.count > 0) {
		ret = sb_append_kv_list(b, "binaries", &cask->binaries);
		if (ret < 0)
			goto out;
	}
	if (cask->zap.count > 0) {
		ret = sb_append_kv_list(b, "zap", &cask->zap);
		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

int rime_recipe_serialize(const struct rime_recipe *recipe,
			  char **out_toml, size_t *out_len,
			  char *err, size_t err_cap)
{
	int ret = 0;
	struct sb b = { 0 };

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!recipe || !out_toml) {
		if (err && err_cap > 0)
			snprintf(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	ret = rime_recipe_validate(recipe, err, err_cap);
	if (ret < 0)
		goto out;

	ret = sb_append(&b, "[package]\n");
	if (ret < 0)
		goto out_free;
	ret = sb_append_kv_str(&b, "name", recipe->package.name);
	if (ret < 0)
		goto out_free;
	ret = sb_append_kv_str(&b, "kind",
			       rime_recipe_kind_str(recipe->package.kind));
	if (ret < 0)
		goto out_free;
	ret = sb_append_kv_str(&b, "upstream_version",
			       recipe->package.upstream_version);
	if (ret < 0)
		goto out_free;
	ret = sb_printf(&b, "revision = %" PRId64 "\n",
			recipe->package.revision);
	if (ret < 0)
		goto out_free;
	if (recipe->package.license) {
		ret = sb_append_kv_str(&b, "license", recipe->package.license);
		if (ret < 0)
			goto out_free;
	}
	if (recipe->package.description) {
		ret = sb_append_kv_str(&b, "description",
				       recipe->package.description);
		if (ret < 0)
			goto out_free;
	}
	if (recipe->package.homepage) {
		ret = sb_append_kv_str(&b, "homepage",
				       recipe->package.homepage);
		if (ret < 0)
			goto out_free;
	}

	ret = sb_append(&b, "\n[source]\n");
	if (ret < 0)
		goto out_free;
	ret = sb_append_kv_str(&b, "url", recipe->source.url);
	if (ret < 0)
		goto out_free;
	ret = sb_append_kv_lower_hex(&b, "sha256", recipe->source.sha256);
	if (ret < 0)
		goto out_free;
	if (recipe->source.importer) {
		ret = sb_append_kv_str(&b, "importer", recipe->source.importer);
		if (ret < 0)
			goto out_free;
	}
	if (recipe->source.origin_ref) {
		ret = sb_append_kv_str(&b, "origin_ref",
				       recipe->source.origin_ref);
		if (ret < 0)
			goto out_free;
	}

	if (recipe->package.kind == RIME_RECIPE_CLI)
		ret = serialize_cli(&b, recipe);
	else
		ret = serialize_cask(&b, recipe);

	if (ret < 0)
		goto out_free;

	*out_toml = b.data;
	if (out_len)
		*out_len = b.len;
	b.data = NULL;

out_free:
	free(b.data);
	if (ret == -ENOMEM && err && err_cap > 0 && err[0] == '\0')
		snprintf(err, err_cap, "out of memory");
out:
	return ret;
}

int rime_recipe_write_file(const char *path, const struct rime_recipe *recipe,
			   char *err, size_t err_cap)
{
	int ret = 0;
	char *toml = NULL;
	size_t len = 0;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!path || !recipe) {
		if (err && err_cap > 0)
			snprintf(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_recipe_serialize(recipe, &toml, &len, err, err_cap);
	if (ret < 0)
		goto out;

	ret = rime_fs_write_file_atomic(path, toml, len, 0644);
	if (ret < 0 && err && err_cap > 0)
		snprintf(err, err_cap, "failed to write '%s': %s",
			 path, strerror(-ret));

	free(toml);
out:
	return ret;
}
