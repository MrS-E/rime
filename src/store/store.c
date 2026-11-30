#include "store/store.h"
#include "build/builder.h"
#include "core/dag.h"
#include "core/fs.h"
#include "core/proc.h"
#include "db/db.h"
#include "fetch/fetch.h"
#include "macho/macho.h"
#include "macho/relocate.h"
#include "recipe/recipe.h"
#include "store/hash_input.h"
#include "yyjson/yyjson.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct install_node {
	char *name;
	bool from_recipe;
	struct rime_recipe recipe;
	struct rime_input_identity id;
	bool is_root;
	bool already_installed;
	bool installed_on_request;
};

struct install_graph {
	struct install_node *nodes;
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

static bool dir_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *path_basename(const char *p)
{
	const char *slash = strrchr(p, '/');

	return slash ? slash + 1 : p;
}

static int get_dirname(const char *path, char *out, size_t cap)
{
	int ret = 0;
	const char *slash = strrchr(path, '/');

	if (!slash) {
		if (cap < 2)
			ret = -ENAMETOOLONG;
		else
			snprintf(out, cap, ".");
	} else if (slash == path) {
		if (cap < 2)
			ret = -ENAMETOOLONG;
		else
			snprintf(out, cap, "/");
	} else {
		size_t len = (size_t)(slash - path);

		if (len >= cap) {
			ret = -ENAMETOOLONG;
		} else {
			memcpy(out, path, len);
			out[len] = '\0';
		}
	}

	return ret;
}

static int chmod_ro_tree_do(const char *path)
{
	int ret = 0;
	struct stat st;

	if (lstat(path, &st) < 0) {
		ret = -errno;
		goto out;
	}

	if (S_ISLNK(st.st_mode))
		goto out;

	if (S_ISDIR(st.st_mode)) {
		DIR *dir = opendir(path);
		struct dirent *ent;

		if (!dir) {
			ret = -errno;
			goto out;
		}

		for (;;) {
			char child[PATH_MAX];
			int n;

			errno = 0;
			ent = readdir(dir);
			if (!ent) {
				if (errno != 0)
					ret = -errno;
				break;
			}
			if (strcmp(ent->d_name, ".") == 0 ||
			    strcmp(ent->d_name, "..") == 0)
				continue;

			n = snprintf(child, sizeof(child), "%s/%s",
				     path, ent->d_name);
			if (n < 0 || (size_t)n >= sizeof(child)) {
				ret = -ENAMETOOLONG;
				break;
			}

			ret = chmod_ro_tree_do(child);
			if (ret < 0)
				break;
		}

		closedir(dir);
		if (ret < 0)
			goto out;
	}

	if (S_ISREG(st.st_mode)) {
		if (st.st_nlink > 1) {
			ret = -EXDEV;
			goto out;
		}

		if (chmod(path, (st.st_mode & 07777) &
			  ~(S_IWUSR | S_IWGRP | S_IWOTH)) < 0)
			ret = -errno;
	} else if (S_ISDIR(st.st_mode)) {
		if (chmod(path, 0555) < 0)
			ret = -errno;
	}
out:
	return ret;
}

static int remove_bin_symlinks_for_store(const char *bin_dir,
					 const char *store_path)
{
	int ret = 0;
	DIR *dir = NULL;
	struct dirent *ent;
	size_t plen = strlen(store_path);

	if (!dir_exists(bin_dir))
		goto out;

	dir = opendir(bin_dir);
	if (!dir) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		char link_path[PATH_MAX];
		char target[PATH_MAX];
		struct stat st;
		ssize_t rlen;
		int n;

		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno != 0)
				ret = -errno;
			break;
		}
		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

		n = snprintf(link_path, sizeof(link_path), "%s/%s",
			     bin_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(link_path))
			continue;

		if (lstat(link_path, &st) < 0 || !S_ISLNK(st.st_mode))
			continue;

		rlen = readlink(link_path, target, sizeof(target) - 1);
		if (rlen <= 0)
			continue;
		target[rlen] = '\0';

		if (strncmp(target, store_path, plen) == 0 &&
		    (target[plen] == '/' || target[plen] == '\0')) {
			if (unlink(link_path) < 0 && errno != ENOENT) {
				ret = -errno;
				break;
			}
		}
	}

	closedir(dir);
out:
	return ret;
}

static void install_graph_free(struct install_graph *g)
{
	size_t i;

	for (i = 0; i < g->count; i++) {
		free(g->nodes[i].name);
		if (g->nodes[i].from_recipe)
			rime_recipe_free(&g->nodes[i].recipe);
	}
	free(g->nodes);
	memset(g, 0, sizeof(*g));
}

static ssize_t graph_find_node(const struct install_graph *g, const char *name)
{
	ssize_t idx = -1;
	size_t i;

	for (i = 0; i < g->count; i++) {
		if (strcmp(g->nodes[i].name, name) == 0) {
			idx = (ssize_t)i;
			break;
		}
	}

	return idx;
}

static int graph_add_node(struct install_graph *g, const char *name,
			  size_t *out_idx)
{
	int ret = 0;
	struct install_node *next;

	if (g->count == g->cap) {
		size_t new_cap = g->cap == 0 ? 16 : g->cap * 2;

		next = realloc(g->nodes, new_cap * sizeof(*next));
		if (!next) {
			ret = -ENOMEM;
			goto out;
		}
		g->nodes = next;
		g->cap = new_cap;
	}

	memset(&g->nodes[g->count], 0, sizeof(g->nodes[g->count]));
	g->nodes[g->count].name = strdup(name);
	if (!g->nodes[g->count].name) {
		ret = -ENOMEM;
		goto out;
	}
	*out_idx = g->count;
	g->count++;
out:
	return ret;
}

static const struct rime_db_package *find_installed_by_name(
	const struct rime_db_package *pkgs, size_t n_pkgs, const char *name)
{
	const struct rime_db_package *best = NULL;
	size_t i;

	for (i = 0; i < n_pkgs; i++) {
		if (strcmp(pkgs[i].name, name) == 0) {
			if (!best || pkgs[i].installed_at > best->installed_at)
				best = &pkgs[i];
		}
	}

	return best;
}

static int enqueue_dep_list(struct install_graph *g, struct rime_dag *dag,
			    const char *pkg_name,
			    const struct rime_str_list *deps,
			    const char *recipe_dir,
			    const struct rime_db_package *installed_pkgs,
			    size_t n_installed,
			    char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;

	for (i = 0; i < deps->count; i++) {
		const char *dep_name = deps->items[i];
		ssize_t existing = graph_find_node(g, dep_name);

		if (existing < 0) {
			char sib_path[PATH_MAX];
			struct stat st;
			size_t idx = 0;
			int n;

			n = snprintf(sib_path, sizeof(sib_path), "%s/%s.toml",
				     recipe_dir, dep_name);
			if (n < 0 || (size_t)n >= sizeof(sib_path)) {
				ret = -ENAMETOOLONG;
				goto out;
			}

			ret = graph_add_node(g, dep_name, &idx);
			if (ret < 0) {
				set_err(err, err_cap, "out of memory");
				goto out;
			}

			if (lstat(sib_path, &st) == 0 && S_ISREG(st.st_mode)) {
				g->nodes[idx].from_recipe = true;
				ret = rime_recipe_load_file(
					sib_path, &g->nodes[idx].recipe,
					err, err_cap);
				if (ret < 0)
					goto out;
				if (g->nodes[idx].recipe.package.kind != RIME_RECIPE_CLI) {
					set_err(err, err_cap,
						"dependency '%s' is not a cli recipe",
						dep_name);
					ret = -EINVAL;
					goto out;
				}
				if (strcmp(g->nodes[idx].recipe.package.name,
					   dep_name) != 0) {
					set_err(err, err_cap,
						"recipe '%s' declares name '%s', expected '%s'",
						sib_path,
						g->nodes[idx].recipe.package.name,
						dep_name);
					ret = -EINVAL;
					goto out;
				}
			} else {
				const struct rime_db_package *ipkg =
					find_installed_by_name(installed_pkgs,
							       n_installed,
							       dep_name);
				if (!ipkg) {
					set_err(err, err_cap,
						"missing dependency '%s' required by '%s'",
						dep_name, pkg_name);
					ret = -ENOENT;
					goto out;
				}
				if (!dir_exists(ipkg->store_path)) {
					set_err(err, err_cap,
						"installed dependency '%s' missing store directory '%s'",
						ipkg->store_id,
						ipkg->store_path);
					ret = -ENOENT;
					goto out;
				}
				g->nodes[idx].from_recipe = false;
				g->nodes[idx].already_installed = true;
				g->nodes[idx].installed_on_request =
					ipkg->installed_on_request;
				snprintf(g->nodes[idx].id.input_hash,
					 sizeof(g->nodes[idx].id.input_hash),
					 "%s", ipkg->input_hash);
				snprintf(g->nodes[idx].id.store_id,
					 sizeof(g->nodes[idx].id.store_id),
					 "%s", ipkg->store_id);
				snprintf(g->nodes[idx].id.store_path,
					 sizeof(g->nodes[idx].id.store_path),
					 "%s", ipkg->store_path);
			}

			ret = rime_dag_add_node(dag, dep_name);
			if (ret < 0)
				goto out;
		}

		ret = rime_dag_add_edge(dag, pkg_name, dep_name);
		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int build_exposed_bins_json(const struct rime_str_list *bins,
				   char **out_json)
{
	int ret = 0;
	yyjson_mut_doc *doc = NULL;
	yyjson_mut_val *arr;
	size_t i;
	char *str = NULL;

	*out_json = NULL;
	doc = yyjson_mut_doc_new(NULL);
	if (!doc) {
		ret = -ENOMEM;
		goto out;
	}

	arr = yyjson_mut_arr(doc);
	if (!arr) {
		ret = -ENOMEM;
		goto out_free;
	}
	yyjson_mut_doc_set_root(doc, arr);

	for (i = 0; i < bins->count; i++) {
		const char *bname = path_basename(bins->items[i]);

		if (!yyjson_mut_arr_add_strcpy(doc, arr, bname)) {
			ret = -ENOMEM;
			goto out_free;
		}
	}

	str = yyjson_mut_write(doc, 0, NULL);
	if (!str) {
		ret = -ENOMEM;
		goto out_free;
	}

	*out_json = str;
out_free:
	yyjson_mut_doc_free(doc);
out:
	return ret;
}

static int check_bin_conflicts(struct rime_db *db,
			       const struct rime_paths *paths,
			       const struct rime_recipe *recipe,
			       bool force,
			       char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db_package *pkgs = NULL;
	size_t n_pkgs = 0;
	size_t i;
	size_t j;

	if (recipe->u.cli.outputs.bins.count == 0)
		goto out;

	ret = rime_db_list_packages(db, &pkgs, &n_pkgs);
	if (ret < 0)
		goto out;

	for (i = 0; i < recipe->u.cli.outputs.bins.count; i++) {
		const char *bname = path_basename(
			recipe->u.cli.outputs.bins.items[i]);
		char link_path[PATH_MAX];
		struct stat st;

		snprintf(link_path, sizeof(link_path), "%s/%s",
			 paths->bin_dir, bname);

		if (lstat(link_path, &st) == 0 && !S_ISLNK(st.st_mode)) {
			if (S_ISDIR(st.st_mode)) {
				set_err(err, err_cap,
					"bin path '%s' exists as a directory",
					link_path);
				ret = -EISDIR;
				goto out_free;
			}
			if (!force) {
				set_err(err, err_cap,
					"bin path '%s' exists as non-symlink (pass --force to overwrite)",
					link_path);
				ret = -EEXIST;
				goto out_free;
			}
		}

		if (force)
			continue;

		for (j = 0; j < n_pkgs; j++) {
			yyjson_doc *doc;
			yyjson_val *root;
			size_t idx;
			size_t max;
			yyjson_val *val;

			if (strcmp(pkgs[j].name, recipe->package.name) == 0)
				continue;

			doc = yyjson_read(pkgs[j].exposed_bins_json,
					  strlen(pkgs[j].exposed_bins_json), 0);
			if (!doc)
				continue;
			root = yyjson_doc_get_root(doc);
			yyjson_arr_foreach(root, idx, max, val) {
				const char *existing = yyjson_get_str(val);

				if (existing && strcmp(existing, bname) == 0) {
					set_err(err, err_cap,
						"binary '%s' is already provided by '%s' (%s)",
						bname, pkgs[j].name,
						pkgs[j].store_id);
					ret = -EEXIST;
					yyjson_doc_free(doc);
					goto out_free;
				}
			}
			yyjson_doc_free(doc);
		}
	}

out_free:
	rime_db_package_list_free(pkgs, n_pkgs);
out:
	return ret;
}

static int validate_db_store_entry(const struct rime_paths *paths,
				   const char *store_id,
				   const char *store_path,
				   char *err, size_t err_cap)
{
	int ret = 0;
	char expected[PATH_MAX];
	int n;

	if (!paths || !store_id || store_id[0] == '\0' || !store_path) {
		set_err(err, err_cap, "invalid store record in database");
		ret = -EINVAL;
		goto out;
	}

	if (strcmp(store_id, ".") == 0 || strcmp(store_id, "..") == 0 ||
	    strchr(store_id, '/') != NULL || strstr(store_id, "..") != NULL) {
		set_err(err, err_cap,
			"refusing unsafe store_id '%s' from database", store_id);
		ret = -EPERM;
		goto out;
	}

	n = snprintf(expected, sizeof(expected), "%s/%s",
		     paths->store_dir, store_id);
	if (n < 0 || (size_t)n >= sizeof(expected)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (strcmp(store_path, expected) != 0) {
		set_err(err, err_cap,
			"refusing unsafe store_path '%s' for '%s' (expected '%s')",
			store_path, store_id, expected);
		ret = -EPERM;
	}
out:
	return ret;
}

static int validate_staging_tree_walk(const char *root_dir,
				    const char *rel_prefix,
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
		} else if (S_ISREG(st.st_mode)) {
			if (st.st_nlink > 1) {
				set_err(err, err_cap,
					"refusing hardlinked staged file '%s' (nlink=%u)",
					rel, (unsigned int)st.st_nlink);
				ret = -EXDEV;
				break;
			}
		} else if (S_ISDIR(st.st_mode)) {
			ret = validate_staging_tree_walk(root_dir, rel,
							 err, err_cap);
			if (ret < 0)
				break;
		}
	}

	closedir(dir);
out:
	return ret;
}

static int verify_staged_outputs(const char *staging_dir,
				 const struct rime_str_list *bins,
				 char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	size_t j;

	ret = validate_staging_tree_walk(staging_dir, "", err, err_cap);
	if (ret < 0)
		goto out;

	for (i = 0; i < bins->count; i++) {
		const char *bname = path_basename(bins->items[i]);

		for (j = 0; j < i; j++) {
			if (strcmp(bname, path_basename(bins->items[j])) == 0) {
				set_err(err, err_cap,
					"duplicate output binary basename '%s'",
					bname);
				ret = -EINVAL;
				goto out;
			}
		}

		ret = rime_fs_validate_contained_symlink(staging_dir,
							 bins->items[i], true,
							 err, err_cap);
		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

struct bin_backup {
	char link_path[PATH_MAX];
	char backup_path[PATH_MAX];
	bool had_existing;
	bool active;
};

struct bin_backup_list {
	struct bin_backup *items;
	size_t count;
	size_t cap;
};

static void bin_backup_list_free(struct bin_backup_list *list)
{
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static void bin_backup_list_commit(struct bin_backup_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++) {
		if (list->items[i].had_existing)
			(void)unlink(list->items[i].backup_path);
	}
}

static void bin_backup_list_rollback(struct bin_backup_list *list)
{
	size_t i;

	for (i = list->count; i > 0; i--) {
		struct bin_backup *b = &list->items[i - 1];

		if (b->active)
			(void)unlink(b->link_path);
		if (b->had_existing)
			(void)rename(b->backup_path, b->link_path);
	}
}

static int bin_backup_list_move_aside(struct bin_backup_list *list,
				      const char *bin_dir,
				      const char *link_path,
				      struct bin_backup **out_entry,
				      char *err, size_t err_cap)
{
	static unsigned long bak_seq;
	int ret = 0;
	struct bin_backup *next;
	struct bin_backup *b;
	struct stat st;

	if (list->count == list->cap) {
		size_t new_cap = list->cap == 0 ? 8 : list->cap * 2;

		next = realloc(list->items, new_cap * sizeof(*next));
		if (!next) {
			ret = -ENOMEM;
			goto out;
		}
		list->items = next;
		list->cap = new_cap;
	}

	b = &list->items[list->count];
	memset(b, 0, sizeof(*b));
	if (strlen(link_path) >= sizeof(b->link_path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	strcpy(b->link_path, link_path);

	if (lstat(link_path, &st) == 0) {
		int attempt;
		bool got_slot = false;

		if (S_ISDIR(st.st_mode)) {
			set_err(err, err_cap,
				"bin path '%s' exists as a directory",
				link_path);
			ret = -EISDIR;
			goto out;
		}

		for (attempt = 0; attempt < 32; attempt++) {
			struct stat bst;
			int n;

			bak_seq++;
			n = snprintf(b->backup_path, sizeof(b->backup_path),
				     "%s/.rime-bak-%ld-%lu",
				     bin_dir, (long)getpid(), bak_seq);
			if (n < 0 || (size_t)n >= sizeof(b->backup_path)) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			if (lstat(b->backup_path, &bst) < 0 && errno == ENOENT) {
				got_slot = true;
				break;
			}
		}
		if (!got_slot) {
			ret = -EEXIST;
			goto out;
		}

		if (rename(link_path, b->backup_path) < 0) {
			ret = -errno;
			set_err(err, err_cap,
				"failed backing up '%s': %s",
				link_path, strerror(-ret));
			goto out;
		}
		b->had_existing = true;
	} else if (errno != ENOENT) {
		ret = -errno;
		set_err(err, err_cap, "lstat failed for '%s': %s",
			link_path, strerror(-ret));
		goto out;
	}

	list->count++;
	if (out_entry)
		*out_entry = b;
out:
	return ret;
}

static int install_bin_links_with_backup(const struct rime_paths *paths,
					 const char *store_path,
					 const struct rime_str_list *bins,
					 struct bin_backup_list *backups,
					 char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;

	if (bins->count == 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->bin_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed creating bin dir '%s': %s",
			paths->bin_dir, strerror(-ret));
		goto out;
	}

	for (i = 0; i < bins->count; i++) {
		const char *rel = bins->items[i];
		const char *bname = path_basename(rel);
		char target[PATH_MAX];
		char link_path[PATH_MAX];
		struct bin_backup *entry = NULL;
		int n;

		n = snprintf(target, sizeof(target), "%s/%s", store_path, rel);
		if (n < 0 || (size_t)n >= sizeof(target)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		n = snprintf(link_path, sizeof(link_path), "%s/%s",
			     paths->bin_dir, bname);
		if (n < 0 || (size_t)n >= sizeof(link_path)) {
			ret = -ENAMETOOLONG;
			goto out;
		}

		ret = bin_backup_list_move_aside(backups, paths->bin_dir,
						 link_path, &entry,
						 err, err_cap);
		if (ret < 0)
			goto out;

		ret = rime_fs_symlink_atomic(target, link_path);
		if (ret < 0) {
			set_err(err, err_cap, "failed to symlink '%s': %s",
				link_path, strerror(-ret));
			goto out;
		}
		entry->active = true;
	}
out:
	return ret;
}

static bool path_in_any_superseded_store(const char *target,
					 const struct rime_db_package *pkgs,
					 size_t n_pkgs,
					 const char *pkg_name,
					 const char *new_store_id)
{
	size_t i;
	bool match = false;

	for (i = 0; i < n_pkgs; i++) {
		size_t plen;

		if (strcmp(pkgs[i].name, pkg_name) != 0 ||
		    strcmp(pkgs[i].store_id, new_store_id) == 0)
			continue;
		plen = strlen(pkgs[i].store_path);
		if (strncmp(target, pkgs[i].store_path, plen) == 0 &&
		    (target[plen] == '/' || target[plen] == '\0')) {
			match = true;
			break;
		}
	}

	return match;
}

static int backup_stale_superseded_bins(const char *bin_dir,
					const struct rime_db_package *pkgs,
					size_t n_pkgs,
					const char *pkg_name,
					const char *new_store_id,
					struct bin_backup_list *backups,
					char *err, size_t err_cap)
{
	int ret = 0;
	DIR *dir = NULL;
	struct dirent *ent;

	if (!dir_exists(bin_dir))
		goto out;

	dir = opendir(bin_dir);
	if (!dir) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		char link_path[PATH_MAX];
		char target[PATH_MAX];
		struct stat st;
		ssize_t rlen;
		int n;

		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno != 0)
				ret = -errno;
			break;
		}
		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

		n = snprintf(link_path, sizeof(link_path), "%s/%s",
			     bin_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(link_path))
			continue;

		if (lstat(link_path, &st) < 0 || !S_ISLNK(st.st_mode))
			continue;

		rlen = readlink(link_path, target, sizeof(target) - 1);
		if (rlen <= 0)
			continue;
		target[rlen] = '\0';

		if (path_in_any_superseded_store(target, pkgs, n_pkgs,
						 pkg_name, new_store_id)) {
			ret = bin_backup_list_move_aside(backups, bin_dir,
							 link_path, NULL,
							 err, err_cap);
			if (ret < 0)
				break;
		}
	}

	closedir(dir);
out:
	return ret;
}

static int strip_overwritten_bins_json(const char *old_json,
				       const struct rime_str_list *new_bins,
				       char **out_json,
				       bool *out_changed)
{
	int ret = 0;
	yyjson_doc *doc = NULL;
	yyjson_mut_doc *mdoc = NULL;
	yyjson_mut_val *marr;
	yyjson_val *root;
	size_t idx;
	size_t max;
	yyjson_val *val;
	bool changed = false;
	char *str = NULL;

	*out_json = NULL;
	*out_changed = false;

	if (!old_json || old_json[0] == '\0' || new_bins->count == 0)
		goto out;

	doc = yyjson_read(old_json, strlen(old_json), 0);
	if (!doc)
		goto out;

	mdoc = yyjson_mut_doc_new(NULL);
	if (!mdoc) {
		ret = -ENOMEM;
		goto out_free;
	}
	marr = yyjson_mut_arr(mdoc);
	if (!marr) {
		ret = -ENOMEM;
		goto out_free;
	}
	yyjson_mut_doc_set_root(mdoc, marr);

	root = yyjson_doc_get_root(doc);
	yyjson_arr_foreach(root, idx, max, val) {
		const char *s = yyjson_get_str(val);
		bool drop = false;
		size_t i;

		if (!s)
			continue;
		for (i = 0; i < new_bins->count; i++) {
			if (strcmp(s, path_basename(new_bins->items[i])) == 0) {
				drop = true;
				break;
			}
		}
		if (drop) {
			changed = true;
		} else if (!yyjson_mut_arr_add_strcpy(mdoc, marr, s)) {
			ret = -ENOMEM;
			goto out_free;
		}
	}

	if (changed) {
		str = yyjson_mut_write(mdoc, 0, NULL);
		if (!str) {
			ret = -ENOMEM;
			goto out_free;
		}
		*out_json = str;
		*out_changed = true;
	}

out_free:
	yyjson_mut_doc_free(mdoc);
	yyjson_doc_free(doc);
out:
	return ret;
}

static int update_superseded_pkgs_in_tx(struct rime_db *db,
					const struct rime_db_package *cur_pkgs,
					size_t n_cur,
					const char *pkg_name,
					const char *new_store_id,
					bool is_root,
					const struct rime_str_list *new_bins,
					char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;

	for (i = 0; i < n_cur; i++) {
		if (strcmp(cur_pkgs[i].name, pkg_name) != 0 ||
		    strcmp(cur_pkgs[i].store_id, new_store_id) == 0)
			continue;

		if (is_root) {
			if (cur_pkgs[i].installed_on_request) {
				ret = rime_db_set_installed_on_request(
					db, cur_pkgs[i].store_id, false);
				if (ret < 0) {
					set_err(err, err_cap,
						"failed clearing requested flag on '%s': %s",
						cur_pkgs[i].store_id,
						strerror(-ret));
					goto out;
				}
			}
			if (cur_pkgs[i].exposed_bins_json &&
			    strcmp(cur_pkgs[i].exposed_bins_json, "[]") != 0) {
				ret = rime_db_update_package_bins(
					db, cur_pkgs[i].store_id, "[]");
				if (ret < 0) {
					set_err(err, err_cap,
						"failed clearing bin ownership on '%s': %s",
						cur_pkgs[i].store_id,
						strerror(-ret));
					goto out;
				}
			}
		} else {
			char *updated_json = NULL;
			bool changed = false;

			ret = strip_overwritten_bins_json(
				cur_pkgs[i].exposed_bins_json, new_bins,
				&updated_json, &changed);
			if (ret < 0)
				goto out;
			if (changed) {
				ret = rime_db_update_package_bins(
					db, cur_pkgs[i].store_id, updated_json);
				free(updated_json);
				if (ret < 0) {
					set_err(err, err_cap,
						"failed updating bin ownership on '%s': %s",
						cur_pkgs[i].store_id,
						strerror(-ret));
					goto out;
				}
			}
		}
	}
out:
	return ret;
}

static int install_one_node_do(struct rime_db *db,
			       const struct rime_paths *paths,
			       const struct install_graph *graph,
			       struct install_node *node,
			       const char *arch, const char *macos_sdk,
			       bool force,
			       char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe *rec = &node->recipe;
	struct rime_build_dep *bdeps = NULL;
	struct rime_macho_dep_target *dyn_targets = NULL;
	struct rime_db_dep *db_deps = NULL;
	size_t n_bdeps = 0;
	size_t n_dyn = 0;
	size_t total_deps;
	char archive_path[PATH_MAX];
	char staging_dir[PATH_MAX];
	char backup_dir[PATH_MAX] = { 0 };
	bool staging_created = false;
	bool moved_to_store = false;
	bool moved_old_to_backup = false;
	bool db_existing = false;
	struct rime_db_package old_pkg = { 0 };
	struct rime_db_package *cur_pkgs = NULL;
	size_t n_cur_pkgs = 0;
	struct rime_macho_audit audit = { 0 };
	struct bin_backup_list bin_backups = { 0 };
	char *bins_json = NULL;
	struct rime_build_opts bopts = { 0 };
	size_t i;
	int n;

	ret = rime_db_get_package(db, node->id.store_id, &old_pkg,
				  &db_existing);
	if (ret < 0)
		goto out;

	ret = rime_db_list_packages(db, &cur_pkgs, &n_cur_pkgs);
	if (ret < 0)
		goto out_free_old;

	if (db_existing && dir_exists(node->id.store_path) &&
	    (!node->is_root || !force)) {
		if (node->is_root) {
			bool need_transfer = !old_pkg.installed_on_request;

			for (i = 0; i < n_cur_pkgs && !need_transfer; i++) {
				if (strcmp(cur_pkgs[i].name,
					   rec->package.name) == 0 &&
				    strcmp(cur_pkgs[i].store_id,
					   node->id.store_id) != 0 &&
				    (cur_pkgs[i].installed_on_request ||
				     (cur_pkgs[i].exposed_bins_json &&
				      strcmp(cur_pkgs[i].exposed_bins_json,
					     "[]") != 0))) {
					need_transfer = true;
				}
			}

			if (need_transfer) {
				ret = check_bin_conflicts(db, paths, rec, force,
							  err, err_cap);
				if (ret < 0)
					goto out_free_old;

				ret = build_exposed_bins_json(
					&rec->u.cli.outputs.bins, &bins_json);
				if (ret < 0) {
					set_err(err, err_cap, "out of memory");
					goto out_free_old;
				}

				ret = install_bin_links_with_backup(
					paths, node->id.store_path,
					&rec->u.cli.outputs.bins,
					&bin_backups, err, err_cap);
				if (ret < 0) {
					bin_backup_list_rollback(&bin_backups);
					goto out_free_old;
				}

				ret = backup_stale_superseded_bins(
					paths->bin_dir, cur_pkgs, n_cur_pkgs,
					rec->package.name, node->id.store_id,
					&bin_backups, err, err_cap);
				if (ret < 0) {
					bin_backup_list_rollback(&bin_backups);
					goto out_free_old;
				}

				ret = rime_db_begin(db);
				if (ret < 0) {
					bin_backup_list_rollback(&bin_backups);
					goto out_free_old;
				}
				ret = rime_db_set_installed_on_request(
					db, node->id.store_id, true);
				if (ret == 0)
					ret = rime_db_update_package_bins(
						db, node->id.store_id,
						bins_json);
				if (ret == 0)
					ret = update_superseded_pkgs_in_tx(
						db, cur_pkgs, n_cur_pkgs,
						rec->package.name,
						node->id.store_id, true,
						&rec->u.cli.outputs.bins,
						err, err_cap);
				if (ret == 0)
					ret = rime_db_commit(db);
				if (ret < 0) {
					(void)rime_db_rollback(db);
					bin_backup_list_rollback(&bin_backups);
					goto out_free_old;
				}
				bin_backup_list_commit(&bin_backups);
			}
		}
		node->already_installed = true;
		goto out_free_old;
	}

	total_deps = rec->u.cli.deps.build.count +
		     rec->u.cli.deps.static_deps.count +
		     rec->u.cli.deps.dynamic.count;
	if (total_deps > 0) {
		const struct rime_str_list *lists[3] = {
			&rec->u.cli.deps.build,
			&rec->u.cli.deps.static_deps,
			&rec->u.cli.deps.dynamic,
		};
		const char *kinds[3] = { "build", "static", "dynamic" };
		size_t k;

		bdeps = calloc(total_deps, sizeof(*bdeps));
		db_deps = calloc(total_deps, sizeof(*db_deps));
		if (!bdeps || !db_deps) {
			set_err(err, err_cap, "out of memory");
			ret = -ENOMEM;
			goto out_free_old;
		}
		if (rec->u.cli.deps.dynamic.count > 0) {
			dyn_targets = calloc(rec->u.cli.deps.dynamic.count,
					     sizeof(*dyn_targets));
			if (!dyn_targets) {
				set_err(err, err_cap, "out of memory");
				ret = -ENOMEM;
				goto out_free_old;
			}
		}

		for (k = 0; k < 3; k++) {
			for (i = 0; i < lists[k]->count; i++) {
				ssize_t didx = graph_find_node(
					graph, lists[k]->items[i]);

				if (didx < 0) {
					ret = -ENOENT;
					goto out_free_old;
				}
				bdeps[n_bdeps].name = lists[k]->items[i];
				bdeps[n_bdeps].kind = kinds[k];
				bdeps[n_bdeps].store_id =
					graph->nodes[didx].id.store_id;
				bdeps[n_bdeps].store_path =
					graph->nodes[didx].id.store_path;

				db_deps[n_bdeps].dep_store_id =
					graph->nodes[didx].id.store_id;
				db_deps[n_bdeps].dep_name =
					(char *)lists[k]->items[i];
				db_deps[n_bdeps].dep_hash =
					graph->nodes[didx].id.input_hash;
				db_deps[n_bdeps].dep_kind = (char *)kinds[k];
				n_bdeps++;

				if (k == 2) {
					dyn_targets[n_dyn].store_id =
						graph->nodes[didx].id.store_id;
					dyn_targets[n_dyn].store_path =
						graph->nodes[didx].id.store_path;
					n_dyn++;
				}
			}
		}
	}

	ret = rime_fetch_source(paths, rec->source.url, rec->source.sha256,
				archive_path, sizeof(archive_path),
				err, err_cap);
	if (ret < 0)
		goto out_free_old;

	n = snprintf(staging_dir, sizeof(staging_dir),
		     "%s/.staging-XXXXXX", paths->store_dir);
	if (n < 0 || (size_t)n >= sizeof(staging_dir)) {
		ret = -ENAMETOOLONG;
		goto out_free_old;
	}
	ret = rime_fs_mkdtemp(staging_dir);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create staging dir in '%s': %s",
			paths->store_dir, strerror(-ret));
		goto out_free_old;
	}
	staging_created = true;

	bopts.recipe = rec;
	bopts.paths = paths;
	bopts.identity = &node->id;
	bopts.archive_path = archive_path;
	bopts.deps = bdeps;
	bopts.n_deps = n_bdeps;
	bopts.staging_dir = staging_dir;

	ret = rime_build_cli_package(&bopts, err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = verify_staged_outputs(staging_dir, &rec->u.cli.outputs.bins,
				    err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = rime_macho_relocate_and_audit(staging_dir, node->id.store_path,
					    node->id.store_id, paths,
					    dyn_targets, n_dyn, &audit,
					    err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = check_bin_conflicts(db, paths, rec, force, err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = build_exposed_bins_json(&rec->u.cli.outputs.bins, &bins_json);
	if (ret < 0) {
		set_err(err, err_cap, "out of memory");
		goto out_cleanup;
	}

	ret = chmod_ro_tree_do(staging_dir);
	if (ret < 0) {
		set_err(err, err_cap, "failed to mark staging read-only: %s",
			strerror(-ret));
		goto out_cleanup;
	}

	if (dir_exists(node->id.store_path)) {
		if (db_existing) {
			n = snprintf(backup_dir, sizeof(backup_dir),
				     "%s/.backup-%ld-%s",
				     paths->store_dir, (long)getpid(),
				     node->id.short_hash);
			if (n < 0 || (size_t)n >= sizeof(backup_dir)) {
				ret = -ENAMETOOLONG;
				goto out_cleanup;
			}
			(void)rime_fs_rm_rf(backup_dir);
			if (rename(node->id.store_path, backup_dir) < 0) {
				ret = -errno;
				set_err(err, err_cap,
					"failed to back up existing store dir: %s",
					strerror(-ret));
				goto out_cleanup;
			}
			moved_old_to_backup = true;
		} else {
			ret = rime_fs_rm_rf(node->id.store_path);
			if (ret < 0) {
				set_err(err, err_cap,
					"failed to remove stale store dir '%s': %s",
					node->id.store_path, strerror(-ret));
				goto out_cleanup;
			}
		}
	}

	if (rename(staging_dir, node->id.store_path) < 0) {
		ret = -errno;
		set_err(err, err_cap, "failed to finalize store dir '%s': %s",
			node->id.store_path, strerror(-ret));
		goto out_restore_backup;
	}
	staging_created = false;
	moved_to_store = true;

	ret = install_bin_links_with_backup(paths, node->id.store_path,
					    &rec->u.cli.outputs.bins,
					    &bin_backups, err, err_cap);
	if (ret < 0)
		goto out_rollback_store;

	if (node->is_root) {
		ret = backup_stale_superseded_bins(
			paths->bin_dir, cur_pkgs, n_cur_pkgs,
			rec->package.name, node->id.store_id,
			&bin_backups, err, err_cap);
		if (ret < 0)
			goto out_rollback_store;
	}

	{
		struct rime_db_package db_pkg = {
			.store_id = node->id.store_id,
			.name = rec->package.name,
			.upstream_version = rec->package.upstream_version,
			.revision = (int)rec->package.revision,
			.arch = (char *)arch,
			.macos_sdk = (char *)macos_sdk,
			.input_hash = node->id.input_hash,
			.store_path = node->id.store_path,
			.importer = rec->source.importer,
			.origin_ref = rec->source.origin_ref,
			.src_url = rec->source.url,
			.src_sha256 = rec->source.sha256,
			.installed_on_request = node->is_root ||
				(db_existing && old_pkg.installed_on_request),
			.exposed_bins_json = bins_json,
			.installed_at = (int64_t)time(NULL),
		};

		ret = rime_db_begin(db);
		if (ret < 0) {
			set_err(err, err_cap, "db begin failed: %s",
				strerror(-ret));
			goto out_rollback_store;
		}
		if (db_existing) {
			ret = rime_db_delete_package(db, node->id.store_id);
			if (ret < 0) {
				(void)rime_db_rollback(db);
				set_err(err, err_cap,
					"db delete failed: %s", strerror(-ret));
				goto out_rollback_store;
			}
		}
		ret = rime_db_insert_package(db, &db_pkg, db_deps, n_bdeps,
					     (const char *const *)audit.system_deps,
					     audit.n_system_deps);
		if (ret < 0) {
			(void)rime_db_rollback(db);
			set_err(err, err_cap, "db insert failed: %s",
				strerror(-ret));
			goto out_rollback_store;
		}
		ret = update_superseded_pkgs_in_tx(
			db, cur_pkgs, n_cur_pkgs, rec->package.name,
			node->id.store_id, node->is_root,
			&rec->u.cli.outputs.bins, err, err_cap);
		if (ret < 0) {
			(void)rime_db_rollback(db);
			goto out_rollback_store;
		}
		ret = rime_db_commit(db);
		if (ret < 0) {
			(void)rime_db_rollback(db);
			set_err(err, err_cap, "db commit failed: %s",
				strerror(-ret));
			goto out_rollback_store;
		}
	}

	bin_backup_list_commit(&bin_backups);
	if (moved_old_to_backup)
		(void)rime_fs_rm_rf(backup_dir);
	goto out_cleanup;

out_rollback_store:
	bin_backup_list_rollback(&bin_backups);
	if (moved_to_store)
		(void)rime_fs_rm_rf(node->id.store_path);
out_restore_backup:
	if (moved_old_to_backup)
		(void)rename(backup_dir, node->id.store_path);
out_cleanup:
	if (staging_created)
		(void)rime_fs_rm_rf(staging_dir);
	rime_macho_audit_free(&audit);
out_free_old:
	bin_backup_list_free(&bin_backups);
	free(bins_json);
	rime_db_package_list_free(cur_pkgs, n_cur_pkgs);
	rime_db_package_free(&old_pkg);
	free(dyn_targets);
	free(db_deps);
	free(bdeps);
out:
	return ret;
}

int rime_store_install_recipe_file(const struct rime_paths *paths,
				   const char *recipe_path,
				   bool force,
				   char *err, size_t err_cap)
{
	int ret = 0;
	char recipe_dir[PATH_MAX];
	struct rime_db *db = NULL;
	struct rime_db_package *installed = NULL;
	size_t n_installed = 0;
	struct install_graph graph = { 0 };
	struct rime_dag dag;
	size_t root_idx = 0;
	size_t cursor = 0;
	char **order = NULL;
	size_t order_count = 0;
	const char *arch;
	char macos_sdk[64];
	size_t i;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !recipe_path) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	rime_dag_init(&dag);

	ret = get_dirname(recipe_path, recipe_dir, sizeof(recipe_dir));
	if (ret < 0)
		goto out;

	ret = rime_paths_ensure_dirs(paths);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create scope dirs in '%s': %s",
			paths->prefix, strerror(-ret));
		goto out;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database '%s': %s",
			paths->db_path, strerror(-ret));
		goto out;
	}

	ret = rime_db_list_packages(db, &installed, &n_installed);
	if (ret < 0) {
		set_err(err, err_cap, "failed to read installed packages: %s",
			strerror(-ret));
		goto out_free;
	}

	{
		struct rime_recipe root_rec;

		ret = rime_recipe_load_file(recipe_path, &root_rec,
					    err, err_cap);
		if (ret < 0)
			goto out_free;

		if (root_rec.package.kind != RIME_RECIPE_CLI) {
			rime_recipe_free(&root_rec);
			set_err(err, err_cap,
				"cask installation is not implemented yet");
			ret = -ENOSYS;
			goto out_free;
		}

		ret = graph_add_node(&graph, root_rec.package.name, &root_idx);
		if (ret < 0) {
			rime_recipe_free(&root_rec);
			set_err(err, err_cap, "out of memory");
			goto out_free;
		}
		graph.nodes[root_idx].from_recipe = true;
		graph.nodes[root_idx].recipe = root_rec;
		graph.nodes[root_idx].is_root = true;

		ret = rime_dag_add_node(&dag, graph.nodes[root_idx].name);
		if (ret < 0)
			goto out_free;
	}

	while (cursor < graph.count) {
		if (graph.nodes[cursor].from_recipe) {
			const struct rime_recipe_deps *d =
				&graph.nodes[cursor].recipe.u.cli.deps;

			ret = enqueue_dep_list(&graph, &dag,
					       graph.nodes[cursor].name,
					       &d->build, recipe_dir,
					       installed, n_installed,
					       err, err_cap);
			if (ret == 0)
				ret = enqueue_dep_list(&graph, &dag,
						       graph.nodes[cursor].name,
						       &d->static_deps,
						       recipe_dir,
						       installed, n_installed,
						       err, err_cap);
			if (ret == 0)
				ret = enqueue_dep_list(&graph, &dag,
						       graph.nodes[cursor].name,
						       &d->dynamic, recipe_dir,
						       installed, n_installed,
						       err, err_cap);
			if (ret < 0)
				goto out_free;
		}
		cursor++;
	}

	ret = rime_dag_toposort(&dag, &order, &order_count, err, err_cap);
	if (ret < 0)
		goto out_free;

	arch = rime_host_arch();
	ret = rime_detect_macos_sdk(macos_sdk, sizeof(macos_sdk));
	if (ret < 0) {
		set_err(err, err_cap, "failed to detect macOS SDK: %s",
			strerror(-ret));
		goto out_free;
	}

	for (i = 0; i < order_count; i++) {
		ssize_t nidx = graph_find_node(&graph, order[i]);
		struct install_node *node;

		if (nidx < 0) {
			ret = -ENOENT;
			goto out_free;
		}
		node = &graph.nodes[nidx];

		if (node->from_recipe) {
			const struct rime_recipe_deps *d =
				&node->recipe.u.cli.deps;
			size_t total = d->build.count + d->static_deps.count +
				       d->dynamic.count;
			struct rime_input_dep *hdeps = NULL;
			size_t pos = 0;
			size_t j;
			const struct rime_str_list *lists[3] = {
				&d->build, &d->static_deps, &d->dynamic
			};
			const char *kinds[3] = { "build", "static", "dynamic" };
			size_t k;

			if (total > 0) {
				hdeps = calloc(total, sizeof(*hdeps));
				if (!hdeps) {
					ret = -ENOMEM;
					goto out_free;
				}
				for (k = 0; k < 3; k++) {
					for (j = 0; j < lists[k]->count; j++) {
						ssize_t di = graph_find_node(
							&graph,
							lists[k]->items[j]);
						if (di < 0) {
							free(hdeps);
							ret = -ENOENT;
							goto out_free;
						}
						hdeps[pos].name =
							lists[k]->items[j];
						hdeps[pos].kind = kinds[k];
						hdeps[pos].input_hash =
							graph.nodes[di].id.input_hash;
						pos++;
					}
				}
			}

			ret = rime_hash_input_compute(&node->recipe, paths,
						      arch, macos_sdk,
						      hdeps, pos,
						      &node->id, err, err_cap);
			free(hdeps);
			if (ret < 0)
				goto out_free;

			ret = install_one_node_do(db, paths, &graph, node,
						  arch, macos_sdk, force,
						  err, err_cap);
			if (ret < 0)
				goto out_free;
		}
	}

out_free:
	rime_dag_order_free(order, order_count);
	rime_dag_free(&dag);
	install_graph_free(&graph);
	rime_db_package_list_free(installed, n_installed);
	rime_db_close(db);
out:
	return ret;
}

int rime_store_remove_pkg(const struct rime_paths *paths,
			  const char *target,
			  bool force,
			  char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_package pkg = { 0 };
	bool found = false;
	struct rime_db_package *all_pkgs = NULL;
	size_t n_all = 0;
	size_t i;
	size_t j;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !target || target[0] == '\0') {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		if (ret == -ENOENT)
			set_err(err, err_cap, "'%s' is not installed in %s scope",
				target, rime_scope_name(paths->scope));
		else
			set_err(err, err_cap, "failed to open database: %s",
				strerror(-ret));
		goto out;
	}

	ret = rime_db_get_package(db, target, &pkg, &found);
	if (ret < 0)
		goto out_free;

	ret = rime_db_list_packages(db, &all_pkgs, &n_all);
	if (ret < 0)
		goto out_free;

	if (!found) {
		size_t match_idx = 0;
		size_t matches = 0;

		for (i = 0; i < n_all; i++) {
			if (strcmp(all_pkgs[i].name, target) == 0) {
				match_idx = i;
				matches++;
			}
		}

		if (matches == 0) {
			struct rime_db_app app = { 0 };
			bool app_found = false;

			if (rime_db_get_app(db, target, &app, &app_found) == 0 &&
			    app_found) {
				rime_db_app_free(&app);
				set_err(err, err_cap,
					"cask removal is not implemented yet");
				ret = -ENOSYS;
			} else {
				set_err(err, err_cap,
					"'%s' is not installed in %s scope",
					target, rime_scope_name(paths->scope));
				ret = -ENOENT;
			}
			goto out_free;
		} else if (matches > 1) {
			set_err(err, err_cap,
				"multiple versions of '%s' installed; specify exact store_id",
				target);
			ret = -EINVAL;
			goto out_free;
		}

		ret = rime_db_get_package(db, all_pkgs[match_idx].store_id,
					  &pkg, &found);
		if (ret < 0 || !found) {
			ret = ret < 0 ? ret : -ENOENT;
			goto out_free;
		}
	}

	if (!force) {
		for (i = 0; i < n_all; i++) {
			struct rime_db_dep *deps = NULL;
			size_t n_deps = 0;

			if (strcmp(all_pkgs[i].store_id, pkg.store_id) == 0)
				continue;

			ret = rime_db_get_package_deps(db,
						       all_pkgs[i].store_id,
						       &deps, &n_deps);
			if (ret < 0)
				goto out_free;

			for (j = 0; j < n_deps; j++) {
				if (strcmp(deps[j].dep_kind, "dynamic") == 0 &&
				    strcmp(deps[j].dep_store_id,
					   pkg.store_id) == 0) {
					set_err(err, err_cap,
						"cannot remove '%s': dynamically required by '%s' (pass --force to override)",
						pkg.store_id,
						all_pkgs[i].store_id);
					rime_db_dep_list_free(deps, n_deps);
					ret = -EBUSY;
					goto out_free;
				}
			}
			rime_db_dep_list_free(deps, n_deps);
		}
	}

	ret = validate_db_store_entry(paths, pkg.store_id, pkg.store_path,
				      err, err_cap);
	if (ret < 0)
		goto out_free;

	ret = rime_db_begin(db);
	if (ret < 0) {
		set_err(err, err_cap, "db begin failed: %s", strerror(-ret));
		goto out_free;
	}

	ret = rime_db_delete_package(db, pkg.store_id);
	if (ret < 0) {
		set_err(err, err_cap, "db delete failed: %s", strerror(-ret));
		(void)rime_db_rollback(db);
		goto out_free;
	}

	ret = rime_db_commit(db);
	if (ret < 0) {
		set_err(err, err_cap, "db commit failed: %s", strerror(-ret));
		(void)rime_db_rollback(db);
		goto out_free;
	}

	ret = remove_bin_symlinks_for_store(paths->bin_dir, pkg.store_path);
	if (ret < 0) {
		set_err(err, err_cap,
			"removed DB row but failed removing bin symlinks: %s",
			strerror(-ret));
		goto out_free;
	}

	ret = rime_fs_rm_rf(pkg.store_path);
	if (ret < 0)
		set_err(err, err_cap, "removed DB row but failed deleting '%s': %s",
			pkg.store_path, strerror(-ret));

out_free:
	rime_db_package_list_free(all_pkgs, n_all);
	rime_db_package_free(&pkg);
	rime_db_close(db);
out:
	return ret;
}

void rime_gc_result_free(struct rime_gc_result *res)
{
	size_t i;

	if (!res)
		goto out;

	for (i = 0; i < res->removed_count; i++)
		free(res->removed_ids[i]);
	free(res->removed_ids);
	memset(res, 0, sizeof(*res));
out:
	return;
}

int rime_store_gc(const struct rime_paths *paths,
		  struct rime_gc_result *out,
		  char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_package *pkgs = NULL;
	size_t n_pkgs = 0;
	bool *reachable = NULL;
	size_t *queue = NULL;
	size_t q_head = 0;
	size_t q_tail = 0;
	size_t i;
	size_t j;
	size_t k;
	bool in_tx = false;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	memset(out, 0, sizeof(*out));

	{
		struct stat st;

		if (lstat(paths->db_path, &st) < 0) {
			if (errno == ENOENT)
				goto out;
			ret = -errno;
			set_err(err, err_cap, "stat failed for '%s': %s",
				paths->db_path, strerror(-ret));
			goto out;
		}
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database: %s",
			strerror(-ret));
		goto out;
	}

	ret = rime_db_list_packages(db, &pkgs, &n_pkgs);
	if (ret < 0)
		goto out_free;

	if (n_pkgs == 0)
		goto out_free;

	reachable = calloc(n_pkgs, sizeof(*reachable));
	queue = calloc(n_pkgs, sizeof(*queue));
	if (!reachable || !queue) {
		ret = -ENOMEM;
		goto out_free;
	}

	for (i = 0; i < n_pkgs; i++) {
		if (pkgs[i].installed_on_request) {
			reachable[i] = true;
			queue[q_tail++] = i;
		}
	}

	while (q_head < q_tail) {
		size_t u = queue[q_head++];
		struct rime_db_dep *deps = NULL;
		size_t n_deps = 0;

		ret = rime_db_get_package_deps(db, pkgs[u].store_id,
					       &deps, &n_deps);
		if (ret < 0)
			goto out_free;

		for (j = 0; j < n_deps; j++) {
			if (strcmp(deps[j].dep_kind, "dynamic") != 0)
				continue;
			for (k = 0; k < n_pkgs; k++) {
				if (!reachable[k] &&
				    strcmp(pkgs[k].store_id,
					   deps[j].dep_store_id) == 0) {
					reachable[k] = true;
					queue[q_tail++] = k;
					break;
				}
			}
		}
		rime_db_dep_list_free(deps, n_deps);
	}

	for (i = 0; i < n_pkgs; i++) {
		if (reachable[i])
			out->kept_count++;
	}

	if (out->kept_count == n_pkgs)
		goto out_free;

	for (i = 0; i < n_pkgs; i++) {
		if (reachable[i])
			continue;
		ret = validate_db_store_entry(paths, pkgs[i].store_id,
					      pkgs[i].store_path,
					      err, err_cap);
		if (ret < 0)
			goto out_free;
	}

	out->removed_ids = calloc(n_pkgs - out->kept_count,
				  sizeof(*out->removed_ids));
	if (!out->removed_ids) {
		ret = -ENOMEM;
		goto out_free;
	}

	ret = rime_db_begin(db);
	if (ret < 0)
		goto out_free;
	in_tx = true;

	for (i = 0; i < n_pkgs; i++) {
		if (reachable[i])
			continue;

		ret = rime_db_delete_package(db, pkgs[i].store_id);
		if (ret < 0)
			goto out_rollback;

		out->removed_ids[out->removed_count] = strdup(pkgs[i].store_id);
		if (!out->removed_ids[out->removed_count]) {
			ret = -ENOMEM;
			goto out_rollback;
		}
		out->removed_count++;
	}

	ret = rime_db_commit(db);
	if (ret < 0)
		goto out_rollback;
	in_tx = false;

	for (i = 0; i < n_pkgs; i++) {
		if (reachable[i])
			continue;
		(void)remove_bin_symlinks_for_store(paths->bin_dir,
						    pkgs[i].store_path);
		ret = rime_fs_rm_rf(pkgs[i].store_path);
		if (ret < 0) {
			set_err(err, err_cap,
				"failed deleting store dir '%s': %s",
				pkgs[i].store_path, strerror(-ret));
			break;
		}
	}

	goto out_free;

out_rollback:
	if (in_tx)
		(void)rime_db_rollback(db);
	rime_gc_result_free(out);
out_free:
	free(queue);
	free(reachable);
	rime_db_package_list_free(pkgs, n_pkgs);
	rime_db_close(db);
out:
	return ret;
}

static int verify_codesign_walk(const char *dir, char *err, size_t err_cap)
{
	int ret = 0;
	DIR *d = opendir(dir);
	struct dirent *ent;

	if (!d) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		char full[PATH_MAX];
		struct stat st;
		int n;

		errno = 0;
		ent = readdir(d);
		if (!ent) {
			if (errno != 0)
				ret = -errno;
			break;
		}
		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

		n = snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(full)) {
			ret = -ENAMETOOLONG;
			break;
		}

		if (lstat(full, &st) < 0) {
			ret = -errno;
			break;
		}
		if (S_ISLNK(st.st_mode))
			continue;

		if (S_ISDIR(st.st_mode)) {
			ret = verify_codesign_walk(full, err, err_cap);
			if (ret < 0)
				break;
		} else if (S_ISREG(st.st_mode)) {
			bool is_mo = false;

			ret = rime_macho_is_macho(full, &is_mo);
			if (ret < 0)
				break;
			if (is_mo) {
				const char *const argv[] = {
					"/usr/bin/codesign", "--verify",
					"--strict", full, NULL
				};
				static const char *const envp[] = {
					"PATH=/usr/bin:/bin:/usr/sbin:/sbin",
					NULL
				};
				struct rime_proc_opts popts = {
					.argv = argv,
					.envp = envp,
					.use_path = false,
					.max_capture = 64U * 1024U,
				};
				struct rime_proc_result res = { 0 };

				ret = rime_proc_run(&popts, &res);
				if (ret < 0) {
					set_err(err, err_cap,
						"codesign spawn failed for '%s': %s",
						full, strerror(-ret));
					break;
				}
				if (res.term_signal != 0 || res.exit_code != 0) {
					set_err(err, err_cap,
						"codesign verification failed for '%s': %s",
						full,
						(res.stderr_buf && res.stderr_buf[0]) ?
						res.stderr_buf : "invalid signature");
					rime_proc_result_free(&res);
					ret = -EACCES;
					break;
				}
				rime_proc_result_free(&res);
			}
		}
	}

	closedir(d);
out:
	return ret;
}

static int verify_pkg_bins(const struct rime_paths *paths,
			   const struct rime_db_package *pkg,
			   char *err, size_t err_cap)
{
	int ret = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	size_t idx;
	size_t max;
	yyjson_val *val;
	size_t plen = strlen(pkg->store_path);

	doc = yyjson_read(pkg->exposed_bins_json,
			  strlen(pkg->exposed_bins_json), 0);
	if (!doc)
		goto out;

	root = yyjson_doc_get_root(doc);
	yyjson_arr_foreach(root, idx, max, val) {
		const char *bname = yyjson_get_str(val);
		char link_path[PATH_MAX];
		char target[PATH_MAX];
		struct stat st;
		ssize_t rlen;

		if (!bname)
			continue;

		snprintf(link_path, sizeof(link_path), "%s/%s",
			 paths->bin_dir, bname);
		if (lstat(link_path, &st) < 0 || !S_ISLNK(st.st_mode)) {
			set_err(err, err_cap,
				"missing bin symlink '%s' for '%s'",
				link_path, pkg->store_id);
			ret = -ENOENT;
			break;
		}
		rlen = readlink(link_path, target, sizeof(target) - 1);
		if (rlen <= 0) {
			ret = -errno;
			break;
		}
		target[rlen] = '\0';
		if (strncmp(target, pkg->store_path, plen) != 0 ||
		    target[plen] != '/' ||
		    stat(link_path, &st) < 0) {
			set_err(err, err_cap,
				"broken bin symlink '%s' -> '%s' for '%s'",
				link_path, target, pkg->store_id);
			ret = -ENOENT;
			break;
		}
	}

	yyjson_doc_free(doc);
out:
	return ret;
}

int rime_store_verify(const struct rime_paths *paths,
		      struct rime_verify_result *out,
		      char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_package *pkgs = NULL;
	size_t n_pkgs = 0;
	size_t i;
	size_t j;
	char first_err[512] = { 0 };

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	memset(out, 0, sizeof(*out));

	ret = rime_db_open(&db, paths->db_path, true);
	if (ret == -ENOENT) {
		ret = 0;
		goto out;
	}
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database: %s",
			strerror(-ret));
		goto out;
	}

	ret = rime_db_list_packages(db, &pkgs, &n_pkgs);
	if (ret < 0)
		goto out_close;

	for (i = 0; i < n_pkgs; i++) {
		struct rime_db_dep *deps = NULL;
		size_t n_deps = 0;
		const char **dyn_ids = NULL;
		size_t n_dyn = 0;
		struct rime_macho_audit audit = { 0 };
		char pkg_err[512] = { 0 };
		int vret = 0;

		out->packages_checked++;

		if (!dir_exists(pkgs[i].store_path)) {
			snprintf(pkg_err, sizeof(pkg_err),
				 "missing store directory '%s' for '%s'",
				 pkgs[i].store_path, pkgs[i].store_id);
			vret = -ENOENT;
			goto next_pkg;
		}

		vret = verify_pkg_bins(paths, &pkgs[i], pkg_err,
				       sizeof(pkg_err));
		if (vret < 0)
			goto next_pkg;

		vret = rime_db_get_package_deps(db, pkgs[i].store_id,
						&deps, &n_deps);
		if (vret < 0)
			goto next_pkg;

		if (n_deps > 0) {
			dyn_ids = calloc(n_deps, sizeof(*dyn_ids));
			if (!dyn_ids) {
				vret = -ENOMEM;
				goto next_pkg;
			}
			for (j = 0; j < n_deps; j++) {
				if (strcmp(deps[j].dep_kind, "dynamic") == 0)
					dyn_ids[n_dyn++] = deps[j].dep_store_id;
			}
		}

		vret = rime_macho_audit_dir(pkgs[i].store_path,
					    pkgs[i].store_id, paths,
					    dyn_ids, n_dyn, true, &audit,
					    pkg_err, sizeof(pkg_err));
		if (vret == 0)
			vret = verify_codesign_walk(pkgs[i].store_path,
						    pkg_err, sizeof(pkg_err));

next_pkg:
		if (vret < 0) {
			out->failures++;
			if (first_err[0] == '\0')
				snprintf(first_err, sizeof(first_err), "%s",
					 pkg_err[0] ? pkg_err : strerror(-vret));
		}
		rime_macho_audit_free(&audit);
		free(dyn_ids);
		rime_db_dep_list_free(deps, n_deps);
	}

	if (out->failures > 0) {
		set_err(err, err_cap, "%s", first_err);
		ret = -EACCES;
	}

	rime_db_package_list_free(pkgs, n_pkgs);
out_close:
	rime_db_close(db);
out:
	return ret;
}
