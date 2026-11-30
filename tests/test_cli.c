#include "cli/cli.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/scope.h"
#include "db/db.h"
#include "yyjson/yyjson.h"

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

static int make_temp_root(char *buf, size_t cap)
{
	int ret = 0;
	int n;

	n = snprintf(buf, cap, "/tmp/rime-test-cli-XXXXXX");
	if (n < 0 || (size_t)n >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(buf);
out:
	return ret;
}

static int run_rime_proc(const char *const *argv,
			 const char *user_root, const char *global_root,
			 struct rime_proc_result *res)
{
	int ret = 0;
	struct rime_env_list env;
	struct rime_proc_opts opts;

	rime_env_list_init(&env);
	ret = rime_env_list_set(&env, "PATH", "/usr/bin:/bin");
	if (ret == 0 && user_root)
		ret = rime_env_list_set(&env, "RIME_USER_ROOT", user_root);
	if (ret == 0 && global_root)
		ret = rime_env_list_set(&env, "RIME_GLOBAL_ROOT", global_root);
	if (ret < 0)
		goto out;

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv;
	opts.envp = rime_env_list_envp(&env);
	opts.use_path = false;

	ret = rime_proc_run(&opts, res);
out:
	rime_env_list_free(&env);
	return ret;
}

static int test_empty_and_corrupt_db(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	struct rime_paths global_paths;
	struct rime_proc_result res = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root;

	snprintf(user_root, sizeof(user_root), "%s/empty_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/corrupt_global",
		 tmp_root);

	/* Empty missing DB: list --json succeeds with 0 packages/apps */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--json", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "scope")),
			     "user") == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "packages")) == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "apps")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Missing pkg in info returns exit_code 1 */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info", "nonexistent", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "not installed") != NULL);
		rime_proc_result_free(&res);
	}

	/* Corrupt global DB must fail closed for --scope=global list */
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(rime_fs_write_file_atomic(global_paths.db_path,
					"corrupt-sqlite", 14, 0644) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--scope=global", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "failed to open database") != NULL);
		rime_proc_result_free(&res);
	}
out:
	(void)unsetenv("RIME_GLOBAL_ROOT");
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	return ret;
}

static int test_list_and_info_from_db(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_db *user_db = NULL;
	struct rime_db *global_db = NULL;
	struct rime_proc_result res = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *val;

	struct rime_db_package bat = {
		.store_id = "bat-0.26.1-9f3a8c2d-arm64",
		.name = "bat",
		.upstream_version = "0.26.1",
		.revision = 1,
		.arch = "arm64",
		.macos_sdk = "26.0",
		.input_hash = "9f3a8c2d00000000000000000000000000000000000000000000000000000000",
		.store_path = "/tmp/store/bat-0.26.1-9f3a8c2d-arm64",
		.importer = "nixpkgs",
		.origin_ref = "NixOS/nixpkgs@nixos-26.05:pkgs/by-name/ba/bat/package.nix",
		.src_url = "https://github.com/sharkdp/bat/archive/v0.26.1.tar.gz",
		.src_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
		.installed_on_request = true,
		.exposed_bins_json = "[\"bin/bat\"]",
		.installed_at = 1700000001,
	};
	struct rime_db_dep bat_deps[3] = {
		{
			.dep_store_id = "libgit2-1.8.0-11111111-arm64",
			.dep_name = "libgit2",
			.dep_hash = "11111111",
			.dep_kind = "dynamic",
		},
		{
			.dep_store_id = "zlib-1.3.1-22222222-arm64",
			.dep_name = "zlib",
			.dep_hash = "22222222",
			.dep_kind = "static",
		},
		{
			.dep_store_id = "rust-1.85.0-33333333-arm64",
			.dep_name = "rust",
			.dep_hash = "33333333",
			.dep_kind = "build",
		},
	};
	const char *bat_sys[2] = {
		"/usr/lib/libSystem.B.dylib",
		"/System/Library/Frameworks/Security.framework/Versions/A/Security",
	};

	struct rime_db_app firefox = {
		.token = "firefox",
		.install_type = "app",
		.target_path = "/Applications/Firefox.app",
		.bundle_id = "org.mozilla.firefox",
		.upstream_version = "135.0.1",
		.recorded_bundle_short_version = "135.0.1",
		.recorded_bundle_version = "13525.1",
		.importer = "brew-cask",
		.origin_ref = "homebrew/cask:firefox",
		.src_url = "https://example.org/firefox.dmg",
		.src_sha256 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		.auto_updates = true,
		.installed_at = 1700000002,
	};
	struct rime_db_uninstall_rule ff_rules[1] = {
		{ .rule_kind = "zap", .value = "~/Library/Application Support/Firefox" },
	};

	snprintf(user_root, sizeof(user_root), "%s/pop_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/pop_global", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);

	CHECK(rime_db_open(&user_db, user_paths.db_path, false) == 0);
	CHECK(rime_db_insert_package(user_db, &bat, bat_deps, 3,
				     bat_sys, 2) == 0);
	rime_db_close(user_db);
	user_db = NULL;

	CHECK(rime_db_open(&global_db, global_paths.db_path, false) == 0);
	CHECK(rime_db_insert_app(global_db, &firefox, ff_rules, 1) == 0);
	rime_db_close(global_db);
	global_db = NULL;

	/* rime list (human) */
	{
		const char *const argv[] = { RIME_BIN_PATH, "list", NULL };
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strstr(res.stdout_buf, "bat-0.26.1-9f3a8c2d-arm64") != NULL);
		CHECK(strstr(res.stdout_buf, "firefox") == NULL);
		rime_proc_result_free(&res);
	}

	/* rime list --json copies package fields into its document */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--json", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "packages")) == 1);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "apps")) == 0);
		val = yyjson_arr_get_first(yyjson_obj_get(root, "packages"));
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "store_id")),
			     "bat-0.26.1-9f3a8c2d-arm64") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "name")),
			     "bat") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val,
							    "upstream_version")),
			     "0.26.1") == 0);
		CHECK(yyjson_get_int(yyjson_obj_get(val, "revision")) == 1);
		CHECK(yyjson_get_bool(yyjson_obj_get(val,
						     "installed_on_request")));
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* rime info bat --json */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info", "bat", "--json", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "bat info exit=%d sig=%d err='%s'\n",
				res.exit_code, res.term_signal,
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "kind")),
			     "cli") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "upstream_version")),
			     "0.26.1") == 0);
		val = yyjson_obj_get(root, "exposed_bins");
		CHECK(yyjson_is_arr(val) && yyjson_arr_size(val) == 1);
		CHECK(strcmp(yyjson_get_str(yyjson_arr_get_first(val)),
			     "bin/bat") == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "dynamic_store_deps")) == 1);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "static_deps")) == 1);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "build_deps")) == 1);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "system_deps")) == 2);
		val = yyjson_obj_get(root, "origin");
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "importer")),
			     "nixpkgs") == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* rime info by store_id (human) */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info",
			"bat-0.26.1-9f3a8c2d-arm64", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strstr(res.stdout_buf, "upstream_version: 0.26.1") != NULL);
		CHECK(strstr(res.stdout_buf, "/usr/lib/libSystem.B.dylib") != NULL);
		rime_proc_result_free(&res);
	}

	/* Global scope cask info --json */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info", "firefox",
			"--scope", "global", "--json", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "firefox info exit=%d sig=%d err='%s'\n",
				res.exit_code, res.term_signal,
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "kind")),
			     "cask") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "scope")),
			     "global") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "bundle_id")),
			     "org.mozilla.firefox") == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "uninstall_rules")) == 1);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Side-by-side second version of bat -> info bat --json returns array */
	{
		struct rime_db_package bat2 = bat;

		bat2.store_id = "bat-0.25.0-aaaaaaaa-arm64";
		bat2.upstream_version = "0.25.0";
		bat2.input_hash = "aaaaaaaa00000000000000000000000000000000000000000000000000000000";
		bat2.store_path = "/tmp/store/bat-0.25.0-aaaaaaaa-arm64";
		bat2.installed_on_request = false;
		bat2.installed_at = 1700000000;

		CHECK(rime_db_open(&user_db, user_paths.db_path, false) == 0);
		CHECK(rime_db_insert_package(user_db, &bat2, NULL, 0,
					     NULL, 0) == 0);
		rime_db_close(user_db);
		user_db = NULL;

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "info", "bat", "--json", NULL
			};
			CHECK(run_rime_proc(argv, user_root, global_root,
					    &res) == 0);
			CHECK(res.exit_code == 0);
			doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
			CHECK(doc != NULL);
			root = yyjson_doc_get_root(doc);
			CHECK(yyjson_is_arr(root));
			CHECK(yyjson_arr_size(root) == 2);
			yyjson_doc_free(doc);
			doc = NULL;
			rime_proc_result_free(&res);
		}
	}

	/* Global list --json includes firefox and excludes bat */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--scope=global", "--json", NULL
		};
		CHECK(run_rime_proc(argv, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "scope")),
			     "global") == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "packages")) == 0);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "apps")) == 1);
		val = yyjson_arr_get_first(yyjson_obj_get(root, "apps"));
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "token")),
			     "firefox") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "install_type")),
			     "app") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val,
							    "upstream_version")),
			     "135.0.1") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "target_path")),
			     "/Applications/Firefox.app") == 0);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(val, "bundle_id")),
			     "org.mozilla.firefox") == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* CLI help, version, and invalid arguments */
	{
		const char *const argv_ver[] = {
			RIME_BIN_PATH, "--version", NULL
		};
		const char *const argv_bad_scope[] = {
			RIME_BIN_PATH, "list", "--scope=bogus", NULL
		};
		const char *const argv_unknown[] = {
			RIME_BIN_PATH, "boguscmd", NULL
		};

		CHECK(run_rime_proc(argv_ver, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strstr(res.stdout_buf, "rime ") != NULL);
		rime_proc_result_free(&res);

		CHECK(run_rime_proc(argv_bad_scope, user_root, global_root,
				    &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "invalid scope") != NULL);
		rime_proc_result_free(&res);

		CHECK(run_rime_proc(argv_unknown, user_root, global_root,
				    &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "unknown command") != NULL);
		rime_proc_result_free(&res);
	}
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	rime_db_close(user_db);
	rime_db_close(global_db);
	return ret;
}

int main(void)
{
	int ret = 0;
	char tmp_root[PATH_MAX];

	if (make_temp_root(tmp_root, sizeof(tmp_root)) < 0) {
		fprintf(stderr, "failed to create temp root\n");
		ret = 1;
		goto out;
	}

	if (test_empty_and_corrupt_db(tmp_root) < 0 ||
	    test_list_and_info_from_db(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_cli: all checks passed\n");
out:
	return ret;
}
