#include "registry/registry.h"
#include "core/fs.h"
#include "core/hash.h"
#include "fetch/fetch.h"
#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "import/nix_ast.h"
#include "recipe/recipe.h"
#include "tomlc99/toml.h"
#include "yyjson/yyjson.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (!err || err_cap == 0)
		return;

	va_start(ap, fmt);
	vsnprintf(err, err_cap, fmt, ap);
	va_end(ap);
}

static bool is_safe_name(const char *name)
{
	size_t i;
	size_t len;

	if (!name || name[0] == '\0' || name[0] == '.')
		return false;

	len = strlen(name);
	if (len > 128 || strstr(name, "..") != NULL)
		return false;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (isalnum(c) || c == '.' || c == '_' || c == '-')
			continue;
		return false;
	}

	return true;
}

static bool is_valid_pkg_name(const char *name)
{
	size_t i;
	size_t len;

	if (!name || name[0] == '\0')
		return false;

	len = strlen(name);
	if (len > 128 || !isalnum((unsigned char)name[0]) ||
	    strstr(name, "..") != NULL)
		return false;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (isalnum(c) || c == '.' || c == '_' || c == '+' || c == '-')
			continue;
		return false;
	}

	return true;
}

static bool is_valid_registry_url(const char *url)
{
	const unsigned char *p;

	if (!url || url[0] == '\0')
		return false;

	for (p = (const unsigned char *)url; *p != '\0'; p++) {
		if (*p <= 0x20 || *p == 0x7f)
			return false;
	}

	if (strncmp(url, "https://", 8) == 0 && url[8] != '\0')
		return true;
	if (strncmp(url, "http://", 7) == 0 && url[7] != '\0')
		return true;
	if (strncmp(url, "file://", 7) == 0 && url[7] != '\0')
		return true;
	if (strncmp(url, "brew://", 7) == 0)
		return true;
	if (strncmp(url, "nixpkgs://", 10) == 0)
		return true;

	return false;
}

const char *rime_registry_type_str(enum rime_registry_type type)
{
	switch (type) {
	case RIME_REGISTRY_HTTP:
		return "http";
	case RIME_REGISTRY_BREW:
		return "brew";
	case RIME_REGISTRY_NIXPKGS:
		return "nixpkgs";
	default:
		return "http";
	}
}

int rime_registry_type_from_str(const char *s, enum rime_registry_type *out)
{
	if (!s || !out)
		return -EINVAL;

	if (strcmp(s, "http") == 0) {
		*out = RIME_REGISTRY_HTTP;
		return 0;
	}
	if (strcmp(s, "brew") == 0) {
		*out = RIME_REGISTRY_BREW;
		return 0;
	}
	if (strcmp(s, "nixpkgs") == 0) {
		*out = RIME_REGISTRY_NIXPKGS;
		return 0;
	}

	return -EINVAL;
}

static enum rime_registry_type infer_registry_type_from_url(const char *url)
{
	if (url && strncmp(url, "brew://", 7) == 0)
		return RIME_REGISTRY_BREW;
	if (url && strncmp(url, "nixpkgs://", 10) == 0)
		return RIME_REGISTRY_NIXPKGS;
	return RIME_REGISTRY_HTTP;
}

static int cmp_str_ptr(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;

	return strcmp(sa, sb);
}

void rime_registry_entries_free(struct rime_registry_entry *entries,
				size_t count)
{
	size_t i;

	if (!entries)
		return;

	for (i = 0; i < count; i++) {
		free(entries[i].name);
		free(entries[i].url);
	}
	free(entries);
}

void rime_registry_local_list_free(char **names, size_t count)
{
	size_t i;

	if (!names)
		return;

	for (i = 0; i < count; i++)
		free(names[i]);
	free(names);
}

int rime_registry_list(const struct rime_paths *paths,
		       struct rime_registry_entry **out_entries,
		       size_t *out_count, char *err, size_t err_cap)
{
	int ret = 0;
	char *buf = NULL;
	size_t len = 0;
	char errbuf[256];
	toml_table_t *root = NULL;
	toml_array_t *arr;
	int n;
	int i;
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;

	if (!paths || !out_entries || !out_count) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	*out_entries = NULL;
	*out_count = 0;

	ret = rime_fs_read_file(paths->registries_conf, &buf, &len);
	if (ret == -ENOENT) {
		ret = 0;
		goto out;
	}
	if (ret < 0) {
		set_err(err, err_cap, "failed to read %s: %s",
			paths->registries_conf, strerror(-ret));
		goto out;
	}

	if (memchr(buf, '\0', len) != NULL) {
		set_err(err, err_cap, "embedded NUL byte in %s",
			paths->registries_conf);
		ret = -EINVAL;
		goto out;
	}

	root = toml_parse(buf, errbuf, sizeof(errbuf));
	if (!root) {
		set_err(err, err_cap, "failed to parse %s: %s",
			paths->registries_conf, errbuf);
		ret = -EINVAL;
		goto out;
	}

	arr = toml_array_in(root, "registry");
	if (!arr) {
		if (toml_key_exists(root, "registry")) {
			set_err(err, err_cap,
				"'registry' in %s must be an array of tables",
				paths->registries_conf);
			ret = -EINVAL;
			goto out;
		}
		ret = 0;
		goto out;
	}

	n = toml_array_nelem(arr);
	if (n <= 0) {
		ret = 0;
		goto out;
	}

	entries = calloc((size_t)n, sizeof(*entries));
	if (!entries) {
		set_err(err, err_cap, "out of memory");
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < n; i++) {
		toml_table_t *tab = toml_table_at(arr, i);
		toml_datum_t d_name;
		toml_datum_t d_url;
		toml_datum_t d_type;
		toml_datum_t d_enabled;
		enum rime_registry_type reg_type;

		if (!tab) {
			set_err(err, err_cap, "invalid [[registry]] entry %d",
				i);
			ret = -EINVAL;
			goto out;
		}

		d_name = toml_string_in(tab, "name");
		d_url = toml_string_in(tab, "url");
		if (!d_name.ok || !d_url.ok) {
			free(d_name.u.s);
			free(d_url.u.s);
			set_err(err, err_cap,
				"[[registry]] entry %d missing name or url", i);
			ret = -EINVAL;
			goto out;
		}

		if (!is_safe_name(d_name.u.s)) {
			free(d_name.u.s);
			free(d_url.u.s);
			set_err(err, err_cap,
				"[[registry]] entry %d has invalid name", i);
			ret = -EINVAL;
			goto out;
		}
		if (!is_valid_registry_url(d_url.u.s)) {
			free(d_name.u.s);
			free(d_url.u.s);
			set_err(err, err_cap,
				"[[registry]] entry %d has invalid url", i);
			ret = -EINVAL;
			goto out;
		}

		for (size_t j = 0; j < count; j++) {
			if (strcmp(entries[j].name, d_name.u.s) == 0) {
				free(d_name.u.s);
				free(d_url.u.s);
				set_err(err, err_cap,
					"duplicate registry '%s' in %s",
					entries[j].name,
					paths->registries_conf);
				ret = -EINVAL;
				goto out;
			}
		}

		d_type = toml_string_in(tab, "type");
		if (toml_key_exists(tab, "type")) {
			if (!d_type.ok ||
			    rime_registry_type_from_str(d_type.u.s, &reg_type) < 0) {
				free(d_name.u.s);
				free(d_url.u.s);
				free(d_type.u.s);
				set_err(err, err_cap,
					"[[registry]] entry %d has invalid 'type'",
					i);
				ret = -EINVAL;
				goto out;
			}
			free(d_type.u.s);
		} else {
			reg_type = infer_registry_type_from_url(d_url.u.s);
		}

		d_enabled = toml_bool_in(tab, "enabled");
		if (toml_key_exists(tab, "enabled") && !d_enabled.ok) {
			free(d_name.u.s);
			free(d_url.u.s);
			set_err(err, err_cap,
				"[[registry]] entry %d has non-boolean 'enabled'",
				i);
			ret = -EINVAL;
			goto out;
		}

		entries[count].name = d_name.u.s;
		entries[count].url = d_url.u.s;
		entries[count].type = reg_type;
		entries[count].enabled = d_enabled.ok ? (bool)d_enabled.u.b : true;
		count++;
	}

	*out_entries = entries;
	*out_count = count;
	entries = NULL;
	count = 0;
	ret = 0;

out:
	rime_registry_entries_free(entries, count);
	if (root)
		toml_free(root);
	free(buf);
	return ret;
}

static int append_escaped_toml_str(char **buf, size_t *len, size_t *cap,
				   const char *s)
{
	const unsigned char *p;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		char esc_buf[8];
		const char *esc = NULL;
		size_t add_len = 1;

		switch (*p) {
		case '\\':
			esc = "\\\\";
			add_len = 2;
			break;
		case '"':
			esc = "\\\"";
			add_len = 2;
			break;
		case '\b':
			esc = "\\b";
			add_len = 2;
			break;
		case '\t':
			esc = "\\t";
			add_len = 2;
			break;
		case '\n':
			esc = "\\n";
			add_len = 2;
			break;
		case '\f':
			esc = "\\f";
			add_len = 2;
			break;
		case '\r':
			esc = "\\r";
			add_len = 2;
			break;
		default:
			if (*p < 0x20 || *p == 0x7f) {
				snprintf(esc_buf, sizeof(esc_buf),
					 "\\u%04x", *p);
				esc = esc_buf;
				add_len = strlen(esc_buf);
			} else {
				esc_buf[0] = (char)*p;
				esc_buf[1] = '\0';
				esc = esc_buf;
			}
			break;
		}

		if (*len + add_len + 1 > *cap) {
			size_t new_cap = (*cap == 0) ? 256 : (*cap * 2);
			char *nbuf;

			while (new_cap < *len + add_len + 1)
				new_cap *= 2;
			nbuf = realloc(*buf, new_cap);
			if (!nbuf)
				return -ENOMEM;
			*buf = nbuf;
			*cap = new_cap;
		}

		memcpy(*buf + *len, esc, add_len);
		*len += add_len;
		(*buf)[*len] = '\0';
	}

	return 0;
}

static int append_raw_str(char **buf, size_t *len, size_t *cap, const char *s)
{
	size_t add_len = strlen(s);

	if (*len + add_len + 1 > *cap) {
		size_t new_cap = (*cap == 0) ? 256 : (*cap * 2);
		char *nbuf;

		while (new_cap < *len + add_len + 1)
			new_cap *= 2;
		nbuf = realloc(*buf, new_cap);
		if (!nbuf)
			return -ENOMEM;
		*buf = nbuf;
		*cap = new_cap;
	}

	memcpy(*buf + *len, s, add_len);
	*len += add_len;
	(*buf)[*len] = '\0';
	return 0;
}

static int save_registries_conf(const struct rime_paths *paths,
				const struct rime_registry_entry *entries,
				size_t count, char *err, size_t err_cap)
{
	int ret = 0;
	char *buf = NULL;
	size_t len = 0;
	size_t cap = 0;
	size_t i;

	ret = rime_fs_mkdir_p(paths->registry_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create %s: %s",
			paths->registry_dir, strerror(-ret));
		goto out;
	}

	buf = malloc(1);
	if (!buf) {
		ret = -ENOMEM;
		set_err(err, err_cap, "out of memory");
		goto out;
	}
	buf[0] = '\0';
	cap = 1;

	for (i = 0; i < count; i++) {
		if (append_raw_str(&buf, &len, &cap, "[[registry]]\nname = \"") < 0 ||
		    append_escaped_toml_str(&buf, &len, &cap, entries[i].name) < 0 ||
		    append_raw_str(&buf, &len, &cap, "\"\nurl = \"") < 0 ||
		    append_escaped_toml_str(&buf, &len, &cap, entries[i].url) < 0 ||
		    append_raw_str(&buf, &len, &cap, "\"\ntype = \"") < 0 ||
		    append_raw_str(&buf, &len, &cap,
				   rime_registry_type_str(entries[i].type)) < 0 ||
		    append_raw_str(&buf, &len, &cap, "\"\nenabled = ") < 0 ||
		    append_raw_str(&buf, &len, &cap,
				   entries[i].enabled ? "true\n\n" : "false\n\n") < 0) {
			ret = -ENOMEM;
			set_err(err, err_cap, "out of memory");
			goto out;
		}
	}

	ret = rime_fs_write_file_atomic(paths->registries_conf, buf, len, 0644);
	if (ret < 0) {
		set_err(err, err_cap, "failed to write %s: %s",
			paths->registries_conf, strerror(-ret));
		goto out;
	}

out:
	free(buf);
	return ret;
}

int rime_registry_add_typed(const struct rime_paths *paths, const char *name,
			    const char *url, enum rime_registry_type type,
			    char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_registry_entry *entries = NULL;
	struct rime_registry_entry *new_entries = NULL;
	size_t count = 0;
	size_t i;

	if (!paths || !is_safe_name(name) || !is_valid_registry_url(url)) {
		set_err(err, err_cap, "invalid registry name or url");
		return -EINVAL;
	}
	if (type != RIME_REGISTRY_HTTP && type != RIME_REGISTRY_BREW &&
	    type != RIME_REGISTRY_NIXPKGS) {
		set_err(err, err_cap, "invalid registry type");
		return -EINVAL;
	}
	if (type == RIME_REGISTRY_HTTP &&
	    (strncmp(url, "brew://", 7) == 0 ||
	     strncmp(url, "nixpkgs://", 10) == 0)) {
		set_err(err, err_cap,
			"http registry cannot use brew:// or nixpkgs:// url");
		return -EINVAL;
	}

	ret = rime_registry_list(paths, &entries, &count, err, err_cap);
	if (ret < 0)
		goto out;

	for (i = 0; i < count; i++) {
		if (strcmp(entries[i].name, name) == 0) {
			set_err(err, err_cap, "registry '%s' already exists",
				name);
			ret = -EEXIST;
			goto out;
		}
	}

	new_entries = realloc(entries, (count + 1) * sizeof(*new_entries));
	if (!new_entries) {
		set_err(err, err_cap, "out of memory");
		ret = -ENOMEM;
		goto out;
	}
	entries = new_entries;

	entries[count].name = strdup(name);
	entries[count].url = strdup(url);
	entries[count].type = type;
	entries[count].enabled = true;
	if (!entries[count].name || !entries[count].url) {
		free(entries[count].name);
		free(entries[count].url);
		set_err(err, err_cap, "out of memory");
		ret = -ENOMEM;
		goto out;
	}
	count++;

	ret = save_registries_conf(paths, entries, count, err, err_cap);
out:
	rime_registry_entries_free(entries, count);
	return ret;
}

int rime_registry_add(const struct rime_paths *paths, const char *name,
		      const char *url, char *err, size_t err_cap)
{
	return rime_registry_add_typed(paths, name, url,
				       infer_registry_type_from_url(url),
				       err, err_cap);
}

int rime_registry_remove(const struct rime_paths *paths, const char *name,
			 char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;
	size_t i;
	size_t found = (size_t)-1;

	if (!paths || !is_safe_name(name)) {
		set_err(err, err_cap, "invalid registry name");
		return -EINVAL;
	}

	ret = rime_registry_list(paths, &entries, &count, err, err_cap);
	if (ret < 0)
		goto out;

	for (i = 0; i < count; i++) {
		if (strcmp(entries[i].name, name) == 0) {
			found = i;
			break;
		}
	}

	if (found == (size_t)-1) {
		set_err(err, err_cap, "registry '%s' not found", name);
		ret = -ENOENT;
		goto out;
	}

	free(entries[found].name);
	free(entries[found].url);
	for (i = found; i + 1 < count; i++)
		entries[i] = entries[i + 1];
	count--;

	ret = save_registries_conf(paths, entries, count, err, err_cap);
out:
	rime_registry_entries_free(entries, count);
	return ret;
}

int rime_registry_local_add(const struct rime_paths *paths,
			    const char *toml_text, char *out_path,
			    size_t out_cap, char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_recipe recipe;
	char dest_path[PATH_MAX];
	int n;

	if (!paths || !toml_text) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	memset(&recipe, 0, sizeof(recipe));

	ret = rime_recipe_load_string(toml_text, &recipe, err, err_cap);
	if (ret < 0)
		goto out;

	if (!is_valid_pkg_name(recipe.package.name)) {
		set_err(err, err_cap, "unsafe package name '%s'",
			recipe.package.name ? recipe.package.name : "");
		ret = -EINVAL;
		goto out;
	}

	n = snprintf(dest_path, sizeof(dest_path), "%s/%s.toml",
		     paths->local_registry_dir, recipe.package.name);
	if (n < 0 || (size_t)n >= sizeof(dest_path)) {
		set_err(err, err_cap, "recipe path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (out_path && out_cap > 0 && (size_t)n >= out_cap) {
		set_err(err, err_cap, "output buffer too small");
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdir_p(paths->local_registry_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create %s: %s",
			paths->local_registry_dir, strerror(-ret));
		goto out;
	}

	ret = rime_fs_write_file_atomic(dest_path, toml_text,
					strlen(toml_text), 0644);
	if (ret < 0) {
		set_err(err, err_cap, "failed to write %s: %s",
			dest_path, strerror(-ret));
		goto out;
	}

	if (out_path && out_cap > 0)
		memcpy(out_path, dest_path, (size_t)n + 1);

out:
	rime_recipe_free(&recipe);
	return ret;
}

int rime_registry_local_list(const struct rime_paths *paths, char ***out_names,
			     size_t *out_count, char *err, size_t err_cap)
{
	int ret = 0;
	DIR *dir = NULL;
	struct dirent *de;
	char **names = NULL;
	size_t count = 0;
	size_t cap = 0;

	if (!paths || !out_names || !out_count) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	*out_names = NULL;
	*out_count = 0;

	dir = opendir(paths->local_registry_dir);
	if (!dir) {
		if (errno == ENOENT)
			return 0;
		ret = -errno;
		set_err(err, err_cap, "failed to open %s: %s",
			paths->local_registry_dir, strerror(-ret));
		return ret;
	}

	for (;;) {
		size_t dlen;
		char full_path[PATH_MAX];
		struct stat st;
		char *pkg_name;
		char **new_names;
		int n;

		errno = 0;
		de = readdir(dir);
		if (!de) {
			if (errno != 0) {
				ret = -errno;
				set_err(err, err_cap, "failed to read %s: %s",
					paths->local_registry_dir,
					strerror(-ret));
				goto out;
			}
			break;
		}

		dlen = strlen(de->d_name);
		if (dlen <= 5 || strcmp(de->d_name + dlen - 5, ".toml") != 0)
			continue;

		n = snprintf(full_path, sizeof(full_path), "%s/%s",
			     paths->local_registry_dir, de->d_name);
		if (n < 0 || (size_t)n >= sizeof(full_path))
			continue;

		if (lstat(full_path, &st) != 0 || !S_ISREG(st.st_mode))
			continue;

		pkg_name = malloc(dlen - 5 + 1);
		if (!pkg_name) {
			ret = -ENOMEM;
			set_err(err, err_cap, "out of memory");
			goto out;
		}
		memcpy(pkg_name, de->d_name, dlen - 5);
		pkg_name[dlen - 5] = '\0';

		if (!is_valid_pkg_name(pkg_name)) {
			free(pkg_name);
			continue;
		}

		if (count == cap) {
			size_t new_cap = (cap == 0) ? 8 : (cap * 2);

			new_names = realloc(names, new_cap * sizeof(*new_names));
			if (!new_names) {
				free(pkg_name);
				ret = -ENOMEM;
				set_err(err, err_cap, "out of memory");
				goto out;
			}
			names = new_names;
			cap = new_cap;
		}

		names[count++] = pkg_name;
	}

	if (count > 1)
		qsort(names, count, sizeof(*names), cmp_str_ptr);

	*out_names = names;
	*out_count = count;
	names = NULL;
	count = 0;
	ret = 0;

out:
	if (dir)
		closedir(dir);
	rime_registry_local_list_free(names, count);
	return ret;
}

static bool is_valid_sha256_hex(const char *s)
{
	size_t i;

	if (!s || strlen(s) != RIME_SHA256_HEX_LEN)
		return false;

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!isxdigit(c))
			return false;
	}

	return true;
}

static bool is_safe_rel_url(const char *url)
{
	const char *p;

	if (!url || url[0] == '\0' || url[0] == '/')
		return false;

	for (p = url; *p != '\0'; p++) {
		unsigned char c = (unsigned char)*p;

		if (c <= 0x20 || c == 0x7f || c == '\\' ||
		    c == '?' || c == '#')
			return false;
	}

	if (strstr(url, "://") != NULL)
		return false;

	p = url;
	while (*p != '\0') {
		const char *slash = strchr(p, '/');
		size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);

		if (seg_len == 0 ||
		    (seg_len == 1 && p[0] == '.') ||
		    (seg_len == 2 && p[0] == '.' && p[1] == '.'))
			return false;

		if (!slash)
			break;
		p = slash + 1;
	}

	return true;
}

static const char *url_scheme(const char *url)
{
	if (!url)
		return NULL;
	if (strncmp(url, "https://", 8) == 0)
		return "https";
	if (strncmp(url, "http://", 7) == 0)
		return "http";
	if (strncmp(url, "file://", 7) == 0)
		return "file";
	return NULL;
}

static int join_registry_url(const char *base_url, const char *rel_or_abs,
			     char *out_url, size_t out_cap)
{
	size_t base_len;
	int n;

	if (is_valid_registry_url(rel_or_abs)) {
		const char *base_scheme = url_scheme(base_url);
		const char *rel_scheme = url_scheme(rel_or_abs);

		if (!base_scheme || !rel_scheme ||
		    strcmp(base_scheme, rel_scheme) != 0)
			return -EINVAL;

		n = snprintf(out_url, out_cap, "%s", rel_or_abs);
		if (n < 0 || (size_t)n >= out_cap)
			return -ENAMETOOLONG;
		return 0;
	}

	if (!is_safe_rel_url(rel_or_abs))
		return -EINVAL;

	base_len = strlen(base_url);
	while (base_len > 0 && base_url[base_len - 1] == '/')
		base_len--;

	n = snprintf(out_url, out_cap, "%.*s/%s", (int)base_len, base_url,
		     rel_or_abs);
	if (n < 0 || (size_t)n >= out_cap)
		return -ENAMETOOLONG;

	return 0;
}

static int validate_index_json(const char *buf, size_t len,
			       const char *registry_url,
			       char *err, size_t err_cap)
{
	yyjson_doc *doc;
	yyjson_val *root;
	yyjson_val *ver;
	yyjson_val *pkgs;
	size_t idx;
	size_t max;
	yyjson_val *pkg;
	int ret = 0;

	doc = yyjson_read(buf, len, 0);
	if (!doc) {
		set_err(err, err_cap, "invalid index.json: malformed JSON");
		return -EINVAL;
	}

	root = yyjson_doc_get_root(doc);
	if (!yyjson_is_obj(root)) {
		set_err(err, err_cap, "invalid index.json: root must be object");
		ret = -EINVAL;
		goto out;
	}

	ver = yyjson_obj_get(root, "version");
	if (!yyjson_is_int(ver) || yyjson_get_sint(ver) != 1) {
		set_err(err, err_cap,
			"invalid index.json: version must be integer 1");
		ret = -EINVAL;
		goto out;
	}

	pkgs = yyjson_obj_get(root, "packages");
	if (!yyjson_is_arr(pkgs)) {
		set_err(err, err_cap,
			"invalid index.json: packages must be an array");
		ret = -EINVAL;
		goto out;
	}

	yyjson_arr_foreach(pkgs, idx, max, pkg) {
		yyjson_val *v_name;
		yyjson_val *v_ver;
		yyjson_val *v_kind;
		yyjson_val *v_url;
		yyjson_val *v_sha;
		const char *name;
		const char *version;
		const char *recipe_url;

		if (!yyjson_is_obj(pkg)) {
			set_err(err, err_cap,
				"invalid index.json: package[%zu] must be object",
				idx);
			ret = -EINVAL;
			goto out;
		}

		v_name = yyjson_obj_get(pkg, "name");
		name = yyjson_get_str(v_name);
		if (!name || !is_valid_pkg_name(name)) {
			set_err(err, err_cap,
				"invalid index.json: package[%zu] invalid name",
				idx);
			ret = -EINVAL;
			goto out;
		}

		v_ver = yyjson_obj_get(pkg, "version");
		version = yyjson_get_str(v_ver);
		if (!version || version[0] == '\0') {
			set_err(err, err_cap,
				"invalid index.json: package[%zu] missing version",
				idx);
			ret = -EINVAL;
			goto out;
		}

		v_kind = yyjson_obj_get(pkg, "kind");
		if (v_kind) {
			const char *kind = yyjson_get_str(v_kind);

			if (!kind ||
			    (strcmp(kind, "cli") != 0 &&
			     strcmp(kind, "lib") != 0 &&
			     strcmp(kind, "cask") != 0)) {
				set_err(err, err_cap,
					"invalid index.json: package[%zu] invalid kind",
					idx);
				ret = -EINVAL;
				goto out;
			}
		}

		v_url = yyjson_obj_get(pkg, "recipe_url");
		recipe_url = yyjson_get_str(v_url);
		if (!recipe_url ||
		    (!is_valid_registry_url(recipe_url) &&
		     !is_safe_rel_url(recipe_url))) {
			set_err(err, err_cap,
				"invalid index.json: package[%zu] invalid recipe_url",
				idx);
			ret = -EINVAL;
			goto out;
		}
		if (is_valid_registry_url(recipe_url)) {
			const char *reg_scheme = url_scheme(registry_url);
			const char *rec_scheme = url_scheme(recipe_url);

			if (!reg_scheme || !rec_scheme ||
			    strcmp(reg_scheme, rec_scheme) != 0) {
				set_err(err, err_cap,
					"invalid index.json: package[%zu] recipe_url scheme mismatch",
					idx);
				ret = -EINVAL;
				goto out;
			}
		}

		v_sha = yyjson_obj_get(pkg, "sha256");
		if (v_sha) {
			const char *sha = yyjson_get_str(v_sha);

			if (!sha || !is_valid_sha256_hex(sha)) {
				set_err(err, err_cap,
					"invalid index.json: package[%zu] invalid sha256",
					idx);
				ret = -EINVAL;
				goto out;
			}
		}
	}

out:
	yyjson_doc_free(doc);
	return ret;
}

static int sync_single_registry(const struct rime_paths *paths,
				const struct rime_registry_entry *entry,
				char *err, size_t err_cap)
{
	int ret;
	char index_url[4096];
	char cache_path[PATH_MAX];
	char *buf = NULL;
	size_t len = 0;
	int n;

	ret = join_registry_url(entry->url, "index.json", index_url,
				sizeof(index_url));
	if (ret < 0) {
		set_err(err, err_cap, "registry '%s' has invalid URL",
			entry->name);
		return ret;
	}

	ret = rime_fetch_url_to_buf(index_url, &buf, &len, err, err_cap);
	if (ret < 0)
		return ret;

	ret = validate_index_json(buf, len, entry->url, err, err_cap);
	if (ret < 0)
		goto out;

	n = snprintf(cache_path, sizeof(cache_path), "%s/%s/index.json",
		     paths->registry_cache_dir, entry->name);
	if (n < 0 || (size_t)n >= sizeof(cache_path)) {
		ret = -ENAMETOOLONG;
		set_err(err, err_cap, "registry cache path too long");
		goto out;
	}

	ret = rime_fs_mkdir_parent(cache_path, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create cache dir for '%s': %s",
			entry->name, strerror(-ret));
		goto out;
	}

	ret = rime_fs_write_file_atomic(cache_path, buf, len, 0644);
	if (ret < 0) {
		set_err(err, err_cap, "failed to write %s: %s",
			cache_path, strerror(-ret));
		goto out;
	}

out:
	free(buf);
	return ret;
}

int rime_registry_sync_remote(const struct rime_paths *paths,
			      const char *registry_name,
			      char *err, size_t err_cap)
{
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;
	size_t i;
	bool found = false;
	int ret = 0;

	if (!paths) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	ret = rime_registry_list(paths, &entries, &count, err, err_cap);
	if (ret < 0)
		return ret;

	for (i = 0; i < count; i++) {
		if (registry_name != NULL &&
		    strcmp(entries[i].name, registry_name) != 0)
			continue;

		found = true;
		if (!entries[i].enabled) {
			if (registry_name != NULL) {
				set_err(err, err_cap,
					"registry '%s' is disabled",
					registry_name);
				ret = -EINVAL;
				break;
			}
			continue;
		}

		if (entries[i].type != RIME_REGISTRY_HTTP)
			continue;

		ret = sync_single_registry(paths, &entries[i], err, err_cap);
		if (ret < 0)
			break;
	}

	if (ret == 0 && registry_name != NULL && !found) {
		set_err(err, err_cap, "registry '%s' not found",
			registry_name);
		ret = -ENOENT;
	}

	rime_registry_entries_free(entries, count);
	return ret;
}

static bool hex_equal_ci(const char *a, const char *b)
{
	size_t i;

	for (i = 0; a[i] != '\0' && b[i] != '\0'; i++) {
		if (tolower((unsigned char)a[i]) !=
		    tolower((unsigned char)b[i]))
			return false;
	}

	return a[i] == '\0' && b[i] == '\0';
}

static int resolve_from_remote_entry(const struct rime_paths *paths,
				     const struct rime_registry_entry *entry,
				     const char *pkg_name,
				     char *out_recipe_path, size_t out_cap,
				     bool *out_found, bool *out_matched,
				     char *err, size_t err_cap)
{
	char index_path[PATH_MAX];
	char *index_buf = NULL;
	size_t index_len = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *pkgs;
	size_t idx;
	size_t max;
	yyjson_val *pkg;
	const char *recipe_url = NULL;
	const char *expected_sha = NULL;
	char full_url[4096];
	char *toml_buf = NULL;
	size_t toml_len = 0;
	struct rime_recipe rec;
	char cache_recipe_path[PATH_MAX];
	int n;
	int ret = 0;

	*out_found = false;
	*out_matched = false;

	n = snprintf(index_path, sizeof(index_path), "%s/%s/index.json",
		     paths->registry_cache_dir, entry->name);
	if (n < 0 || (size_t)n >= sizeof(index_path)) {
		set_err(err, err_cap, "registry index path too long");
		return -ENAMETOOLONG;
	}

	ret = rime_fs_read_file(index_path, &index_buf, &index_len);
	if (ret == -ENOENT) {
		ret = sync_single_registry(paths, entry, err, err_cap);
		if (ret < 0)
			return ret;
		ret = rime_fs_read_file(index_path, &index_buf, &index_len);
	}
	if (ret < 0) {
		set_err(err, err_cap, "failed to read %s: %s",
			index_path, strerror(-ret));
		return ret;
	}

	ret = validate_index_json(index_buf, index_len, entry->url,
				  err, err_cap);
	if (ret < 0)
		goto out;

	doc = yyjson_read(index_buf, index_len, 0);
	if (!doc) {
		ret = -EINVAL;
		set_err(err, err_cap, "failed to parse %s", index_path);
		goto out;
	}

	root = yyjson_doc_get_root(doc);
	pkgs = yyjson_obj_get(root, "packages");
	yyjson_arr_foreach(pkgs, idx, max, pkg) {
		const char *name = yyjson_get_str(yyjson_obj_get(pkg, "name"));

		if (name && strcmp(name, pkg_name) == 0) {
			recipe_url = yyjson_get_str(
				yyjson_obj_get(pkg, "recipe_url"));
			expected_sha = yyjson_get_str(
				yyjson_obj_get(pkg, "sha256"));
			break;
		}
	}

	if (!recipe_url) {
		ret = 0;
		goto out;
	}
	*out_matched = true;

	ret = join_registry_url(entry->url, recipe_url, full_url,
				sizeof(full_url));
	if (ret < 0) {
		set_err(err, err_cap,
			"invalid recipe_url '%s' in registry '%s'",
			recipe_url, entry->name);
		goto out;
	}

	ret = rime_fetch_url_to_buf(full_url, &toml_buf, &toml_len,
				    err, err_cap);
	if (ret < 0)
		goto out;

	if (expected_sha) {
		char actual_hex[RIME_SHA256_HEX_LEN + 1];

		ret = rime_sha256_buf(toml_buf, toml_len, actual_hex);
		if (ret < 0) {
			set_err(err, err_cap, "failed to hash recipe");
			goto out;
		}
		if (!hex_equal_ci(actual_hex, expected_sha)) {
			ret = -EIO;
			set_err(err, err_cap,
				"recipe sha256 mismatch for '%s' in registry '%s'",
				pkg_name, entry->name);
			goto out;
		}
	}

	rime_recipe_init(&rec, RIME_RECIPE_CLI);
	ret = rime_recipe_load_string(toml_buf, &rec, err, err_cap);
	if (ret < 0) {
		rime_recipe_free(&rec);
		goto out;
	}
	if (!rec.package.name || strcmp(rec.package.name, pkg_name) != 0) {
		set_err(err, err_cap,
			"recipe package.name '%s' does not match '%s'",
			rec.package.name ? rec.package.name : "", pkg_name);
		rime_recipe_free(&rec);
		ret = -EINVAL;
		goto out;
	}
	rime_recipe_free(&rec);

	n = snprintf(cache_recipe_path, sizeof(cache_recipe_path),
		     "%s/%s/recipes/%s.toml",
		     paths->registry_cache_dir, entry->name, pkg_name);
	if (n < 0 || (size_t)n >= sizeof(cache_recipe_path)) {
		ret = -ENAMETOOLONG;
		set_err(err, err_cap, "cached recipe path too long");
		goto out;
	}
	if ((size_t)n >= out_cap) {
		ret = -ENAMETOOLONG;
		set_err(err, err_cap, "output recipe path buffer too small");
		goto out;
	}

	ret = rime_fs_mkdir_parent(cache_recipe_path, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create recipe cache dir: %s",
			strerror(-ret));
		goto out;
	}

	ret = rime_fs_write_file_atomic(cache_recipe_path, toml_buf, toml_len,
					0644);
	if (ret < 0) {
		set_err(err, err_cap, "failed to write %s: %s",
			cache_recipe_path, strerror(-ret));
		goto out;
	}

	memcpy(out_recipe_path, cache_recipe_path, (size_t)n + 1);
	*out_found = true;
	ret = 0;

out:
	free(toml_buf);
	yyjson_doc_free(doc);
	free(index_buf);
	return ret;
}

static int resolve_from_provider_entry(const struct rime_paths *paths,
				       const struct rime_registry_entry *entry,
				       const char *pkg_name,
				       char *out_recipe_path, size_t out_cap,
				       bool *out_found, bool *out_matched,
				       char *err, size_t err_cap)
{
	char *toml_buf = NULL;
	size_t toml_len = 0;
	int ret = 0;

	*out_found = false;
	*out_matched = false;

	if (entry->type == RIME_REGISTRY_BREW) {
		char formula_err[256] = { 0 };
		char cask_err[256] = { 0 };

		ret = rime_import_brew_formula(pkg_name, &toml_buf, &toml_len,
					       formula_err, sizeof(formula_err));
		if (ret < 0) {
			free(toml_buf);
			toml_buf = NULL;
			toml_len = 0;
			ret = rime_import_brew_cask(pkg_name, &toml_buf,
						    &toml_len, cask_err,
						    sizeof(cask_err));
		}
		if (ret < 0) {
			set_err(err, err_cap, "%s",
				cask_err[0] ? cask_err :
				(formula_err[0] ? formula_err : strerror(-ret)));
			goto out;
		}
	} else if (entry->type == RIME_REGISTRY_NIXPKGS) {
		ret = rime_import_nix(pkg_name, &toml_buf, &toml_len,
				      err, err_cap);
		if (ret < 0)
			goto out;
	} else {
		set_err(err, err_cap, "unsupported provider registry type");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_registry_local_add(paths, toml_buf, out_recipe_path, out_cap,
				      err, err_cap);
	if (ret < 0) {
		*out_matched = true;
		goto out;
	}

	*out_found = true;
	ret = 0;

out:
	free(toml_buf);
	return ret;
}

int rime_registry_resolve(const struct rime_paths *paths,
			  const char *pkg_name,
			  char *out_recipe_path, size_t out_cap,
			  char *err, size_t err_cap)
{
	char local_path[PATH_MAX];
	struct stat st;
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;
	size_t i;
	int n;
	int ret = 0;

	if (!paths || !pkg_name || !out_recipe_path || out_cap == 0) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	if (!is_valid_pkg_name(pkg_name)) {
		set_err(err, err_cap, "invalid package name '%s'", pkg_name);
		return -EINVAL;
	}

	n = snprintf(local_path, sizeof(local_path), "%s/%s.toml",
		     paths->local_registry_dir, pkg_name);
	if (n < 0 || (size_t)n >= sizeof(local_path)) {
		set_err(err, err_cap, "local recipe path too long");
		return -ENAMETOOLONG;
	}

	if (lstat(local_path, &st) == 0 && S_ISREG(st.st_mode)) {
		if ((size_t)n >= out_cap) {
			set_err(err, err_cap,
				"output recipe path buffer too small");
			return -ENAMETOOLONG;
		}
		memcpy(out_recipe_path, local_path, (size_t)n + 1);
		return 0;
	}

	ret = rime_registry_list(paths, &entries, &count, err, err_cap);
	if (ret < 0)
		return ret;

	char skipped_err[512] = { 0 };

	for (i = 0; i < count; i++) {
		bool found = false;
		bool matched = false;
		char reg_err[256] = { 0 };

		if (!entries[i].enabled)
			continue;

		if (entries[i].type == RIME_REGISTRY_HTTP) {
			ret = resolve_from_remote_entry(paths, &entries[i],
							pkg_name,
							out_recipe_path,
							out_cap,
							&found, &matched,
							reg_err,
							sizeof(reg_err));
		} else {
			ret = resolve_from_provider_entry(paths, &entries[i],
							  pkg_name,
							  out_recipe_path,
							  out_cap,
							  &found, &matched,
							  reg_err,
							  sizeof(reg_err));
		}
		if (ret < 0) {
			if (matched) {
				set_err(err, err_cap, "%s",
					reg_err[0] ? reg_err : strerror(-ret));
				goto out;
			}
			if (reg_err[0]) {
				size_t cur = strlen(skipped_err);

				if (cur == 0) {
					snprintf(skipped_err,
						 sizeof(skipped_err),
						 "%s: %s",
						 entries[i].name, reg_err);
				} else if (cur + 2 < sizeof(skipped_err)) {
					snprintf(skipped_err + cur,
						 sizeof(skipped_err) - cur,
						 "; %s: %s",
						 entries[i].name, reg_err);
				}
			}
			continue;
		}
		if (found) {
			ret = 0;
			goto out;
		}
	}

	if (skipped_err[0] != '\0') {
		set_err(err, err_cap,
			"package '%s' not found in any registry (%s)",
			pkg_name, skipped_err);
	} else {
		set_err(err, err_cap,
			"package '%s' not found in any registry", pkg_name);
	}
	ret = -ENOENT;

out:
	rime_registry_entries_free(entries, count);
	return ret;
}

static int strcmp_nullable(const char *a, const char *b)
{
	if (!a && !b)
		return 0;
	if (!a)
		return -1;
	if (!b)
		return 1;
	return strcmp(a, b);
}

void rime_update_results_free(struct rime_update_result *results, size_t count)
{
	size_t i;

	if (!results)
		return;

	for (i = 0; i < count; i++) {
		free(results[i].name);
		free(results[i].old_version);
		free(results[i].new_version);
		free(results[i].message);
	}
	free(results);
}

static int append_update_result(struct rime_update_result **arr,
				size_t *count, size_t *cap,
				enum rime_update_kind kind,
				enum rime_update_status status,
				const char *name,
				const char *old_version,
				const char *new_version,
				const char *message)
{
	struct rime_update_result *tmp;
	struct rime_update_result *r;

	if (*count == *cap) {
		size_t new_cap = *cap == 0 ? 8 : (*cap * 2);

		tmp = realloc(*arr, new_cap * sizeof(*tmp));
		if (!tmp)
			return -ENOMEM;
		*arr = tmp;
		*cap = new_cap;
	}

	r = &(*arr)[*count];
	memset(r, 0, sizeof(*r));
	r->kind = kind;
	r->status = status;
	if (name) {
		r->name = strdup(name);
		if (!r->name)
			goto oom;
	}
	if (old_version) {
		r->old_version = strdup(old_version);
		if (!r->old_version)
			goto oom;
	}
	if (new_version) {
		r->new_version = strdup(new_version);
		if (!r->new_version)
			goto oom;
	}
	if (message) {
		r->message = strdup(message);
		if (!r->message)
			goto oom;
	}
	(*count)++;
	return 0;

oom:
	free(r->name);
	free(r->old_version);
	free(r->new_version);
	free(r->message);
	return -ENOMEM;
}

int rime_registry_update_all(const struct rime_paths *paths,
			     struct rime_update_result **out_results,
			     size_t *out_count, char *err, size_t err_cap)
{
	char **local_names = NULL;
	size_t local_count = 0;
	struct rime_registry_entry *entries = NULL;
	size_t remote_count = 0;
	struct rime_update_result *results = NULL;
	size_t count = 0;
	size_t cap = 0;
	size_t i;
	int ret = 0;

	if (!paths || !out_results || !out_count) {
		set_err(err, err_cap, "invalid arguments");
		return -EINVAL;
	}

	*out_results = NULL;
	*out_count = 0;

	ret = rime_registry_local_list(paths, &local_names, &local_count,
				       err, err_cap);
	if (ret < 0)
		goto out;

	for (i = 0; i < local_count; i++) {
		char recipe_path[PATH_MAX];
		char item_err[256] = { 0 };
		struct rime_recipe old_rec;
		struct rime_recipe new_rec;
		char *new_toml = NULL;
		size_t new_len = 0;
		const char *old_ver = NULL;
		const char *new_ver = NULL;
		int n;
		int r;

		n = snprintf(recipe_path, sizeof(recipe_path), "%s/%s.toml",
			     paths->local_registry_dir, local_names[i]);
		if (n < 0 || (size_t)n >= sizeof(recipe_path)) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_ERROR,
						   local_names[i], NULL, NULL,
						   "recipe path too long");
			if (ret < 0)
				goto out;
			continue;
		}

		rime_recipe_init(&old_rec, RIME_RECIPE_CLI);
		r = rime_recipe_load_file(recipe_path, &old_rec,
					  item_err, sizeof(item_err));
		if (r < 0) {
			rime_recipe_free(&old_rec);
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_ERROR,
						   local_names[i], NULL, NULL,
						   item_err[0] ? item_err : strerror(-r));
			if (ret < 0)
				goto out;
			continue;
		}

		old_ver = old_rec.package.upstream_version;

		if (!old_rec.source.importer ||
		    old_rec.source.importer[0] == '\0' ||
		    !old_rec.source.origin_ref ||
		    old_rec.source.origin_ref[0] == '\0') {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_SKIPPED,
						   local_names[i], old_ver, NULL,
						   "no source.importer or source.origin_ref");
			rime_recipe_free(&old_rec);
			if (ret < 0)
				goto out;
			continue;
		}

		if (strcmp(old_rec.source.importer, "brew-cask") == 0) {
			r = rime_import_brew_cask(old_rec.source.origin_ref,
						  &new_toml, &new_len,
						  item_err, sizeof(item_err));
		} else if (strcmp(old_rec.source.importer, "brew-formula") == 0) {
			r = rime_import_brew_formula(old_rec.source.origin_ref,
						     &new_toml, &new_len,
						     item_err, sizeof(item_err));
		} else if (strcmp(old_rec.source.importer, "nixpkgs") == 0 ||
			   strcmp(old_rec.source.importer, "nix") == 0) {
			r = rime_import_nix(old_rec.source.origin_ref,
					    &new_toml, &new_len,
					    item_err, sizeof(item_err));
		} else {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_SKIPPED,
						   local_names[i], old_ver, NULL,
						   "unsupported importer");
			rime_recipe_free(&old_rec);
			if (ret < 0)
				goto out;
			continue;
		}

		if (r < 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_ERROR,
						   local_names[i], old_ver, NULL,
						   item_err[0] ? item_err : strerror(-r));
			free(new_toml);
			rime_recipe_free(&old_rec);
			if (ret < 0)
				goto out;
			continue;
		}

		rime_recipe_init(&new_rec, RIME_RECIPE_CLI);
		r = rime_recipe_load_string(new_toml, &new_rec,
					    item_err, sizeof(item_err));
		if (r < 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_ERROR,
						   local_names[i], old_ver, NULL,
						   item_err[0] ? item_err : strerror(-r));
			rime_recipe_free(&new_rec);
			free(new_toml);
			rime_recipe_free(&old_rec);
			if (ret < 0)
				goto out;
			continue;
		}

		new_ver = new_rec.package.upstream_version;

		if (!new_rec.package.name ||
		    !is_valid_pkg_name(new_rec.package.name) ||
		    strcmp(new_rec.package.name, local_names[i]) != 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_ERROR,
						   local_names[i],
						   old_ver, new_ver,
						   "regenerated package name mismatch");
			rime_recipe_free(&new_rec);
			free(new_toml);
			rime_recipe_free(&old_rec);
			if (ret < 0)
				goto out;
			continue;
		}

		{
			static const char placeholder_sha[] =
				"0000000000000000000000000000000000000000000000000000000000000000";
			static const char placeholder_url[] =
				"https://example.invalid/rime-import-placeholder.tar.gz";
			bool old_sha_valid = old_rec.source.sha256 &&
				strcmp(old_rec.source.sha256, placeholder_sha) != 0;
			bool new_sha_placeholder = !new_rec.source.sha256 ||
				strcmp(new_rec.source.sha256, placeholder_sha) == 0;
			bool old_url_valid = old_rec.source.url &&
				strcmp(old_rec.source.url, placeholder_url) != 0;
			bool new_url_placeholder = !new_rec.source.url ||
				strcmp(new_rec.source.url, placeholder_url) == 0;

			if ((old_sha_valid && new_sha_placeholder) ||
			    (old_url_valid && new_url_placeholder)) {
				ret = append_update_result(&results, &count, &cap,
							   RIME_UPDATE_LOCAL,
							   RIME_UPDATE_ERROR,
							   local_names[i],
							   old_ver, new_ver,
							   "regenerated recipe has placeholder checksum or URL");
				rime_recipe_free(&new_rec);
				free(new_toml);
				rime_recipe_free(&old_rec);
				if (ret < 0)
					goto out;
				continue;
			}
		}

		if (strcmp_nullable(old_rec.package.upstream_version,
				    new_rec.package.upstream_version) != 0 ||
		    strcmp_nullable(old_rec.source.sha256,
				    new_rec.source.sha256) != 0) {
			r = rime_fs_write_file_atomic(recipe_path, new_toml,
						      new_len, 0644);
			if (r < 0) {
				ret = append_update_result(&results, &count, &cap,
							   RIME_UPDATE_LOCAL,
							   RIME_UPDATE_ERROR,
							   local_names[i],
							   old_ver, new_ver,
							   strerror(-r));
			} else {
				ret = append_update_result(&results, &count, &cap,
							   RIME_UPDATE_LOCAL,
							   RIME_UPDATE_UPDATED,
							   local_names[i],
							   old_ver, new_ver,
							   "updated");
			}
		} else {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_LOCAL,
						   RIME_UPDATE_UP_TO_DATE,
						   local_names[i],
						   old_ver, new_ver,
						   "up to date");
		}

		rime_recipe_free(&new_rec);
		free(new_toml);
		rime_recipe_free(&old_rec);
		if (ret < 0)
			goto out;
	}

	{
		char list_err[256] = { 0 };
		int list_r = rime_registry_list(paths, &entries, &remote_count,
						list_err, sizeof(list_err));
		if (list_r < 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_ERROR,
						   "registries.toml", NULL, NULL,
						   list_err[0] ? list_err : strerror(-list_r));
			if (ret < 0)
				goto out;
			remote_count = 0;
		}
	}

	for (i = 0; i < remote_count; i++) {
		char reg_err[256] = { 0 };
		char cached_index_path[PATH_MAX];
		char old_sha[RIME_SHA256_HEX_LEN + 1] = { 0 };
		char new_sha[RIME_SHA256_HEX_LEN + 1] = { 0 };
		bool had_old_index = false;
		int r;

		if (!entries[i].enabled) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_SKIPPED,
						   entries[i].name, NULL, NULL,
						   "disabled");
			if (ret < 0)
				goto out;
			continue;
		}

		if (entries[i].type != RIME_REGISTRY_HTTP) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_UP_TO_DATE,
						   entries[i].name, NULL, NULL,
						   "up to date");
			if (ret < 0)
				goto out;
			continue;
		}

		if (snprintf(cached_index_path, sizeof(cached_index_path),
			     "%s/%s/index.json", paths->registry_cache_dir,
			     entries[i].name) < (int)sizeof(cached_index_path)) {
			bool exists = false;
			if (rime_fs_exists(cached_index_path, &exists) == 0 &&
			    exists &&
			    rime_sha256_file(cached_index_path, old_sha) == 0) {
				had_old_index = true;
			}
		}

		r = rime_registry_sync_remote(paths, entries[i].name,
					      reg_err, sizeof(reg_err));
		if (r < 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_ERROR,
						   entries[i].name, NULL, NULL,
						   reg_err[0] ? reg_err : strerror(-r));
		} else if (had_old_index &&
			   rime_sha256_file(cached_index_path, new_sha) == 0 &&
			   strcmp(old_sha, new_sha) == 0) {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_UP_TO_DATE,
						   entries[i].name, NULL, NULL,
						   "up to date");
		} else {
			ret = append_update_result(&results, &count, &cap,
						   RIME_UPDATE_REMOTE,
						   RIME_UPDATE_UPDATED,
						   entries[i].name, NULL, NULL,
						   "synced");
		}
		if (ret < 0)
			goto out;
	}

	*out_results = results;
	*out_count = count;
	results = NULL;
	ret = 0;

out:
	rime_update_results_free(results, count);
	rime_registry_entries_free(entries, remote_count);
	rime_registry_local_list_free(local_names, local_count);
	return ret;
}
