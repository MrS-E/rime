#include "store/hash_input.h"
#include "core/dag.h"
#include "core/fs.h"
#include "core/proc.h"
#include "yyjson/yyjson.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

struct byte_buf {
	unsigned char *data;
	size_t len;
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

const char *rime_host_arch(void)
{
	struct utsname u;
	const char *arch = "arm64";

	if (uname(&u) == 0) {
		if (strcmp(u.machine, "arm64") == 0)
			arch = "arm64";
		else if (strcmp(u.machine, "x86_64") == 0)
			arch = "x86_64";
	}

	return arch;
}

static int run_xcrun_arg(const char *arg, char *out, size_t cap)
{
	int ret = 0;
	const char *const argv[] = { "/usr/bin/xcrun", arg, NULL };
	const char *const envp[] = {
		"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL
	};
	struct rime_proc_opts opts = {
		.argv = argv,
		.envp = envp,
		.use_path = false,
		.max_capture = 4096,
	};
	struct rime_proc_result res = { 0 };
	size_t len;

	ret = rime_proc_run(&opts, &res);
	if (ret < 0)
		goto out_free;

	if (res.term_signal != 0 || res.exit_code != 0 || !res.stdout_buf) {
		ret = -EIO;
		goto out_free;
	}

	len = res.stdout_len;
	while (len > 0 && (res.stdout_buf[len - 1] == '\n' ||
			   res.stdout_buf[len - 1] == '\r' ||
			   res.stdout_buf[len - 1] == ' ')) {
		len--;
	}

	if (len == 0) {
		ret = -ENOENT;
		goto out_free;
	}

	if (len >= cap) {
		ret = -ENAMETOOLONG;
		goto out_free;
	}

	memcpy(out, res.stdout_buf, len);
	out[len] = '\0';

out_free:
	rime_proc_result_free(&res);
	return ret;
}

static int read_sdk_version_json(const char *sdk_path, char *out, size_t cap)
{
	int ret = 0;
	char json_path[PATH_MAX];
	char *buf = NULL;
	size_t len = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *ver_val;
	const char *ver;
	int n;

	n = snprintf(json_path, sizeof(json_path), "%s/SDKSettings.json",
		     sdk_path);
	if (n < 0 || (size_t)n >= sizeof(json_path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_read_file(json_path, &buf, &len);
	if (ret < 0)
		goto out;

	doc = yyjson_read(buf, len, 0);
	if (!doc) {
		ret = -EINVAL;
		goto out_free;
	}

	root = yyjson_doc_get_root(doc);
	ver_val = yyjson_obj_get(root, "Version");
	ver = yyjson_get_str(ver_val);
	if (!ver || ver[0] == '\0') {
		ret = -ENOENT;
		goto out_free;
	}

	if (strlen(ver) >= cap) {
		ret = -ENAMETOOLONG;
		goto out_free;
	}

	snprintf(out, cap, "%s", ver);

out_free:
	yyjson_doc_free(doc);
	free(buf);
out:
	return ret;
}

int rime_detect_macos_sdk(char *out, size_t cap)
{
	int ret = 0;
	char sdk_path[PATH_MAX];

	if (!out || cap < 2) {
		ret = -EINVAL;
		goto out;
	}

	out[0] = '\0';
	ret = run_xcrun_arg("--show-sdk-path", sdk_path, sizeof(sdk_path));
	if (ret == 0) {
		ret = read_sdk_version_json(sdk_path, out, cap);
		if (ret == 0)
			goto out;
	}

	ret = run_xcrun_arg("--show-sdk-version", out, cap);
out:
	return ret;
}

static int bb_reserve(struct byte_buf *b, size_t extra)
{
	int ret = 0;
	size_t need;
	size_t new_cap;
	unsigned char *grown;

	if (extra > SIZE_MAX - b->len) {
		ret = -ENOMEM;
		goto out;
	}

	need = b->len + extra;
	if (need <= b->cap)
		goto out;

	new_cap = b->cap ? b->cap : 1024;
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

static int bb_put_u32(struct byte_buf *b, uint32_t v)
{
	int ret = 0;
	unsigned char tmp[4];

	ret = bb_reserve(b, 4);
	if (ret < 0)
		goto out;

	tmp[0] = (unsigned char)((v >> 24) & 0xffU);
	tmp[1] = (unsigned char)((v >> 16) & 0xffU);
	tmp[2] = (unsigned char)((v >> 8) & 0xffU);
	tmp[3] = (unsigned char)(v & 0xffU);
	memcpy(b->data + b->len, tmp, 4);
	b->len += 4;
out:
	return ret;
}

static int bb_put_u64(struct byte_buf *b, uint64_t v)
{
	int ret = 0;

	ret = bb_put_u32(b, (uint32_t)(v >> 32));
	if (ret == 0)
		ret = bb_put_u32(b, (uint32_t)(v & 0xffffffffU));

	return ret;
}

static int bb_put_str(struct byte_buf *b, const char *s)
{
	int ret = 0;
	size_t len;

	if (!s) {
		ret = bb_put_u32(b, 0xffffffffU);
		goto out;
	}

	len = strlen(s);
	if (len > UINT32_MAX - 1) {
		ret = -EINVAL;
		goto out;
	}

	ret = bb_put_u32(b, (uint32_t)len);
	if (ret < 0)
		goto out;

	if (len > 0) {
		ret = bb_reserve(b, len);
		if (ret < 0)
			goto out;
		memcpy(b->data + b->len, s, len);
		b->len += len;
	}
out:
	return ret;
}

static int bb_put_hex_lower(struct byte_buf *b, const char *hex)
{
	int ret = 0;
	char buf[RIME_SHA256_HEX_LEN + 1];
	size_t i;

	if (!hex || strlen(hex) != RIME_SHA256_HEX_LEN) {
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		if (!isxdigit((unsigned char)hex[i])) {
			ret = -EINVAL;
			goto out;
		}
		buf[i] = (char)tolower((unsigned char)hex[i]);
	}
	buf[RIME_SHA256_HEX_LEN] = '\0';

	ret = bb_put_str(b, buf);
out:
	return ret;
}

static int cmp_str_ptr(const void *a, const void *b)
{
	const char *const *sa = a;
	const char *const *sb = b;

	return strcmp(*sa, *sb);
}

static int cmp_input_dep(const void *a, const void *b)
{
	const struct rime_input_dep *da = a;
	const struct rime_input_dep *db = b;
	int c;

	c = strcmp(da->kind, db->kind);
	if (c == 0)
		c = strcmp(da->name, db->name);
	if (c == 0)
		c = strcmp(da->input_hash, db->input_hash);

	return c;
}

static int check_declared_deps(const struct rime_str_list *declared,
			       const char *kind,
			       const struct rime_input_dep *deps,
			       size_t n_deps, bool *matched,
			       char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	size_t j;

	for (i = 0; i < declared->count; i++) {
		const char *name = declared->items[i];
		bool found = false;

		for (j = 0; j < n_deps; j++) {
			if (!deps[j].name || !deps[j].kind || !deps[j].input_hash)
				continue;
			if (strcmp(deps[j].kind, kind) == 0 &&
			    strcmp(deps[j].name, name) == 0) {
				if (found) {
					set_err(err, err_cap,
						"duplicate dep hash for %s (%s)",
						name, kind);
					ret = -EINVAL;
					goto out;
				}
				found = true;
				matched[j] = true;
			}
		}

		if (!found) {
			set_err(err, err_cap,
				"missing input_hash for %s dependency '%s'",
				kind, name);
			ret = -EINVAL;
			goto out;
		}
	}
out:
	return ret;
}

static int validate_and_sort_deps(const struct rime_recipe *recipe,
				  const struct rime_input_dep *deps,
				  size_t n_deps,
				  struct rime_input_dep **out_sorted,
				  char *err, size_t err_cap)
{
	int ret = 0;
	bool *matched = NULL;
	struct rime_input_dep *sorted = NULL;
	size_t i;

	*out_sorted = NULL;

	if (n_deps > 0 && !deps) {
		set_err(err, err_cap, "null deps array");
		ret = -EINVAL;
		goto out;
	}

	if (n_deps > 0) {
		matched = calloc(n_deps, sizeof(*matched));
		sorted = calloc(n_deps, sizeof(*sorted));
		if (!matched || !sorted) {
			set_err(err, err_cap, "out of memory");
			ret = -ENOMEM;
			goto out_free;
		}
		memcpy(sorted, deps, n_deps * sizeof(*sorted));
	}

	ret = check_declared_deps(&recipe->u.cli.deps.build, "build",
				  deps, n_deps, matched, err, err_cap);
	if (ret < 0)
		goto out_free;

	ret = check_declared_deps(&recipe->u.cli.deps.static_deps, "static",
				  deps, n_deps, matched, err, err_cap);
	if (ret < 0)
		goto out_free;

	ret = check_declared_deps(&recipe->u.cli.deps.dynamic, "dynamic",
				  deps, n_deps, matched, err, err_cap);
	if (ret < 0)
		goto out_free;

	for (i = 0; i < n_deps; i++) {
		if (!matched[i]) {
			set_err(err, err_cap,
				"unexpected dependency '%s' (%s) not declared in recipe",
				deps[i].name ? deps[i].name : "",
				deps[i].kind ? deps[i].kind : "");
			ret = -EINVAL;
			goto out_free;
		}
		if (strlen(deps[i].input_hash) != RIME_SHA256_HEX_LEN) {
			set_err(err, err_cap,
				"invalid input_hash length for dependency '%s'",
				deps[i].name);
			ret = -EINVAL;
			goto out_free;
		}
	}

	if (n_deps > 1)
		qsort(sorted, n_deps, sizeof(*sorted), cmp_input_dep);

	*out_sorted = sorted;
	sorted = NULL;

out_free:
	free(sorted);
	free(matched);
out:
	return ret;
}

int rime_hash_input_compute(const struct rime_recipe *recipe,
			    const struct rime_paths *paths,
			    const char *arch,
			    const char *macos_sdk,
			    const struct rime_input_dep *deps,
			    size_t n_deps,
			    struct rime_input_identity *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	struct byte_buf b = { 0 };
	struct rime_input_dep *sorted_deps = NULL;
	const char **sorted_bins = NULL;
	size_t n_bins = 0;
	size_t i;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!recipe || !paths || !arch || arch[0] == '\0' ||
	    !macos_sdk || macos_sdk[0] == '\0' || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	if (recipe->package.kind != RIME_RECIPE_CLI) {
		set_err(err, err_cap,
			"store input hash applies only to cli recipes");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_recipe_validate(recipe, err, err_cap);
	if (ret < 0)
		goto out;

	ret = validate_and_sort_deps(recipe, deps, n_deps, &sorted_deps,
				     err, err_cap);
	if (ret < 0)
		goto out;

	memset(out, 0, sizeof(*out));

	ret = bb_put_str(&b, "rime-input-hash-v1");
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, paths->store_dir);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, arch);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, macos_sdk);
	if (ret < 0)
		goto out_free;

	ret = bb_put_str(&b, recipe->package.name);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, recipe->package.upstream_version);
	if (ret < 0)
		goto out_free;
	ret = bb_put_u64(&b, (uint64_t)recipe->package.revision);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, recipe->package.license);
	if (ret < 0)
		goto out_free;

	ret = bb_put_str(&b, recipe->source.url);
	if (ret < 0)
		goto out_free;
	ret = bb_put_hex_lower(&b, recipe->source.sha256);
	if (ret < 0)
		goto out_free;

	ret = bb_put_str(&b, rime_build_preset_str(recipe->u.cli.build.preset));
	if (ret < 0)
		goto out_free;
	ret = bb_put_u64(&b, (uint64_t)recipe->u.cli.build.flags.count);
	if (ret < 0)
		goto out_free;
	for (i = 0; i < recipe->u.cli.build.flags.count; i++) {
		ret = bb_put_str(&b, recipe->u.cli.build.flags.items[i]);
		if (ret < 0)
			goto out_free;
	}

	ret = bb_put_str(&b, recipe->u.cli.build.pre_build);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, recipe->u.cli.build.build);
	if (ret < 0)
		goto out_free;
	ret = bb_put_str(&b, recipe->u.cli.build.install);
	if (ret < 0)
		goto out_free;

	n_bins = recipe->u.cli.outputs.bins.count;
	ret = bb_put_u64(&b, (uint64_t)n_bins);
	if (ret < 0)
		goto out_free;
	if (n_bins > 0) {
		sorted_bins = calloc(n_bins, sizeof(*sorted_bins));
		if (!sorted_bins) {
			ret = -ENOMEM;
			goto out_free;
		}
		for (i = 0; i < n_bins; i++)
			sorted_bins[i] = recipe->u.cli.outputs.bins.items[i];
		qsort(sorted_bins, n_bins, sizeof(*sorted_bins), cmp_str_ptr);
		for (i = 0; i < n_bins; i++) {
			ret = bb_put_str(&b, sorted_bins[i]);
			if (ret < 0)
				goto out_free;
		}
	}

	ret = bb_put_u64(&b, (uint64_t)n_deps);
	if (ret < 0)
		goto out_free;
	for (i = 0; i < n_deps; i++) {
		ret = bb_put_str(&b, sorted_deps[i].kind);
		if (ret < 0)
			goto out_free;
		ret = bb_put_str(&b, sorted_deps[i].name);
		if (ret < 0)
			goto out_free;
		ret = bb_put_hex_lower(&b, sorted_deps[i].input_hash);
		if (ret < 0)
			goto out_free;
	}

	ret = rime_sha256_buf(b.data, b.len, out->input_hash);
	if (ret < 0) {
		set_err(err, err_cap, "SHA-256 computation failed");
		goto out_free;
	}

	memcpy(out->short_hash, out->input_hash, RIME_SHORT_HASH_LEN);
	out->short_hash[RIME_SHORT_HASH_LEN] = '\0';

	n = snprintf(out->store_id, sizeof(out->store_id), "%s-%s-%s-%s",
		     recipe->package.name,
		     recipe->package.upstream_version,
		     out->short_hash,
		     arch);
	if (n < 0 || (size_t)n >= sizeof(out->store_id)) {
		set_err(err, err_cap, "store_id exceeds maximum length");
		ret = -ENAMETOOLONG;
		goto out_free;
	}

	n = snprintf(out->store_path, sizeof(out->store_path), "%s/%s",
		     paths->store_dir, out->store_id);
	if (n < 0 || (size_t)n >= sizeof(out->store_path)) {
		set_err(err, err_cap, "store_path exceeds PATH_MAX");
		ret = -ENAMETOOLONG;
	}

out_free:
	free(sorted_bins);
	free(sorted_deps);
	free(b.data);
	if (ret == -ENOMEM && err && err_cap > 0 && err[0] == '\0')
		set_err(err, err_cap, "out of memory");
out:
	return ret;
}

static int find_recipe_index(const struct rime_recipe *recipes,
			     size_t n_recipes, const char *name,
			     size_t *out_idx)
{
	int ret = -ENOENT;
	size_t i;

	for (i = 0; i < n_recipes; i++) {
		if (strcmp(recipes[i].package.name, name) == 0) {
			*out_idx = i;
			ret = 0;
			break;
		}
	}

	return ret;
}

static int add_recipe_edges(struct rime_dag *dag,
			    const struct rime_recipe *recipes,
			    size_t n_recipes, size_t idx,
			    const struct rime_str_list *list,
			    char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	size_t dep_idx = 0;

	for (i = 0; i < list->count; i++) {
		if (find_recipe_index(recipes, n_recipes,
				      list->items[i], &dep_idx) < 0) {
			set_err(err, err_cap,
				"unknown dependency '%s' referenced by '%s'",
				list->items[i],
				recipes[idx].package.name);
			ret = -ENOENT;
			goto out;
		}
		ret = rime_dag_add_edge(dag, recipes[idx].package.name,
					list->items[i]);
		if (ret < 0)
			goto out;
	}
out:
	return ret;
}

static int append_dep_hashes(const struct rime_str_list *list,
			     const char *kind,
			     const struct rime_recipe *recipes,
			     size_t n_recipes,
			     const struct rime_input_identity *ids,
			     struct rime_input_dep *deps_buf,
			     size_t *pos)
{
	int ret = 0;
	size_t i;
	size_t dep_idx = 0;

	for (i = 0; i < list->count; i++) {
		if (find_recipe_index(recipes, n_recipes,
				      list->items[i], &dep_idx) < 0) {
			ret = -ENOENT;
			goto out;
		}
		deps_buf[*pos].name = list->items[i];
		deps_buf[*pos].kind = kind;
		deps_buf[*pos].input_hash = ids[dep_idx].input_hash;
		(*pos)++;
	}
out:
	return ret;
}

int rime_hash_input_compute_dag(const struct rime_recipe *recipes,
				size_t n_recipes,
				const struct rime_paths *paths,
				const char *arch,
				const char *macos_sdk,
				struct rime_input_identity *out_ids,
				char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_dag dag;
	char **order = NULL;
	size_t order_count = 0;
	struct rime_input_dep *deps_buf = NULL;
	size_t i;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !arch || !macos_sdk || (n_recipes > 0 && (!recipes || !out_ids))) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	if (n_recipes == 0)
		goto out;

	rime_dag_init(&dag);

	for (i = 0; i < n_recipes; i++) {
		size_t existing = 0;

		if (recipes[i].package.kind != RIME_RECIPE_CLI) {
			set_err(err, err_cap,
				"recipe '%s' is not a cli recipe",
				recipes[i].package.name ?
				recipes[i].package.name : "");
			ret = -EINVAL;
			goto out_free;
		}
		ret = rime_recipe_validate(&recipes[i], err, err_cap);
		if (ret < 0)
			goto out_free;

		if (find_recipe_index(recipes, i,
				      recipes[i].package.name,
				      &existing) == 0) {
			set_err(err, err_cap,
				"duplicate recipe name '%s'",
				recipes[i].package.name);
			ret = -EEXIST;
			goto out_free;
		}

		ret = rime_dag_add_node(&dag, recipes[i].package.name);
		if (ret < 0)
			goto out_free;
	}

	for (i = 0; i < n_recipes; i++) {
		ret = add_recipe_edges(&dag, recipes, n_recipes, i,
				       &recipes[i].u.cli.deps.build,
				       err, err_cap);
		if (ret < 0)
			goto out_free;
		ret = add_recipe_edges(&dag, recipes, n_recipes, i,
				       &recipes[i].u.cli.deps.static_deps,
				       err, err_cap);
		if (ret < 0)
			goto out_free;
		ret = add_recipe_edges(&dag, recipes, n_recipes, i,
				       &recipes[i].u.cli.deps.dynamic,
				       err, err_cap);
		if (ret < 0)
			goto out_free;
	}

	ret = rime_dag_toposort(&dag, &order, &order_count, err, err_cap);
	if (ret < 0)
		goto out_free;

	for (i = 0; i < order_count; i++) {
		size_t idx = 0;
		size_t total_deps;
		size_t pos = 0;

		if (find_recipe_index(recipes, n_recipes, order[i], &idx) < 0) {
			ret = -ENOENT;
			goto out_free;
		}

		total_deps = recipes[idx].u.cli.deps.build.count +
			     recipes[idx].u.cli.deps.static_deps.count +
			     recipes[idx].u.cli.deps.dynamic.count;
		if (total_deps > 0) {
			deps_buf = calloc(total_deps, sizeof(*deps_buf));
			if (!deps_buf) {
				ret = -ENOMEM;
				goto out_free;
			}
			ret = append_dep_hashes(&recipes[idx].u.cli.deps.build,
						"build", recipes, n_recipes,
						out_ids, deps_buf, &pos);
			if (ret == 0)
				ret = append_dep_hashes(
					&recipes[idx].u.cli.deps.static_deps,
					"static", recipes, n_recipes,
					out_ids, deps_buf, &pos);
			if (ret == 0)
				ret = append_dep_hashes(
					&recipes[idx].u.cli.deps.dynamic,
					"dynamic", recipes, n_recipes,
					out_ids, deps_buf, &pos);
			if (ret < 0)
				goto out_free;
		}

		ret = rime_hash_input_compute(&recipes[idx], paths, arch,
					      macos_sdk, deps_buf, pos,
					      &out_ids[idx], err, err_cap);
		free(deps_buf);
		deps_buf = NULL;
		if (ret < 0)
			goto out_free;
	}

out_free:
	free(deps_buf);
	rime_dag_order_free(order, order_count);
	rime_dag_free(&dag);
out:
	return ret;
}
