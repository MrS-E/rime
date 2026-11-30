#include "cask/cask.h"
#include "cask/plist.h"
#include "core/fs.h"
#include "core/hash.h"
#include "core/proc.h"
#include "core/scope.h"
#include "db/db.h"
#include "recipe/recipe.h"
#include "yyjson/yyjson.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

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

	n = snprintf(buf, cap, "/tmp/rime-test-cask-XXXXXX");
	if (n < 0 || (size_t)n >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(buf);
out:
	return ret;
}

static int run_rime(const char *const *argv,
		    const char *user_root, const char *global_root,
		    const char *fake_home,
		    struct rime_proc_result *res)
{
	int ret = 0;
	struct rime_env_list env;
	struct rime_proc_opts opts;

	rime_env_list_init(&env);
	ret = rime_env_list_set(&env, "PATH", "/usr/bin:/bin:/usr/sbin:/sbin");
	if (ret == 0 && user_root)
		ret = rime_env_list_set(&env, "RIME_USER_ROOT", user_root);
	if (ret == 0 && global_root)
		ret = rime_env_list_set(&env, "RIME_GLOBAL_ROOT", global_root);
	if (ret == 0 && fake_home)
		ret = rime_env_list_set(&env, "HOME", fake_home);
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

static int write_info_plist(const char *app_dir, const char *bundle_id,
			    const char *short_ver, const char *bundle_ver)
{
	int ret = 0;
	char path[PATH_MAX];
	char xml[1024];
	int n;

	n = snprintf(path, sizeof(path), "%s/Contents/Info.plist", app_dir);
	if (n < 0 || (size_t)n >= sizeof(path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	n = snprintf(xml, sizeof(xml),
		     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		     "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		     "<plist version=\"1.0\">\n"
		     "<dict>\n"
		     "  <key>CFBundleIdentifier</key>\n"
		     "  <string>%s</string>\n"
		     "  <key>CFBundleShortVersionString</key>\n"
		     "  <string>%s</string>\n"
		     "  <key>CFBundleVersion</key>\n"
		     "  <string>%s</string>\n"
		     "</dict>\n"
		     "</plist>\n",
		     bundle_id, short_ver, bundle_ver);
	if (n < 0 || (size_t)n >= sizeof(xml)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_write_file_atomic(path, xml, (size_t)n, 0644);
out:
	return ret;
}

static int build_app_dir_fixture(const char *parent_dir, const char *app_name,
				 const char *bundle_id, const char *short_ver,
				 const char *bundle_ver, bool add_evil_symlink)
{
	int ret = 0;
	char app_dir[PATH_MAX];
	char macos_dir[PATH_MAX];
	char res_dir[PATH_MAX];
	char bin_main[PATH_MAX];
	char bin_cli[PATH_MAX];
	char link_ok[PATH_MAX];
	char link_evil[PATH_MAX];
	static const char script[] = "#!/bin/sh\necho ok\n";

	snprintf(app_dir, sizeof(app_dir), "%s/%s", parent_dir, app_name);
	snprintf(macos_dir, sizeof(macos_dir), "%s/Contents/MacOS", app_dir);
	snprintf(res_dir, sizeof(res_dir), "%s/Contents/Resources", app_dir);
	snprintf(bin_main, sizeof(bin_main), "%s/TestApp", macos_dir);
	snprintf(bin_cli, sizeof(bin_cli), "%s/testcli", macos_dir);
	snprintf(link_ok, sizeof(link_ok), "%s/selflink", res_dir);
	snprintf(link_evil, sizeof(link_evil), "%s/escape", res_dir);

	ret = rime_fs_mkdir_p(macos_dir, 0755);
	if (ret == 0)
		ret = rime_fs_mkdir_p(res_dir, 0755);
	if (ret == 0)
		ret = write_info_plist(app_dir, bundle_id, short_ver,
				       bundle_ver);
	if (ret == 0)
		ret = rime_fs_write_file_atomic(bin_main, script,
						sizeof(script) - 1, 0755);
	if (ret == 0)
		ret = rime_fs_write_file_atomic(bin_cli, script,
						sizeof(script) - 1, 0755);
	if (ret == 0)
		ret = rime_fs_symlink_atomic("../MacOS/TestApp", link_ok);
	if (ret == 0 && add_evil_symlink)
		ret = rime_fs_symlink_atomic("../../../../etc/passwd",
					     link_evil);

	return ret;
}

static int create_zip_from_dir(const char *src_dir, const char *zip_path,
			       char *out_sha256)
{
	int ret = 0;
	struct rime_proc_opts opts;
	struct rime_proc_result res = { 0 };
	const char *const argv[] = {
		"/usr/bin/ditto", "-c", "-k", src_dir, zip_path, NULL
	};

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv;
	ret = rime_proc_run(&opts, &res);
	if (ret == 0 && res.exit_code != 0)
		ret = -EIO;
	rime_proc_result_free(&res);
	if (ret == 0)
		ret = rime_sha256_file(zip_path, out_sha256);

	return ret;
}

static int write_app_recipe(const char *recipe_path, const char *token,
			    const char *version, const char *artifact,
			    const char *zip_path, const char *sha256,
			    bool with_bin_and_zap)
{
	int ret = 0;
	char toml[2048];
	int n;

	if (with_bin_and_zap) {
		n = snprintf(toml, sizeof(toml),
			     "[package]\n"
			     "name = \"%s\"\n"
			     "kind = \"cask\"\n"
			     "upstream_version = \"%s\"\n"
			     "revision = 1\n\n"
			     "[source]\n"
			     "url = \"file://%s\"\n"
			     "sha256 = \"%s\"\n\n"
			     "[cask]\n"
			     "install_type = \"app\"\n"
			     "artifact = \"%s\"\n"
			     "auto_updates = true\n"
			     "binaries = [\"Contents/MacOS/testcli\"]\n"
			     "zap = [\n"
			     "  \"~/Library/Application Support/TestApp\",\n"
			     "  \"~/Library/Caches/TestApp\"\n"
			     "]\n",
			     token, version, zip_path, sha256, artifact);
	} else {
		n = snprintf(toml, sizeof(toml),
			     "[package]\n"
			     "name = \"%s\"\n"
			     "kind = \"cask\"\n"
			     "upstream_version = \"%s\"\n"
			     "revision = 1\n\n"
			     "[source]\n"
			     "url = \"file://%s\"\n"
			     "sha256 = \"%s\"\n\n"
			     "[cask]\n"
			     "install_type = \"app\"\n"
			     "artifact = \"%s\"\n"
			     "auto_updates = true\n",
			     token, version, zip_path, sha256, artifact);
	}
	if (n < 0 || (size_t)n >= sizeof(toml)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_write_file_atomic(recipe_path, toml, (size_t)n, 0644);
out:
	return ret;
}

static int test_cask_lifecycle_quarantine_and_cross_scope(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char fake_home[PATH_MAX];
	char stage_src[PATH_MAX];
	char zip_v1[PATH_MAX];
	char zip_v15[PATH_MAX];
	char zip_v3[PATH_MAX];
	char rec_v1[PATH_MAX];
	char rec_v15[PATH_MAX];
	char rec_v3[PATH_MAX];
	char sha_v1[RIME_SHA256_HEX_LEN + 1];
	char sha_v15[RIME_SHA256_HEX_LEN + 1];
	char sha_v3[RIME_SHA256_HEX_LEN + 1];
	char user_app[PATH_MAX];
	char global_app[PATH_MAX];
	char user_bin[PATH_MAX];
	char zap_support[PATH_MAX];
	char zap_file[PATH_MAX];
	char zap_cache[PATH_MAX];
	char zap_cache_file[PATH_MAX];
	char keep_file[PATH_MAX];
	char global_wal[PATH_MAX];
	char global_shm[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_plist_info pinfo = { 0 };
	struct rime_proc_result res = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *apps_arr;
	yyjson_val *item;
	char qbuf[128];
	ssize_t qlen;
	bool exists = false;
	bool dir_chmod = false;
	bool db_chmod = false;
	struct stat st;

	snprintf(user_root, sizeof(user_root), "%s/user_root", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/global_root", tmp_root);
	snprintf(fake_home, sizeof(fake_home), "%s/fake_home", tmp_root);
	snprintf(stage_src, sizeof(stage_src), "%s/src_v1", tmp_root);
	snprintf(zip_v1, sizeof(zip_v1), "%s/testapp-1.0.0.zip", tmp_root);
	snprintf(zip_v15, sizeof(zip_v15), "%s/testapp-1.5.0.zip", tmp_root);
	snprintf(zip_v3, sizeof(zip_v3), "%s/testapp-3.0.0.zip", tmp_root);
	snprintf(rec_v1, sizeof(rec_v1), "%s/testapp-1.0.0.toml", tmp_root);
	snprintf(rec_v15, sizeof(rec_v15), "%s/testapp-1.5.0.toml", tmp_root);
	snprintf(rec_v3, sizeof(rec_v3), "%s/testapp-3.0.0.toml", tmp_root);

	CHECK(rime_fs_mkdir_p(fake_home, 0755) == 0);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(setenv("HOME", fake_home, 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);

	/* Build v1.0.0, v1.5.0, v3.0.0 zip fixtures */
	CHECK(build_app_dir_fixture(stage_src, "TestApp.app",
				    "com.example.TestApp", "1.0.0", "100",
				    false) == 0);
	CHECK(create_zip_from_dir(stage_src, zip_v1, sha_v1) == 0);
	CHECK(write_app_recipe(rec_v1, "testapp", "1.0.0", "TestApp.app",
			       zip_v1, sha_v1, true) == 0);

	snprintf(stage_src, sizeof(stage_src), "%s/src_v15", tmp_root);
	CHECK(build_app_dir_fixture(stage_src, "TestApp.app",
				    "com.example.TestApp", "1.5.0", "150",
				    false) == 0);
	CHECK(create_zip_from_dir(stage_src, zip_v15, sha_v15) == 0);
	CHECK(write_app_recipe(rec_v15, "testapp", "1.5.0", "TestApp.app",
			       zip_v15, sha_v15, true) == 0);

	snprintf(stage_src, sizeof(stage_src), "%s/src_v3", tmp_root);
	CHECK(build_app_dir_fixture(stage_src, "TestApp.app",
				    "com.example.TestApp", "3.0.0", "300",
				    false) == 0);
	CHECK(create_zip_from_dir(stage_src, zip_v3, sha_v3) == 0);
	CHECK(write_app_recipe(rec_v3, "testapp", "3.0.0", "TestApp.app",
			       zip_v3, sha_v3, true) == 0);

	snprintf(user_app, sizeof(user_app), "%s/TestApp.app",
		 user_paths.apps_dir);
	snprintf(global_app, sizeof(global_app), "%s/TestApp.app",
		 global_paths.apps_dir);
	snprintf(user_bin, sizeof(user_bin), "%s/testcli", user_paths.bin_dir);

	/* 1. Install in user scope -> quarantine xattr set, plist & binary symlink valid */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(user_app, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_bin, &exists) == 0 && exists);
	qlen = getxattr(user_app, "com.apple.quarantine", qbuf, sizeof(qbuf) - 1,
			0, XATTR_NOFOLLOW);
	CHECK(qlen > 0);
	CHECK(rime_plist_read_app(user_app, &pinfo, NULL, 0) == 0);
	CHECK(strcmp(pinfo.bundle_id, "com.example.TestApp") == 0);
	CHECK(strcmp(pinfo.short_version, "1.0.0") == 0);
	CHECK(strcmp(pinfo.bundle_version, "100") == 0);
	rime_plist_info_free(&pinfo);

	/* Verify reports 1 app checked, 0 drifted, 0 failures */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "apps_checked")) == 1);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "apps_drifted")) == 0);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "failures")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* 2. Reinstall with --force --no-quarantine strips quarantine xattr */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1,
			"--force", "--no-quarantine", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	qlen = getxattr(user_app, "com.apple.quarantine", qbuf, sizeof(qbuf) - 1,
			0, XATTR_NOFOLLOW);
	CHECK(qlen < 0 && errno == ENOATTR);

	/* 3. Symmetric Bundle ID blocking: user -> global blocked unless --force */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1,
			"--scope=global", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "com.example.TestApp") != NULL);
		CHECK(strstr(res.stderr_buf, "user scope") != NULL);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(global_app, &exists) == 0 && !exists);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1,
			"--scope=global", "--force", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(global_app, &exists) == 0 && exists);

	/* Remove from user scope, then verify global -> user blocked unless --force */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "testapp", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "com.example.TestApp") != NULL);
		CHECK(strstr(res.stderr_buf, "global scope") != NULL);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);

	/* 4. Unwritable WAL opposite DB (no -wal/-shm) must fail closed even with --force */
	if (geteuid() != 0) {
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1, "--force", NULL
		};
		snprintf(global_wal, sizeof(global_wal), "%s-wal",
			 global_paths.db_path);
		snprintf(global_shm, sizeof(global_shm), "%s-shm",
			 global_paths.db_path);
		(void)unlink(global_wal);
		(void)unlink(global_shm);
		CHECK(lstat(global_wal, &st) < 0 && errno == ENOENT);
		CHECK(lstat(global_shm, &st) < 0 && errno == ENOENT);
		CHECK(chmod(global_paths.db_path, 0444) == 0);
		db_chmod = true;
		CHECK(chmod(global_paths.var_dir, 0555) == 0);
		dir_chmod = true;

		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "WAL") != NULL);
		rime_proc_result_free(&res);
		CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);

		CHECK(chmod(global_paths.var_dir, 0755) == 0);
		dir_chmod = false;
		CHECK(chmod(global_paths.db_path, 0644) == 0);
		db_chmod = false;
	}

	/* Remove global copy and install user copy cleanly for drift + zap tests */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "testapp",
			"--scope=global", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "remove global err: %s\n",
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v1, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* 5. Sparkle self-update drift simulation (1.0.0 -> 2.0.0 on disk) */
	CHECK(write_info_plist(user_app, "com.example.TestApp",
			       "2.0.0", "200") == 0);

	/* outdated without recipes flags self_updated */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "outdated", "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		apps_arr = yyjson_obj_get(root, "apps");
		CHECK(yyjson_arr_size(apps_arr) == 1);
		item = yyjson_arr_get_first(apps_arr);
		CHECK(yyjson_get_bool(yyjson_obj_get(item, "self_updated")));
		CHECK(strcmp(yyjson_get_str(
				     yyjson_obj_get(item,
						    "live_bundle_short_version")),
			     "2.0.0") == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* outdated with 1.5.0 recipe blocks downgrade */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "outdated", rec_v15, "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		item = yyjson_arr_get_first(yyjson_obj_get(root, "apps"));
		CHECK(yyjson_get_bool(yyjson_obj_get(item, "self_updated")));
		CHECK(yyjson_get_bool(yyjson_obj_get(item, "downgrade_blocked")));
		CHECK(!yyjson_get_bool(yyjson_obj_get(item, "outdated")));
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* install 1.5.0 refuses to downgrade Sparkle-updated 2.0.0 app */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v15, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "refusing downgrade") != NULL);
		rime_proc_result_free(&res);
	}
	CHECK(rime_plist_read_app(user_app, &pinfo, NULL, 0) == 0);
	CHECK(strcmp(pinfo.short_version, "2.0.0") == 0);
	rime_plist_info_free(&pinfo);

	/* verify reports drift without failure when bundle_id matches */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "apps_drifted")) == 1);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "failures")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* outdated with 3.0.0 recipe marks outdated = true and allows upgrade */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "outdated", rec_v3, "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		item = yyjson_arr_get_first(yyjson_obj_get(root, "apps"));
		CHECK(yyjson_get_bool(yyjson_obj_get(item, "outdated")));
		CHECK(!yyjson_get_bool(
			      yyjson_obj_get(item, "downgrade_blocked")));
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v3, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Tampered bundle_id fails verify */
	CHECK(write_info_plist(user_app, "com.evil.Tampered",
			       "3.0.0", "300") == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "failures")) == 1);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* 6. remove vs remove --zap inside isolated HOME */
	snprintf(zap_support, sizeof(zap_support),
		 "%s/Library/Application Support/TestApp", fake_home);
	snprintf(zap_file, sizeof(zap_file), "%s/prefs.dat", zap_support);
	snprintf(zap_cache, sizeof(zap_cache),
		 "%s/Library/Caches/TestApp", fake_home);
	snprintf(zap_cache_file, sizeof(zap_cache_file),
		 "%s/cache.bin", zap_cache);
	snprintf(keep_file, sizeof(keep_file),
		 "%s/Library/Application Support/KeepMe/data.txt", fake_home);
	CHECK(rime_fs_write_file_atomic(zap_file, "prefs", 5, 0644) == 0);
	CHECK(rime_fs_write_file_atomic(zap_cache_file, "cache", 5, 0644) == 0);
	CHECK(rime_fs_write_file_atomic(keep_file, "keep", 4, 0644) == 0);

	/* Plain remove preserves zap paths */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "testapp", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);
	CHECK(rime_fs_exists(user_bin, &exists) == 0 && !exists);
	CHECK(rime_fs_exists(zap_file, &exists) == 0 && exists);
	CHECK(rime_fs_exists(zap_cache_file, &exists) == 0 && exists);

	/* Reinstall and remove --zap deletes declared zap paths, keeps unrelated */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_v3, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "testapp", "--zap", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);
	CHECK(rime_fs_exists(zap_support, &exists) == 0 && !exists);
	CHECK(rime_fs_exists(zap_cache, &exists) == 0 && !exists);
	CHECK(rime_fs_exists(keep_file, &exists) == 0 && exists);

out:
	if (dir_chmod)
		(void)chmod(global_paths.var_dir, 0755);
	if (db_chmod)
		(void)chmod(global_paths.db_path, 0644);
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	(void)unsetenv("HOME");
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	rime_plist_info_free(&pinfo);
	return ret;
}

static int test_pkg_rejection_and_security_guards(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char fake_home[PATH_MAX];
	char pkg_recipe[PATH_MAX];
	char evil_src[PATH_MAX];
	char evil_zip[PATH_MAX];
	char evil_rec[PATH_MAX];
	char evil_sha[RIME_SHA256_HEX_LEN + 1];
	char dmg_src[PATH_MAX];
	char dmg_file[PATH_MAX];
	char dmg_rec[PATH_MAX];
	char dmg_sha[RIME_SHA256_HEX_LEN + 1];
	char dmg_app_dest[PATH_MAX];
	char work_dir[PATH_MAX];
	char evil_app_dest[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_proc_result res = { 0 };
	char err[256];
	char resolved[PATH_MAX];
	bool exists = false;
	static const char pkg_toml[] =
		"[package]\n"
		"name = \"samplepkg\"\n"
		"kind = \"cask\"\n"
		"upstream_version = \"1.0.0\"\n"
		"revision = 1\n\n"
		"[source]\n"
		"url = \"file:///nonexistent-sample.pkg\"\n"
		"sha256 = \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"\n\n"
		"[cask]\n"
		"install_type = \"pkg\"\n"
		"artifact = \"Sample.pkg\"\n"
		"pkgutil_ids = [\"com.example.samplepkg\"]\n";

	snprintf(user_root, sizeof(user_root), "%s/sec_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/sec_global", tmp_root);
	snprintf(fake_home, sizeof(fake_home), "%s/sec_home", tmp_root);
	snprintf(pkg_recipe, sizeof(pkg_recipe), "%s/samplepkg.toml", tmp_root);
	snprintf(evil_src, sizeof(evil_src), "%s/evil_src", tmp_root);
	snprintf(evil_zip, sizeof(evil_zip), "%s/evil.zip", tmp_root);
	snprintf(evil_rec, sizeof(evil_rec), "%s/evil.toml", tmp_root);
	snprintf(dmg_src, sizeof(dmg_src), "%s/dmg_src", tmp_root);
	snprintf(dmg_file, sizeof(dmg_file), "%s/DmgApp.dmg", tmp_root);
	snprintf(dmg_rec, sizeof(dmg_rec), "%s/dmgapp.toml", tmp_root);

	CHECK(rime_fs_mkdir_p(fake_home, 0755) == 0);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(setenv("HOME", fake_home, 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);

	/* 1. .pkg rejected immediately in user scope */
	CHECK(rime_fs_write_file_atomic(pkg_recipe, pkg_toml,
					sizeof(pkg_toml) - 1, 0644) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", pkg_recipe, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "global-only") != NULL);
		rime_proc_result_free(&res);
	}

	/* .pkg in global scope without root fails fast without running sudo */
	if (geteuid() != 0) {
		const char *const argv[] = {
			RIME_BIN_PATH, "install", pkg_recipe,
			"--scope=global", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "requires root privileges") != NULL);
		rime_proc_result_free(&res);
	}

	/* 2. Extracted escaping symlink inside .app zip is rejected */
	CHECK(build_app_dir_fixture(evil_src, "EvilApp.app",
				    "com.example.EvilApp", "1.0.0", "1",
				    true) == 0);
	CHECK(create_zip_from_dir(evil_src, evil_zip, evil_sha) == 0);
	CHECK(write_app_recipe(evil_rec, "evilapp", "1.0.0", "EvilApp.app",
			       evil_zip, evil_sha, false) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", evil_rec, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "escapes package root") != NULL);
		rime_proc_result_free(&res);
	}
	snprintf(evil_app_dest, sizeof(evil_app_dest), "%s/EvilApp.app",
		 user_paths.apps_dir);
	CHECK(rime_fs_exists(evil_app_dest, &exists) == 0 && !exists);

	/* 3. Dangerous zap paths rejected */
	CHECK(rime_cask_validate_zap_path(&user_paths, "~/Library",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths, "~/Library/Preferences",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths, "~/../outside",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths, "/etc/passwd",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths, "~/Library/Caches/*",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths,
					  "/Library/Application Support/Foo",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&user_paths,
					  "~/Library/Application Support/ValidApp",
					  resolved, sizeof(resolved),
					  err, sizeof(err)) == 0);

	/* Symlinked ancestor under fake HOME escaping outside must be blocked */
	{
		char outside_dir[PATH_MAX];
		char outside_file[PATH_MAX];
		char sym_parent[PATH_MAX];
		bool outside_exists = false;

		snprintf(outside_dir, sizeof(outside_dir), "%s/outside",
			 tmp_root);
		snprintf(outside_file, sizeof(outside_file), "%s/keep.txt",
			 outside_dir);
		snprintf(sym_parent, sizeof(sym_parent),
			 "%s/Library/Application Support/SymlinkOut",
			 fake_home);
		CHECK(rime_fs_write_file_atomic(outside_file, "safe", 4,
						0644) == 0);
		CHECK(rime_fs_symlink_atomic(outside_dir, sym_parent) == 0);
		CHECK(rime_cask_validate_zap_path(
			      &user_paths,
			      "~/Library/Application Support/SymlinkOut/keep.txt",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_fs_exists(outside_file, &outside_exists) == 0 &&
		      outside_exists);
	}

	/* 4. Real .dmg mount/install/unmount & clean work_dir */
	CHECK(build_app_dir_fixture(dmg_src, "DmgApp.app",
				    "com.example.DmgApp", "1.2.3", "123",
				    false) == 0);
	{
		struct rime_proc_opts dopts;
		const char *const dargv[] = {
			"/usr/bin/hdiutil", "create", "-volname", "DmgTest",
			"-srcfolder", dmg_src, "-ov", "-format", "UDZO",
			dmg_file, NULL
		};

		memset(&dopts, 0, sizeof(dopts));
		dopts.argv = dargv;
		CHECK(rime_proc_run(&dopts, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(rime_sha256_file(dmg_file, dmg_sha) == 0);
	CHECK(write_app_recipe(dmg_rec, "dmgapp", "1.2.3", "DmgApp.app",
			       dmg_file, dmg_sha, false) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", dmg_rec, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	snprintf(dmg_app_dest, sizeof(dmg_app_dest), "%s/DmgApp.app",
		 user_paths.apps_dir);
	CHECK(rime_fs_exists(dmg_app_dest, &exists) == 0 && exists);
	snprintf(work_dir, sizeof(work_dir), "%s/work", user_paths.cache_dir);
	/* Ensure staging work dir was cleaned up (no leftover dmg mounts) */
	{
		DIR *wdir = opendir(work_dir);
		size_t leftover = 0;

		if (wdir) {
			struct dirent *ent;

			while ((ent = readdir(wdir)) != NULL) {
				if (strcmp(ent->d_name, ".") != 0 &&
				    strcmp(ent->d_name, "..") != 0)
					leftover++;
			}
			closedir(wdir);
		}
		CHECK(leftover == 0);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	(void)unsetenv("HOME");
	rime_proc_result_free(&res);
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

	if (test_cask_lifecycle_quarantine_and_cross_scope(tmp_root) < 0 ||
	    test_pkg_rejection_and_security_guards(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_cask: all checks passed\n");
out:
	return ret;
}
