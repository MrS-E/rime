#include "core/dag.h"
#include "core/fs.h"
#include "core/scope.h"
#include "recipe/recipe.h"
#include "store/hash_input.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL %s:%d: %s\n",			\
			__FILE__, __LINE__, #cond);			\
		ret = -1;						\
		goto out;						\
	}								\
} while (0)

static int index_of(char *const *order, size_t count, const char *name)
{
	int idx = -1;
	size_t i;

	for (i = 0; i < count; i++) {
		if (strcmp(order[i], name) == 0) {
			idx = (int)i;
			break;
		}
	}

	return idx;
}

static int test_dag_toposort_and_dedup(void)
{
	int ret = 0;
	struct rime_dag d1;
	struct rime_dag d2;
	char **o1 = NULL;
	char **o2 = NULL;
	size_t c1 = 0;
	size_t c2 = 0;
	char err[256];
	size_t i;

	rime_dag_init(&d1);
	rime_dag_init(&d2);

	/* Empty DAG */
	CHECK(rime_dag_toposort(&d1, &o1, &c1, err, sizeof(err)) == 0);
	CHECK(o1 == NULL && c1 == 0);

	/* Diamond + duplicate node & edge insertions */
	CHECK(rime_dag_add_node(&d1, "standalone") == 0);
	CHECK(rime_dag_add_node(&d1, "standalone") == 0);
	CHECK(rime_dag_add_edge(&d1, "app", "libb") == 0);
	CHECK(rime_dag_add_edge(&d1, "app", "libc") == 0);
	CHECK(rime_dag_add_edge(&d1, "app", "libb") == 0);
	CHECK(rime_dag_add_edge(&d1, "libb", "liba") == 0);
	CHECK(rime_dag_add_edge(&d1, "libc", "liba") == 0);
	CHECK(rime_dag_add_edge(&d1, "liba", "toolchain") == 0);

	/* Reverse insertion order produces identical canonical order */
	CHECK(rime_dag_add_edge(&d2, "liba", "toolchain") == 0);
	CHECK(rime_dag_add_edge(&d2, "libc", "liba") == 0);
	CHECK(rime_dag_add_edge(&d2, "libb", "liba") == 0);
	CHECK(rime_dag_add_edge(&d2, "app", "libc") == 0);
	CHECK(rime_dag_add_edge(&d2, "app", "libb") == 0);
	CHECK(rime_dag_add_node(&d2, "standalone") == 0);

	CHECK(rime_dag_toposort(&d1, &o1, &c1, err, sizeof(err)) == 0);
	CHECK(rime_dag_toposort(&d2, &o2, &c2, err, sizeof(err)) == 0);
	CHECK(c1 == 6 && c2 == 6);

	for (i = 0; i < c1; i++)
		CHECK(strcmp(o1[i], o2[i]) == 0);

	CHECK(index_of(o1, c1, "toolchain") < index_of(o1, c1, "liba"));
	CHECK(index_of(o1, c1, "liba") < index_of(o1, c1, "libb"));
	CHECK(index_of(o1, c1, "liba") < index_of(o1, c1, "libc"));
	CHECK(index_of(o1, c1, "libb") < index_of(o1, c1, "app"));
	CHECK(index_of(o1, c1, "libc") < index_of(o1, c1, "app"));
out:
	rime_dag_order_free(o1, c1);
	rime_dag_order_free(o2, c2);
	rime_dag_free(&d1);
	rime_dag_free(&d2);
	return ret;
}

static int test_dag_cycles(void)
{
	int ret = 0;
	struct rime_dag self_dag;
	struct rime_dag cyc_dag;
	char **order = NULL;
	size_t count = 0;
	char err[256];

	rime_dag_init(&self_dag);
	rime_dag_init(&cyc_dag);

	/* Self cycle */
	CHECK(rime_dag_add_edge(&self_dag, "alpha", "alpha") == 0);
	CHECK(rime_dag_toposort(&self_dag, &order, &count,
				err, sizeof(err)) == -ELOOP);
	CHECK(strstr(err, "alpha -> alpha") != NULL);

	/* 3-node cycle reachable from non-cyclic node */
	CHECK(rime_dag_add_edge(&cyc_dag, "app", "a") == 0);
	CHECK(rime_dag_add_edge(&cyc_dag, "a", "b") == 0);
	CHECK(rime_dag_add_edge(&cyc_dag, "b", "c") == 0);
	CHECK(rime_dag_add_edge(&cyc_dag, "c", "a") == 0);
	CHECK(rime_dag_toposort(&cyc_dag, &order, &count,
				err, sizeof(err)) == -ELOOP);
	CHECK(strstr(err, "a") != NULL &&
	      strstr(err, "b") != NULL &&
	      strstr(err, "c") != NULL);
out:
	rime_dag_order_free(order, count);
	rime_dag_free(&self_dag);
	rime_dag_free(&cyc_dag);
	return ret;
}

static int test_hash_stability_and_invalidation(void)
{
	int ret = 0;
	static const char TOML_A[] =
		"[package]\n"
		"name = \"bat\"\n"
		"kind = \"cli\"\n"
		"upstream_version = \"0.26.1\"\n"
		"revision = 1\n"
		"[source]\n"
		"url = \"https://example.org/bat.tar.gz\"\n"
		"sha256 = \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"\n"
		"[deps]\n"
		"build = [\"rust\"]\n"
		"static = [\"zlib\"]\n"
		"[build]\n"
		"preset = \"cargo\"\n"
		"flags = [\"--locked\"]\n"
		"[outputs]\n"
		"bins = [\"bin/bat\", \"bin/batcat\"]\n";

	/* Same semantic content, comments + reordered bins & uppercase hex */
	static const char TOML_B[] =
		"# comment\n"
		"[package]\n"
		"kind = \"cli\"\n"
		"name = \"bat\"\n"
		"upstream_version = \"0.26.1\"\n"
		"[source]\n"
		"sha256 = \"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"\n"
		"url = \"https://example.org/bat.tar.gz\"\n"
		"importer = \"nixpkgs\"\n"
		"[deps]\n"
		"static = [\"zlib\"]\n"
		"build = [\"rust\"]\n"
		"[build]\n"
		"flags = [\"--locked\"]\n"
		"preset = \"cargo\"\n"
		"[outputs]\n"
		"bins = [\"bin/batcat\", \"bin/bat\"]\n";

	struct rime_recipe ra;
	struct rime_recipe rb;
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_input_identity id_a;
	struct rime_input_identity id_b;
	struct rime_input_identity id_global;
	struct rime_input_identity id_sdk;
	struct rime_input_identity id_flag;
	struct rime_input_dep deps[2] = {
		{
			.name = "rust",
			.kind = "build",
			.input_hash = "1111111111111111111111111111111111111111111111111111111111111111",
		},
		{
			.name = "zlib",
			.kind = "static",
			.input_hash = "2222222222222222222222222222222222222222222222222222222222222222",
		},
	};
	struct rime_input_dep deps_reordered[2];
	char sdk_ver[64];
	char err[256];
	size_t i;

	memset(&ra, 0, sizeof(ra));
	memset(&rb, 0, sizeof(rb));
	deps_reordered[0] = deps[1];
	deps_reordered[1] = deps[0];

	CHECK(setenv("RIME_USER_ROOT", "/tmp/rime-hash-user", 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", "/tmp/rime-hash-global", 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);

	CHECK(rime_recipe_load_string(TOML_A, &ra, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(TOML_B, &rb, err, sizeof(err)) == 0);

	CHECK(rime_hash_input_compute(&ra, &user_paths, "arm64", "26.0",
				      deps, 2, &id_a, err, sizeof(err)) == 0);
	CHECK(rime_hash_input_compute(&rb, &user_paths, "arm64", "26.0",
				      deps_reordered, 2, &id_b,
				      err, sizeof(err)) == 0);

	CHECK(strlen(id_a.input_hash) == 64);
	CHECK(strlen(id_a.short_hash) == RIME_SHORT_HASH_LEN);
	for (i = 0; i < 64; i++)
		CHECK(isxdigit((unsigned char)id_a.input_hash[i]));

	CHECK(strncmp(id_a.store_id, "bat-0.26.1-", 11) == 0);
	CHECK(strcmp(id_a.store_id + 11 + RIME_SHORT_HASH_LEN, "-arm64") == 0);
	CHECK(strcmp(id_a.input_hash, id_b.input_hash) == 0);
	CHECK(strcmp(id_a.store_id, id_b.store_id) == 0);

	/* Scope prefix must alter hash */
	CHECK(rime_hash_input_compute(&ra, &global_paths, "arm64", "26.0",
				      deps, 2, &id_global,
				      err, sizeof(err)) == 0);
	CHECK(strcmp(id_a.input_hash, id_global.input_hash) != 0);

	/* SDK version must alter hash */
	CHECK(rime_hash_input_compute(&ra, &user_paths, "arm64", "26.1",
				      deps, 2, &id_sdk, err, sizeof(err)) == 0);
	CHECK(strcmp(id_a.input_hash, id_sdk.input_hash) != 0);

	/* Build flag change must alter hash */
	CHECK(rime_str_list_push(&ra.u.cli.build.flags, "--verbose") == 0);
	CHECK(rime_hash_input_compute(&ra, &user_paths, "arm64", "26.0",
				      deps, 2, &id_flag,
				      err, sizeof(err)) == 0);
	CHECK(strcmp(id_a.input_hash, id_flag.input_hash) != 0);

	/* Missing dep must fail */
	CHECK(rime_hash_input_compute(&ra, &user_paths, "arm64", "26.0",
				      deps, 1, &id_flag,
				      err, sizeof(err)) == -EINVAL);

	/* Host arch & SDK detection smoke check */
	CHECK(strcmp(rime_host_arch(), "arm64") == 0 ||
	      strcmp(rime_host_arch(), "x86_64") == 0);
	CHECK(rime_detect_macos_sdk(sdk_ver, sizeof(sdk_ver)) == 0);
	CHECK(sdk_ver[0] != '\0');
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	rime_recipe_free(&ra);
	rime_recipe_free(&rb);
	return ret;
}

static int test_transitive_dag_hashing(void)
{
	int ret = 0;
	static const char ZLIB_TOML[] =
		"[package]\nname=\"zlib\"\nkind=\"cli\"\nupstream_version=\"1.3.1\"\n"
		"[source]\nurl=\"https://example.org/zlib.tgz\"\n"
		"sha256=\"1111111111111111111111111111111111111111111111111111111111111111\"\n"
		"[build]\npreset=\"cmake\"\n";
	static const char LIBFOO_TOML[] =
		"[package]\nname=\"libfoo\"\nkind=\"cli\"\nupstream_version=\"2.0.0\"\n"
		"[source]\nurl=\"https://example.org/libfoo.tgz\"\n"
		"sha256=\"2222222222222222222222222222222222222222222222222222222222222222\"\n"
		"[deps]\nstatic=[\"zlib\"]\n"
		"[build]\npreset=\"cmake\"\n";
	static const char APP_TOML[] =
		"[package]\nname=\"hello\"\nkind=\"cli\"\nupstream_version=\"0.1.0\"\n"
		"[source]\nurl=\"https://example.org/hello.tgz\"\n"
		"sha256=\"3333333333333333333333333333333333333333333333333333333333333333\"\n"
		"[deps]\ndynamic=[\"libfoo\"]\n"
		"[build]\npreset=\"make\"\n"
		"[outputs]\nbins=[\"bin/hello\"]\n";
	static const char UNREL_TOML[] =
		"[package]\nname=\"ripgrep\"\nkind=\"cli\"\nupstream_version=\"14.0.0\"\n"
		"[source]\nurl=\"https://example.org/rg.tgz\"\n"
		"sha256=\"4444444444444444444444444444444444444444444444444444444444444444\"\n"
		"[build]\npreset=\"cargo\"\n"
		"[outputs]\nbins=[\"bin/rg\"]\n";

	struct rime_recipe recs[4];
	struct rime_input_identity ids_before[4];
	struct rime_input_identity ids_after[4];
	struct rime_paths paths;
	char err[256];
	int i;

	memset(recs, 0, sizeof(recs));
	CHECK(setenv("RIME_USER_ROOT", "/tmp/rime-dag-user", 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);

	/* Pass in reverse dependency order: app, libfoo, ripgrep, zlib */
	CHECK(rime_recipe_load_string(APP_TOML, &recs[0], err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(LIBFOO_TOML, &recs[1], err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(UNREL_TOML, &recs[2], err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(ZLIB_TOML, &recs[3], err, sizeof(err)) == 0);

	CHECK(rime_hash_input_compute_dag(recs, 4, &paths, "arm64", "26.0",
					  ids_before, err, sizeof(err)) == 0);

	/* Change leaf zlib build flag -> zlib, libfoo, hello change; ripgrep unchanged */
	CHECK(rime_str_list_push(&recs[3].u.cli.build.flags, "-DCMAKE_BUILD_TYPE=Release") == 0);
	CHECK(rime_hash_input_compute_dag(recs, 4, &paths, "arm64", "26.0",
					  ids_after, err, sizeof(err)) == 0);

	CHECK(strcmp(ids_before[3].input_hash, ids_after[3].input_hash) != 0);
	CHECK(strcmp(ids_before[1].input_hash, ids_after[1].input_hash) != 0);
	CHECK(strcmp(ids_before[0].input_hash, ids_after[0].input_hash) != 0);
	CHECK(strcmp(ids_before[0].store_id, ids_after[0].store_id) != 0);
	CHECK(strcmp(ids_before[2].input_hash, ids_after[2].input_hash) == 0);

	/* Cyclic recipe DAG must return -ELOOP */
	CHECK(rime_str_list_push(&recs[3].u.cli.deps.static_deps, "hello") == 0);
	CHECK(rime_hash_input_compute_dag(recs, 4, &paths, "arm64", "26.0",
					  ids_after, err, sizeof(err)) == -ELOOP);
out:
	(void)unsetenv("RIME_USER_ROOT");
	for (i = 0; i < 4; i++)
		rime_recipe_free(&recs[i]);
	return ret;
}

int main(void)
{
	int ret = 0;

	if (test_dag_toposort_and_dedup() < 0 ||
	    test_dag_cycles() < 0 ||
	    test_hash_stability_and_invalidation() < 0 ||
	    test_transitive_dag_hashing() < 0) {
		ret = 1;
	}

	if (ret == 0)
		printf("test_dag: all checks passed\n");
	return ret;
}
