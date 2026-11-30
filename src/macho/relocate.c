#include "macho/relocate.h"
#include "core/fs.h"
#include "core/proc.h"
#include "macho/macho.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <mach-o/loader.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct staged_macho {
	char *full_path;
	char *rel_path;
	char *final_path;
	mode_t mode;
	struct rime_macho_info info;
	bool is_dylib;
};

struct staged_list {
	struct staged_macho *items;
	size_t count;
	size_t cap;
};

struct str_set {
	char **items;
	size_t count;
	size_t cap;
};

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static bool has_dotdot_segment(const char *p)
{
	const char *seg = p;
	bool bad = false;

	while (*seg != '\0') {
		const char *slash = strchr(seg, '/');
		size_t len = slash ? (size_t)(slash - seg) : strlen(seg);

		if (len == 2 && seg[0] == '.' && seg[1] == '.') {
			bad = true;
			break;
		}
		if (!slash)
			break;
		seg = slash + 1;
	}

	return bad;
}

bool rime_macho_is_whitelisted_system_lib(const char *path)
{
	static const char *const exact_libs[] = {
		"/usr/lib/libSystem.B.dylib",
		"/usr/lib/libobjc.A.dylib",
		"/usr/lib/libc++.1.dylib",
		"/usr/lib/libiconv.2.dylib",
		"/usr/lib/libz.1.dylib",
	};
	static const char fw_prefix[] = "/System/Library/Frameworks/";
	size_t i;
	bool ok = false;

	if (!path || path[0] != '/')
		goto out;

	for (i = 0; i < sizeof(exact_libs) / sizeof(exact_libs[0]); i++) {
		if (strcmp(path, exact_libs[i]) == 0) {
			ok = true;
			goto out;
		}
	}

	if (strncmp(path, fw_prefix, sizeof(fw_prefix) - 1) == 0 &&
	    path[sizeof(fw_prefix) - 1] != '\0' &&
	    !has_dotdot_segment(path)) {
		ok = true;
	}
out:
	return ok;
}

static void str_set_free(struct str_set *set)
{
	size_t i;

	for (i = 0; i < set->count; i++)
		free(set->items[i]);
	free(set->items);
	memset(set, 0, sizeof(*set));
}

static int str_set_add(struct str_set *set, const char *val)
{
	int ret = 0;
	size_t i;
	char *dup;
	char **next;

	for (i = 0; i < set->count; i++) {
		if (strcmp(set->items[i], val) == 0)
			goto out;
	}

	if (set->count == set->cap) {
		size_t new_cap = set->cap == 0 ? 16 : set->cap * 2;

		next = realloc(set->items, new_cap * sizeof(*next));
		if (!next) {
			ret = -ENOMEM;
			goto out;
		}
		set->items = next;
		set->cap = new_cap;
	}

	dup = strdup(val);
	if (!dup) {
		ret = -ENOMEM;
		goto out;
	}
	set->items[set->count++] = dup;
out:
	return ret;
}

static int cmp_str_ptr(const void *a, const void *b)
{
	const char *const *sa = a;
	const char *const *sb = b;

	return strcmp(*sa, *sb);
}

void rime_macho_audit_free(struct rime_macho_audit *audit)
{
	size_t i;

	if (!audit)
		goto out;

	for (i = 0; i < audit->n_system_deps; i++)
		free(audit->system_deps[i]);
	free(audit->system_deps);

	for (i = 0; i < audit->n_dynamic_store_deps; i++)
		free(audit->dynamic_store_deps[i]);
	free(audit->dynamic_store_deps);

	memset(audit, 0, sizeof(*audit));
out:
	return;
}

static void staged_list_free(struct staged_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++) {
		free(list->items[i].full_path);
		free(list->items[i].rel_path);
		free(list->items[i].final_path);
		rime_macho_info_free(&list->items[i].info);
	}
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int staged_list_add(struct staged_list *list, const char *full_path,
			   const char *rel_path, const char *final_dir,
			   mode_t mode)
{
	int ret = 0;
	struct staged_macho item = { 0 };
	struct staged_macho *next;
	size_t i;
	int n;
	char final_buf[PATH_MAX];

	ret = rime_macho_inspect(full_path, &item.info);
	if (ret < 0)
		goto out;

	if (final_dir) {
		n = snprintf(final_buf, sizeof(final_buf), "%s/%s",
			     final_dir, rel_path);
		if (n < 0 || (size_t)n >= sizeof(final_buf)) {
			ret = -ENAMETOOLONG;
			goto out_free;
		}
		item.final_path = strdup(final_buf);
		if (!item.final_path) {
			ret = -ENOMEM;
			goto out_free;
		}
	}

	item.full_path = strdup(full_path);
	item.rel_path = strdup(rel_path);
	if (!item.full_path || !item.rel_path) {
		ret = -ENOMEM;
		goto out_free;
	}
	item.mode = mode;

	for (i = 0; i < item.info.n_slices; i++) {
		if (item.info.slices[i].filetype == MH_DYLIB ||
		    item.info.slices[i].id_dylib != NULL) {
			item.is_dylib = true;
			break;
		}
	}

	if (list->count == list->cap) {
		size_t new_cap = list->cap == 0 ? 16 : list->cap * 2;

		next = realloc(list->items, new_cap * sizeof(*next));
		if (!next) {
			ret = -ENOMEM;
			goto out_free;
		}
		list->items = next;
		list->cap = new_cap;
	}

	list->items[list->count++] = item;
	goto out;

out_free:
	free(item.full_path);
	free(item.rel_path);
	free(item.final_path);
	rime_macho_info_free(&item.info);
out:
	return ret;
}

static int collect_machos_walk(const char *root_dir, const char *rel_prefix,
			       const char *final_dir, struct staged_list *list,
			       char *err, size_t err_cap)
{
	int ret = 0;
	char cur_dir[PATH_MAX];
	DIR *dir = NULL;
	struct dirent *ent;
	int n;

	if (rel_prefix && rel_prefix[0] != '\0')
		n = snprintf(cur_dir, sizeof(cur_dir), "%s/%s",
			     root_dir, rel_prefix);
	else
		n = snprintf(cur_dir, sizeof(cur_dir), "%s", root_dir);

	if (n < 0 || (size_t)n >= sizeof(cur_dir)) {
		set_err(err, err_cap, "path too long while scanning '%s'",
			root_dir);
		ret = -ENAMETOOLONG;
		goto out;
	}

	dir = opendir(cur_dir);
	if (!dir) {
		ret = -errno;
		set_err(err, err_cap, "opendir failed for '%s': %s",
			cur_dir, strerror(-ret));
		goto out;
	}

	for (;;) {
		char full[PATH_MAX];
		char rel[PATH_MAX];
		struct stat st;

		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno != 0) {
				ret = -errno;
				set_err(err, err_cap,
					"readdir failed for '%s': %s",
					cur_dir, strerror(-ret));
			}
			break;
		}

		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

		if (rel_prefix && rel_prefix[0] != '\0')
			n = snprintf(rel, sizeof(rel), "%s/%s",
				     rel_prefix, ent->d_name);
		else
			n = snprintf(rel, sizeof(rel), "%s", ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(rel)) {
			ret = -ENAMETOOLONG;
			break;
		}

		n = snprintf(full, sizeof(full), "%s/%s", cur_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(full)) {
			ret = -ENAMETOOLONG;
			break;
		}

		if (lstat(full, &st) < 0) {
			ret = -errno;
			set_err(err, err_cap, "lstat failed for '%s': %s",
				full, strerror(-ret));
			break;
		}

		if (S_ISLNK(st.st_mode)) {
			ret = rime_fs_validate_contained_symlink(root_dir, rel,
								 false,
								 err, err_cap);
			if (ret < 0)
				break;
			continue;
		}

		if (S_ISDIR(st.st_mode)) {
			ret = collect_machos_walk(root_dir, rel, final_dir,
						  list, err, err_cap);
			if (ret < 0)
				break;
		} else if (S_ISREG(st.st_mode)) {
			bool is_mo = false;

			ret = rime_macho_is_macho(full, &is_mo);
			if (ret < 0) {
				set_err(err, err_cap,
					"failed to inspect '%s': %s",
					full, strerror(-ret));
				break;
			}
			if (is_mo) {
				ret = staged_list_add(list, full, rel,
						      final_dir, st.st_mode);
				if (ret < 0) {
					set_err(err, err_cap,
						"failed to parse Mach-O '%s': %s",
						full, strerror(-ret));
					break;
				}
			}
		}
	}

	closedir(dir);
out:
	return ret;
}

static const char *path_basename(const char *p)
{
	const char *slash = strrchr(p, '/');

	return slash ? slash + 1 : p;
}

static int run_tool(const char *const *argv, char *err, size_t err_cap)
{
	int ret = 0;
	static const char *const envp[] = {
		"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL
	};
	struct rime_proc_opts opts = {
		.argv = argv,
		.envp = envp,
		.use_path = false,
		.max_capture = 256U * 1024U,
	};
	struct rime_proc_result res = { 0 };

	ret = rime_proc_run(&opts, &res);
	if (ret < 0) {
		set_err(err, err_cap, "failed to run '%s': %s",
			argv[0], strerror(-ret));
		goto out;
	}

	if (res.term_signal != 0 || res.exit_code != 0) {
		set_err(err, err_cap, "%s failed (exit=%d sig=%d): %s",
			argv[0], res.exit_code, res.term_signal,
			(res.stderr_buf && res.stderr_buf[0]) ?
			res.stderr_buf :
			((res.stdout_buf && res.stdout_buf[0]) ?
			 res.stdout_buf : "unknown error"));
		ret = -EIO;
	}

	rime_proc_result_free(&res);
out:
	return ret;
}

static int compute_loader_rel(const char *from_rel, const char *to_rel,
			      char *out, size_t cap)
{
	int ret = 0;
	char from_copy[PATH_MAX];
	char to_copy[PATH_MAX];
	char *from_segs[128];
	char *to_segs[128];
	size_t n_from = 0;
	size_t n_to = 0;
	size_t common = 0;
	size_t i;
	size_t pos = 0;
	char *slash;
	char *p;

	if (strlen(from_rel) >= sizeof(from_copy) ||
	    strlen(to_rel) >= sizeof(to_copy)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	strcpy(from_copy, from_rel);
	strcpy(to_copy, to_rel);

	slash = strrchr(from_copy, '/');
	if (slash)
		*slash = '\0';
	else
		from_copy[0] = '\0';

	p = from_copy;
	while (*p != '\0' && n_from < 128) {
		char *next = strchr(p, '/');

		if (next)
			*next = '\0';
		if (p[0] != '\0' && strcmp(p, ".") != 0)
			from_segs[n_from++] = p;
		if (!next)
			break;
		p = next + 1;
	}

	p = to_copy;
	while (*p != '\0' && n_to < 128) {
		char *next = strchr(p, '/');

		if (next)
			*next = '\0';
		if (p[0] != '\0' && strcmp(p, ".") != 0)
			to_segs[n_to++] = p;
		if (!next)
			break;
		p = next + 1;
	}

	while (common < n_from && common < n_to &&
	       strcmp(from_segs[common], to_segs[common]) == 0) {
		common++;
	}

	{
		int n = snprintf(out, cap, "@loader_path");

		if (n < 0 || (size_t)n >= cap) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		pos = (size_t)n;
	}

	for (i = common; i < n_from; i++) {
		int n = snprintf(out + pos, cap - pos, "/..");

		if (n < 0 || (size_t)n >= cap - pos) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		pos += (size_t)n;
	}

	for (i = common; i < n_to; i++) {
		int n = snprintf(out + pos, cap - pos, "/%s", to_segs[i]);

		if (n < 0 || (size_t)n >= cap - pos) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		pos += (size_t)n;
	}
out:
	return ret;
}

static bool match_intra_dylib(const char *dep_name,
			      size_t self_idx,
			      const char *staging_dir,
			      const char *staging_real,
			      const char *final_store_dir,
			      const struct staged_list *list,
			      size_t *out_idx)
{
	bool found = false;
	size_t i;
	size_t j;
	size_t slen = strlen(staging_dir);
	size_t srlen = staging_real ? strlen(staging_real) : 0;
	size_t flen = strlen(final_store_dir);
	const char *dep_base = path_basename(dep_name);

	for (i = 0; i < list->count; i++) {
		const struct staged_macho *m = &list->items[i];

		if (!m->is_dylib || i == self_idx)
			continue;

		for (j = 0; j < m->info.n_slices; j++) {
			if (m->info.slices[j].id_dylib &&
			    strcmp(dep_name, m->info.slices[j].id_dylib) == 0) {
				*out_idx = i;
				found = true;
				goto out;
			}
		}

		if (strncmp(dep_name, staging_dir, slen) == 0 &&
		    dep_name[slen] == '/' &&
		    strcmp(dep_name + slen + 1, m->rel_path) == 0) {
			*out_idx = i;
			found = true;
			goto out;
		}

		if (staging_real &&
		    strncmp(dep_name, staging_real, srlen) == 0 &&
		    dep_name[srlen] == '/' &&
		    strcmp(dep_name + srlen + 1, m->rel_path) == 0) {
			*out_idx = i;
			found = true;
			goto out;
		}

		if (strncmp(dep_name, final_store_dir, flen) == 0 &&
		    dep_name[flen] == '/' &&
		    strcmp(dep_name + flen + 1, m->rel_path) == 0) {
			*out_idx = i;
			found = true;
			goto out;
		}
	}

	if (strncmp(dep_name, "@rpath/", 7) == 0 ||
	    strncmp(dep_name, "@loader_path/", 13) == 0 ||
	    strncmp(dep_name, "@executable_path/", 17) == 0 ||
	    strchr(dep_name, '/') == NULL) {
		for (i = 0; i < list->count; i++) {
			const struct staged_macho *m = &list->items[i];

			if (!m->is_dylib || i == self_idx)
				continue;
			if (strcmp(dep_base, path_basename(m->rel_path)) == 0) {
				*out_idx = i;
				found = true;
				goto out;
			}
		}

		{
			char probe[PATH_MAX];
			char resolved[PATH_MAX];
			int n = snprintf(probe, sizeof(probe), "%s/lib/%s",
					 staging_dir, dep_base);

			if (n > 0 && (size_t)n < sizeof(probe) &&
			    realpath(probe, resolved) != NULL) {
				for (i = 0; i < list->count; i++) {
					char mres[PATH_MAX];

					if (!list->items[i].is_dylib ||
					    i == self_idx)
						continue;
					if (realpath(list->items[i].full_path,
						     mres) &&
					    strcmp(resolved, mres) == 0) {
						*out_idx = i;
						found = true;
						goto out;
					}
				}
			}
		}
	}

out:
	return found;
}

static bool match_dynamic_dep(const char *dep_name,
			      const struct rime_macho_dep_target *dyn_deps,
			      size_t n_dyn_deps,
			      char *out_new_path, size_t cap)
{
	bool found = false;
	size_t i;
	const char *base = path_basename(dep_name);

	for (i = 0; i < n_dyn_deps; i++) {
		size_t plen = strlen(dyn_deps[i].store_path);
		struct stat st;

		if (strncmp(dep_name, dyn_deps[i].store_path, plen) == 0 &&
		    dep_name[plen] == '/') {
			if (stat(dep_name, &st) == 0 && S_ISREG(st.st_mode)) {
				snprintf(out_new_path, cap, "%s", dep_name);
				found = true;
				goto out;
			}
		}

		if (strncmp(dep_name, "@rpath/", 7) == 0 ||
		    strchr(dep_name, '/') == NULL) {
			char cand[PATH_MAX];
			int n;

			n = snprintf(cand, sizeof(cand), "%s/lib/%s",
				     dyn_deps[i].store_path, base);
			if (n > 0 && (size_t)n < sizeof(cand) &&
			    stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
				snprintf(out_new_path, cap, "%s", cand);
				found = true;
				goto out;
			}
		}
	}
out:
	return found;
}

static int relocate_one_macho(const struct staged_macho *m,
			      size_t self_idx,
			      const struct staged_list *list,
			      const char *staging_dir,
			      const char *staging_real,
			      const char *final_store_dir,
			      const struct rime_macho_dep_target *dyn_deps,
			      size_t n_dyn_deps,
			      char *err, size_t err_cap)
{
	int ret = 0;
	bool made_writable = false;
	struct str_set unique_deps = { 0 };
	struct str_set unique_rpaths = { 0 };
	size_t s;
	size_t d;

	if ((m->mode & S_IWUSR) == 0) {
		if (chmod(m->full_path, (m->mode & 07777) | S_IWUSR) < 0) {
			ret = -errno;
			set_err(err, err_cap, "chmod +w failed for '%s': %s",
				m->full_path, strerror(-ret));
			goto out;
		}
		made_writable = true;
	}

	if (m->is_dylib) {
		bool need_id = false;

		for (s = 0; s < m->info.n_slices; s++) {
			if (m->info.slices[s].filetype == MH_DYLIB &&
			    (!m->info.slices[s].id_dylib ||
			     strcmp(m->info.slices[s].id_dylib,
				    m->final_path) != 0)) {
				need_id = true;
				break;
			}
		}

		if (need_id) {
			const char *const argv[] = {
				"/usr/bin/install_name_tool",
				"-id", m->final_path,
				m->full_path,
				NULL
			};

			ret = run_tool(argv, err, err_cap);
			if (ret < 0)
				goto out_restore;
		}
	}

	for (s = 0; s < m->info.n_slices; s++) {
		const struct rime_macho_slice *sl = &m->info.slices[s];

		for (d = 0; d < sl->n_deps; d++) {
			ret = str_set_add(&unique_deps, sl->deps[d].name);
			if (ret < 0)
				goto out_restore;
		}
		for (d = 0; d < sl->n_rpaths; d++) {
			ret = str_set_add(&unique_rpaths, sl->rpaths[d]);
			if (ret < 0)
				goto out_restore;
		}
	}

	for (d = 0; d < unique_deps.count; d++) {
		const char *old_dep = unique_deps.items[d];
		size_t target_idx = 0;
		char new_dep[PATH_MAX];

		if (rime_macho_is_whitelisted_system_lib(old_dep))
			continue;

		if (match_intra_dylib(old_dep, self_idx, staging_dir,
				      staging_real, final_store_dir,
				      list, &target_idx)) {
			ret = compute_loader_rel(m->rel_path,
						 list->items[target_idx].rel_path,
						 new_dep, sizeof(new_dep));
			if (ret < 0) {
				set_err(err, err_cap,
					"failed to compute @loader_path for '%s'",
					m->rel_path);
				goto out_restore;
			}
			if (strcmp(old_dep, new_dep) != 0) {
				const char *const argv[] = {
					"/usr/bin/install_name_tool",
					"-change", old_dep, new_dep,
					m->full_path,
					NULL
				};

				ret = run_tool(argv, err, err_cap);
				if (ret < 0)
					goto out_restore;
			}
			continue;
		}

		if (match_dynamic_dep(old_dep, dyn_deps, n_dyn_deps,
				      new_dep, sizeof(new_dep))) {
			if (strcmp(old_dep, new_dep) != 0) {
				const char *const argv[] = {
					"/usr/bin/install_name_tool",
					"-change", old_dep, new_dep,
					m->full_path,
					NULL
				};

				ret = run_tool(argv, err, err_cap);
				if (ret < 0)
					goto out_restore;
			}
		}
	}

	for (d = 0; d < unique_rpaths.count; d++) {
		const char *const argv[] = {
			"/usr/bin/install_name_tool",
			"-delete_rpath", unique_rpaths.items[d],
			m->full_path,
			NULL
		};

		ret = run_tool(argv, err, err_cap);
		if (ret < 0)
			goto out_restore;
	}

	{
		const char *const argv[] = {
			"/usr/bin/codesign",
			"--force",
			"--sign", "-",
			m->full_path,
			NULL
		};

		ret = run_tool(argv, err, err_cap);
	}

out_restore:
	if (made_writable)
		(void)chmod(m->full_path, m->mode & 07777);
	str_set_free(&unique_rpaths);
	str_set_free(&unique_deps);
out:
	return ret;
}

static int verify_loader_path(const char *root_dir, const char *macho_rel,
			      const char *dep_name, char *err, size_t err_cap)
{
	int ret = 0;
	char combined[PATH_MAX];
	char norm_root[PATH_MAX];
	char norm_target[PATH_MAX];
	char dir_rel[PATH_MAX];
	char *slash;
	const char *sub;
	size_t rlen;
	struct stat st;
	int n;

	sub = dep_name + 13; /* after "@loader_path/" */
	if (sub[0] == '\0') {
		set_err(err, err_cap,
			"invalid empty @loader_path in '%s'", macho_rel);
		ret = -EPERM;
		goto out;
	}

	if (strlen(macho_rel) >= sizeof(dir_rel)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	strcpy(dir_rel, macho_rel);
	slash = strrchr(dir_rel, '/');
	if (slash)
		*slash = '\0';
	else
		dir_rel[0] = '\0';

	if (dir_rel[0] != '\0')
		n = snprintf(combined, sizeof(combined), "%s/%s/%s",
			     root_dir, dir_rel, sub);
	else
		n = snprintf(combined, sizeof(combined), "%s/%s",
			     root_dir, sub);

	if (n < 0 || (size_t)n >= sizeof(combined)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (!realpath(root_dir, norm_root) || !realpath(combined, norm_target)) {
		set_err(err, err_cap,
			"broken intra-package reference '%s' in '%s'",
			dep_name, macho_rel);
		ret = -ENOENT;
		goto out;
	}

	rlen = strlen(norm_root);
	if (strncmp(norm_target, norm_root, rlen) != 0 ||
	    norm_target[rlen] != '/') {
		set_err(err, err_cap,
			"@loader_path escapes package root: '%s' in '%s'",
			dep_name, macho_rel);
		ret = -EPERM;
		goto out;
	}

	if (stat(norm_target, &st) < 0 || !S_ISREG(st.st_mode)) {
		set_err(err, err_cap,
			"missing intra-package target '%s' in '%s'",
			dep_name, macho_rel);
		ret = -ENOENT;
	}
out:
	return ret;
}

static bool str_in_list(const char *s, const char *const *list, size_t n)
{
	size_t i;
	bool found = false;

	for (i = 0; i < n; i++) {
		if (list[i] && strcmp(s, list[i]) == 0) {
			found = true;
			break;
		}
	}

	return found;
}

static int audit_one_dep(const char *dir, const char *macho_rel,
			 const char *self_store_id,
			 const struct rime_paths *paths,
			 const char *const *allowed_dyn_ids,
			 size_t n_allowed_dyn,
			 bool enforce_allowed_dyn,
			 const char *dep_name,
			 struct str_set *sys_set,
			 struct str_set *dyn_set,
			 char *err, size_t err_cap)
{
	int ret = 0;
	size_t store_len;

	if (rime_macho_is_whitelisted_system_lib(dep_name)) {
		ret = str_set_add(sys_set, dep_name);
		if (ret < 0)
			set_err(err, err_cap, "out of memory");
		goto out;
	}

	if (strncmp(dep_name, "@loader_path/", 13) == 0) {
		ret = verify_loader_path(dir, macho_rel, dep_name, err, err_cap);
		goto out;
	}

	store_len = strlen(paths->store_dir);
	if (strncmp(dep_name, paths->store_dir, store_len) == 0 &&
	    dep_name[store_len] == '/' &&
	    !has_dotdot_segment(dep_name + store_len + 1)) {
		const char *rest = dep_name + store_len + 1;
		const char *slash = strchr(rest, '/');
		char dep_store_id[256];
		size_t id_len;
		struct stat st;

		if (!slash || slash == rest || slash[1] == '\0') {
			set_err(err, err_cap,
				"invalid store library path '%s' in '%s'",
				dep_name, macho_rel);
			ret = -EPERM;
			goto out;
		}

		id_len = (size_t)(slash - rest);
		if (id_len >= sizeof(dep_store_id)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		memcpy(dep_store_id, rest, id_len);
		dep_store_id[id_len] = '\0';

		if (self_store_id && strcmp(dep_store_id, self_store_id) == 0) {
			char staged_target[PATH_MAX];
			int n = snprintf(staged_target, sizeof(staged_target),
					 "%s/%s", dir, slash + 1);

			if (n < 0 || (size_t)n >= sizeof(staged_target) ||
			    stat(staged_target, &st) < 0 ||
			    !S_ISREG(st.st_mode)) {
				set_err(err, err_cap,
					"missing self store target '%s' in '%s'",
					dep_name, macho_rel);
				ret = -ENOENT;
			}
			goto out;
		}

		if (stat(dep_name, &st) < 0 || !S_ISREG(st.st_mode)) {
			set_err(err, err_cap,
				"missing store dependency library '%s' referenced by '%s'",
				dep_name, macho_rel);
			ret = -ENOENT;
			goto out;
		}

		if (enforce_allowed_dyn &&
		    !str_in_list(dep_store_id, allowed_dyn_ids, n_allowed_dyn)) {
			set_err(err, err_cap,
				"binary '%s' dynamically links '%s' (%s), which is not declared in [deps].dynamic",
				macho_rel, dep_store_id, dep_name);
			ret = -EPERM;
			goto out;
		}

		ret = str_set_add(dyn_set, dep_store_id);
		if (ret < 0)
			set_err(err, err_cap, "out of memory");
		goto out;
	}

	set_err(err, err_cap,
		"Mach-O audit failed for '%s': disallowed library reference '%s'",
		macho_rel, dep_name);
	ret = -EPERM;
out:
	return ret;
}

int rime_macho_audit_dir(const char *dir,
			 const char *self_store_id,
			 const struct rime_paths *paths,
			 const char *const *allowed_dyn_ids,
			 size_t n_allowed_dyn,
			 bool enforce_allowed_dyn,
			 struct rime_macho_audit *out,
			 char *err, size_t err_cap)
{
	int ret = 0;
	struct staged_list list = { 0 };
	struct str_set sys_set = { 0 };
	struct str_set dyn_set = { 0 };
	size_t i;
	size_t s;
	size_t d;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!dir || !paths || !out) {
		set_err(err, err_cap, "invalid arguments to rime_macho_audit_dir");
		ret = -EINVAL;
		goto out;
	}

	memset(out, 0, sizeof(*out));

	ret = collect_machos_walk(dir, "", NULL, &list, err, err_cap);
	if (ret < 0)
		goto out_free;

	for (i = 0; i < list.count; i++) {
		const struct staged_macho *m = &list.items[i];

		for (s = 0; s < m->info.n_slices; s++) {
			const struct rime_macho_slice *sl = &m->info.slices[s];

			for (d = 0; d < sl->n_deps; d++) {
				ret = audit_one_dep(dir, m->rel_path,
						    self_store_id, paths,
						    allowed_dyn_ids,
						    n_allowed_dyn,
						    enforce_allowed_dyn,
						    sl->deps[d].name,
						    &sys_set, &dyn_set,
						    err, err_cap);
				if (ret < 0)
					goto out_free;
			}
		}
	}

	if (sys_set.count > 1)
		qsort(sys_set.items, sys_set.count, sizeof(char *), cmp_str_ptr);
	if (dyn_set.count > 1)
		qsort(dyn_set.items, dyn_set.count, sizeof(char *), cmp_str_ptr);

	out->system_deps = sys_set.items;
	out->n_system_deps = sys_set.count;
	out->dynamic_store_deps = dyn_set.items;
	out->n_dynamic_store_deps = dyn_set.count;
	out->macho_count = list.count;

	memset(&sys_set, 0, sizeof(sys_set));
	memset(&dyn_set, 0, sizeof(dyn_set));

out_free:
	str_set_free(&dyn_set);
	str_set_free(&sys_set);
	staged_list_free(&list);
out:
	return ret;
}

int rime_macho_relocate_and_audit(const char *staging_dir,
				  const char *final_store_dir,
				  const char *self_store_id,
				  const struct rime_paths *paths,
				  const struct rime_macho_dep_target *dyn_deps,
				  size_t n_dyn_deps,
				  struct rime_macho_audit *out,
				  char *err, size_t err_cap)
{
	int ret = 0;
	struct staged_list list = { 0 };
	const char **allowed_ids = NULL;
	size_t i;

	char staging_real_buf[PATH_MAX];
	const char *staging_real = NULL;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!staging_dir || !final_store_dir || !self_store_id ||
	    !paths || !out) {
		set_err(err, err_cap,
			"invalid arguments to rime_macho_relocate_and_audit");
		ret = -EINVAL;
		goto out;
	}

	memset(out, 0, sizeof(*out));
	if (realpath(staging_dir, staging_real_buf) != NULL)
		staging_real = staging_real_buf;

	ret = collect_machos_walk(staging_dir, "", final_store_dir, &list,
				  err, err_cap);
	if (ret < 0)
		goto out_free;

	for (i = 0; i < list.count; i++) {
		ret = relocate_one_macho(&list.items[i], i, &list, staging_dir,
					 staging_real, final_store_dir,
					 dyn_deps, n_dyn_deps, err, err_cap);
		if (ret < 0)
			goto out_free;
	}

	if (n_dyn_deps > 0) {
		allowed_ids = calloc(n_dyn_deps, sizeof(*allowed_ids));
		if (!allowed_ids) {
			set_err(err, err_cap, "out of memory");
			ret = -ENOMEM;
			goto out_free;
		}
		for (i = 0; i < n_dyn_deps; i++)
			allowed_ids[i] = dyn_deps[i].store_id;
	}

	ret = rime_macho_audit_dir(staging_dir, self_store_id, paths,
				   allowed_ids, n_dyn_deps, true, out,
				   err, err_cap);

out_free:
	free(allowed_ids);
	staged_list_free(&list);
out:
	return ret;
}
