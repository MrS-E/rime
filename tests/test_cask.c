#include "cask/cask.h"
#include "cask/plist.h"
#include "core/fs.h"
#include "core/hash.h"
#include "core/proc.h"
#include "core/scope.h"
#include "db/db.h"
#include "recipe/recipe.h"
#include "yyjson/yyjson.h"

#include <ctype.h>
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

	/* 4. Unwritable global var/ with absent sidefiles must remain readable read-only */
	if (geteuid() != 0) {
		char other_src[PATH_MAX];
		char other_zip[PATH_MAX];
		char other_rec[PATH_MAX];
		char other_sha[RIME_SHA256_HEX_LEN + 1];
		char other_app[PATH_MAX];

		snprintf(other_src, sizeof(other_src), "%s/other_src", tmp_root);
		snprintf(other_zip, sizeof(other_zip), "%s/other.zip", tmp_root);
		snprintf(other_rec, sizeof(other_rec), "%s/other.toml", tmp_root);
		snprintf(other_app, sizeof(other_app), "%s/OtherApp.app",
			 user_paths.apps_dir);
		CHECK(build_app_dir_fixture(other_src, "OtherApp.app",
					    "com.example.OtherApp", "1.0.0",
					    "10", false) == 0);
		CHECK(create_zip_from_dir(other_src, other_zip, other_sha) == 0);
		CHECK(write_app_recipe(other_rec, "otherapp", "1.0.0",
				       "OtherApp.app", other_zip, other_sha,
				       false) == 0);

		snprintf(global_wal, sizeof(global_wal), "%s-wal",
			 global_paths.db_path);
		snprintf(global_shm, sizeof(global_shm), "%s-shm",
			 global_paths.db_path);
		CHECK(lstat(global_wal, &st) < 0 && errno == ENOENT);
		CHECK(lstat(global_shm, &st) < 0 && errno == ENOENT);
		CHECK(chmod(global_paths.db_path, 0444) == 0);
		db_chmod = true;
		CHECK(chmod(global_paths.var_dir, 0555) == 0);
		dir_chmod = true;

		/* Non-conflicting user install succeeds without sudo */
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", other_rec, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(other_app, &exists) == 0 && exists);

		/* Conflicting user install still blocks against global DB */
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec_v1, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 1);
			CHECK(strstr(res.stderr_buf,
				     "com.example.TestApp") != NULL);
			CHECK(strstr(res.stderr_buf, "global scope") != NULL);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(user_app, &exists) == 0 && !exists);

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "remove", "otherapp", NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}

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

static int write_app_recipe_bins2(const char *recipe_path, const char *token,
				  const char *version, const char *artifact,
				  const char *archive_path, const char *sha256,
				  const char *bin1, const char *bin2)
{
	int ret = 0;
	char toml[2048];
	int n;

	if (bin2) {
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
			     "binaries = [\"%s\", \"%s\"]\n",
			     token, version, archive_path, sha256,
			     artifact, bin1, bin2);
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
			     "binaries = [\"%s\"]\n",
			     token, version, archive_path, sha256,
			     artifact, bin1);
	}

	if (n < 0 || (size_t)n >= sizeof(toml)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_write_file_atomic(recipe_path, toml, (size_t)n, 0644);
out:
	return ret;
}

static int test_cask_fixes_rollback_tar_pkgutil_and_global_zap(
	const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char fake_home[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_proc_result res = { 0 };
	struct rime_plist_info pinfo = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root_json;
	yyjson_val *apps_arr;
	yyjson_val *item;
	char err[256];
	char resolved[PATH_MAX];
	bool exists = false;

	snprintf(user_root, sizeof(user_root), "%s/fix_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/fix_global", tmp_root);
	snprintf(fake_home, sizeof(fake_home), "%s/fix_home", tmp_root);
	CHECK(rime_fs_mkdir_p(fake_home, 0755) == 0);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(setenv("HOME", fake_home, 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(rime_paths_ensure_dirs(&global_paths) == 0);

	/* 1. pkgutil plist parser and volume + install-location path resolver */
	{
		static const char pkg_plist[] =
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			"<plist version=\"1.0\"><dict>\n"
			"<key>install-location</key><string>Applications</string>\n"
			"<key>volume</key><string>/</string>\n"
			"</dict></plist>\n";
		char vol[PATH_MAX];
		char loc[PATH_MAX];
		char pkg_root[PATH_MAX];
		char pkg_apps[PATH_MAX];
		char pkg_lib[PATH_MAX];
		char pkg_outside[PATH_MAX];
		char pkg_sym[PATH_MAX];
		char real_pkg_root[PATH_MAX];
		char expected[PATH_MAX];

		CHECK(rime_plist_parse_pkgutil_info(pkg_plist,
						    sizeof(pkg_plist) - 1,
						    vol, sizeof(vol),
						    loc, sizeof(loc),
						    err, sizeof(err)) == 0);
		CHECK(strcmp(vol, "/") == 0);
		CHECK(strcmp(loc, "Applications") == 0);

		snprintf(pkg_root, sizeof(pkg_root), "%s/pkg_root", tmp_root);
		snprintf(pkg_apps, sizeof(pkg_apps), "%s/Applications",
			 pkg_root);
		snprintf(pkg_lib, sizeof(pkg_lib),
			 "%s/Library/Application Support/Vendor", pkg_root);
		snprintf(pkg_outside, sizeof(pkg_outside), "%s/pkg_outside",
			 tmp_root);
		snprintf(pkg_sym, sizeof(pkg_sym), "%s/EscapeLink", pkg_apps);
		CHECK(rime_fs_mkdir_p(pkg_apps, 0755) == 0);
		CHECK(rime_fs_mkdir_p(pkg_lib, 0755) == 0);
		CHECK(rime_fs_mkdir_p(pkg_outside, 0755) == 0);
		CHECK(rime_fs_symlink_atomic(pkg_outside, pkg_sym) == 0);
		CHECK(realpath(pkg_root, real_pkg_root) != NULL);

		/* volume + location + file joins under Applications, NOT /Library */
		CHECK(rime_cask_resolve_pkgutil_path(
			      vol, loc,
			      "Tailscale.app/Contents/MacOS/Tailscale",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == 0);
		snprintf(expected, sizeof(expected),
			 "%s/Applications/Tailscale.app/Contents/MacOS/Tailscale",
			 real_pkg_root);
		CHECK(strcmp(resolved, expected) == 0);

		/* Line starting with Library/ under location=Applications stays inside Applications */
		CHECK(rime_cask_resolve_pkgutil_path(
			      vol, loc, "Library/extra.dat",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == 0);
		snprintf(expected, sizeof(expected),
			 "%s/Applications/Library/extra.dat", real_pkg_root);
		CHECK(strcmp(resolved, expected) == 0);

		/* Empty / root location resolves into safe Library subtree */
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "/",
			      "Library/Application Support/Vendor/data.plist",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == 0);
		snprintf(expected, sizeof(expected),
			 "%s/Library/Application Support/Vendor/data.plist",
			 real_pkg_root);
		CHECK(strcmp(resolved, expected) == 0);

		/* Untrusted volume, location, traversal, and symlinked ancestor fail */
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/Volumes/Other", "Applications",
			      "Foo.app/Contents/Info.plist",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "etc", "sudoers",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "usr/local", "bin/tool",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Library/Frameworks", "Foo.framework/Foo",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "../../etc/passwd",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "/etc/passwd",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "EscapeLink/secret.txt",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "Foo.app/Contents/.\xC5\xBFsh",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "Foo.app/Contents/.\xE2\x84\xAAube",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications", "Foo.app/Contents/.local/r\xC4\xB1me",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
		CHECK(rime_cask_resolve_pkgutil_path(
			      "/", "Applications/\xE2\x84\xAAube", "safe-file",
			      pkg_root, resolved, sizeof(resolved),
			      err, sizeof(err)) == -EPERM);
	}

	/* 2. Global-scope zap/delete validation fails closed on system/other-user/aliases */
	{
		char sym_app[PATH_MAX];
		char sym_etc[PATH_MAX];
		char outside_dir[PATH_MAX];
		char lib_sup[PATH_MAX];

		snprintf(outside_dir, sizeof(outside_dir), "%s/g_outside",
			 tmp_root);
		snprintf(sym_app, sizeof(sym_app), "%s/SymlinkOut",
			 global_paths.apps_dir);
		snprintf(lib_sup, sizeof(lib_sup),
			 "%s/Library/Application Support", fake_home);
		snprintf(sym_etc, sizeof(sym_etc), "%s/SymEtc", lib_sup);
		CHECK(rime_fs_mkdir_p(outside_dir, 0755) == 0);
		CHECK(rime_fs_mkdir_p(lib_sup, 0755) == 0);
		CHECK(rime_fs_symlink_atomic(outside_dir, sym_app) == 0);
		CHECK(rime_fs_symlink_atomic("/etc", sym_etc) == 0);

		CHECK(rime_cask_validate_zap_path(&global_paths, "/private/etc",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/private/etc/sudoers",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths, "/etc/sudoers",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths, "/private/var",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/private/var/db/auth.db",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/private/tmp/evil",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths, "/usr/local",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/usr/local/bin/tool",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/usr/lib/libSystem.B.dylib",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/opt/homebrew",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/opt/homebrew/bin/brew",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/Library/Frameworks",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "/Library/Frameworks/Foo.framework",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "/Library/Preferences/com.apple.dock.plist",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  "/Users/otheruser",
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "/Users/otheruser/Library/Caches/Foo",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "~/Library/Application Support/SymEtc/sudoers",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) < 0);
		{
			char escape_global_app[PATH_MAX];

			snprintf(escape_global_app, sizeof(escape_global_app),
				 "%s/SymlinkOut/keep.txt",
				 global_paths.apps_dir);
			CHECK(rime_cask_validate_zap_path(
				      &global_paths, escape_global_app,
				      resolved, sizeof(resolved),
				      err, sizeof(err)) < 0);
		}
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "/Library/Application Support/ValidGlobalApp",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) == 0);
		CHECK(rime_cask_validate_zap_path(
			      &global_paths,
			      "~/Library/Application Support/ValidGlobalApp",
			      resolved, sizeof(resolved),
			      err, sizeof(err)) == 0);
	}

	/* 3. Artifact-rename upgrade must not overwrite unmanaged destination */
	{
		char src1[PATH_MAX];
		char src2[PATH_MAX];
		char zip1[PATH_MAX];
		char zip2[PATH_MAX];
		char rec1[PATH_MAX];
		char rec2[PATH_MAX];
		char sha1[RIME_SHA256_HEX_LEN + 1];
		char sha2[RIME_SHA256_HEX_LEN + 1];
		char old_app[PATH_MAX];
		char new_app[PATH_MAX];
		char unm_marker[PATH_MAX];

		snprintf(src1, sizeof(src1), "%s/ren_src1", tmp_root);
		snprintf(src2, sizeof(src2), "%s/ren_src2", tmp_root);
		snprintf(zip1, sizeof(zip1), "%s/ren1.zip", tmp_root);
		snprintf(zip2, sizeof(zip2), "%s/ren2.zip", tmp_root);
		snprintf(rec1, sizeof(rec1), "%s/ren1.toml", tmp_root);
		snprintf(rec2, sizeof(rec2), "%s/ren2.toml", tmp_root);
		snprintf(old_app, sizeof(old_app), "%s/OldName.app",
			 user_paths.apps_dir);
		snprintf(new_app, sizeof(new_app), "%s/NewName.app",
			 user_paths.apps_dir);
		snprintf(unm_marker, sizeof(unm_marker), "%s/marker.txt",
			 new_app);

		CHECK(build_app_dir_fixture(src1, "OldName.app",
					    "com.example.RenameApp", "1.0.0",
					    "10", false) == 0);
		CHECK(create_zip_from_dir(src1, zip1, sha1) == 0);
		CHECK(write_app_recipe(rec1, "renameapp", "1.0.0", "OldName.app",
				       zip1, sha1, false) == 0);

		CHECK(build_app_dir_fixture(src2, "NewName.app",
					    "com.example.RenameApp", "2.0.0",
					    "20", false) == 0);
		CHECK(create_zip_from_dir(src2, zip2, sha2) == 0);
		CHECK(write_app_recipe(rec2, "renameapp", "2.0.0", "NewName.app",
				       zip2, sha2, false) == 0);

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec1, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_write_file_atomic(unm_marker, "keep", 4,
						0644) == 0);

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec2, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 1);
			CHECK(strstr(res.stderr_buf, "already exists") != NULL);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(unm_marker, &exists) == 0 && exists);
		CHECK(rime_fs_exists(old_app, &exists) == 0 && exists);

		CHECK(rime_fs_rm_rf(new_app) == 0);
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec2, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(new_app, &exists) == 0 && exists);
		CHECK(rime_fs_exists(old_app, &exists) == 0 && !exists);
	}

	/* 4. Mid-install rollback restores old bundle, bin symlink, and DB row */
	{
		char src1[PATH_MAX];
		char src2[PATH_MAX];
		char zip1[PATH_MAX];
		char zip2[PATH_MAX];
		char rec1[PATH_MAX];
		char rec2[PATH_MAX];
		char sha1[RIME_SHA256_HEX_LEN + 1];
		char sha2[RIME_SHA256_HEX_LEN + 1];
		char app_dest[PATH_MAX];
		char bin1_path[PATH_MAX];
		char bin2_path[PATH_MAX];
		char link_target[PATH_MAX];
		ssize_t rlen;
		DIR *dir;
		struct dirent *ent;

		snprintf(src1, sizeof(src1), "%s/rb_src1", tmp_root);
		snprintf(src2, sizeof(src2), "%s/rb_src2", tmp_root);
		snprintf(zip1, sizeof(zip1), "%s/rb1.zip", tmp_root);
		snprintf(zip2, sizeof(zip2), "%s/rb2.zip", tmp_root);
		snprintf(rec1, sizeof(rec1), "%s/rb1.toml", tmp_root);
		snprintf(rec2, sizeof(rec2), "%s/rb2.toml", tmp_root);
		snprintf(app_dest, sizeof(app_dest), "%s/RbApp.app",
			 user_paths.apps_dir);
		snprintf(bin1_path, sizeof(bin1_path), "%s/testcli",
			 user_paths.bin_dir);
		snprintf(bin2_path, sizeof(bin2_path), "%s/othercli",
			 user_paths.bin_dir);

		CHECK(build_app_dir_fixture(src1, "RbApp.app",
					    "com.example.RbApp", "1.0.0",
					    "10", false) == 0);
		CHECK(create_zip_from_dir(src1, zip1, sha1) == 0);
		CHECK(write_app_recipe_bins2(rec1, "rbapp", "1.0.0",
					     "RbApp.app", zip1, sha1,
					     "Contents/MacOS/testcli",
					     NULL) == 0);

		CHECK(build_app_dir_fixture(src2, "RbApp.app",
					    "com.example.RbApp", "2.0.0",
					    "20", false) == 0);
		{
			char other_bin[PATH_MAX];
			static const char sc[] = "#!/bin/sh\necho other\n";

			snprintf(other_bin, sizeof(other_bin),
				 "%s/RbApp.app/Contents/MacOS/othercli", src2);
			CHECK(rime_fs_write_file_atomic(other_bin, sc,
							sizeof(sc) - 1,
							0755) == 0);
		}
		CHECK(create_zip_from_dir(src2, zip2, sha2) == 0);
		CHECK(write_app_recipe_bins2(rec2, "rbapp", "2.0.0",
					     "RbApp.app", zip2, sha2,
					     "Contents/MacOS/testcli",
					     "Contents/MacOS/othercli") == 0);

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec1, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}

		/* Pre-existing foreign symlink in bin_dir triggers rollback during v2.0.0 upgrade */
		CHECK(rime_fs_symlink_atomic("/usr/bin/true", bin2_path) == 0);
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", rec2, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 1);
			CHECK(strstr(res.stderr_buf, "already exists") != NULL);
			rime_proc_result_free(&res);
		}

		/* Old bundle, testcli symlink, foreign othercli symlink, and DB row are intact */
		CHECK(rime_plist_read_app(app_dest, &pinfo, err,
					  sizeof(err)) == 0);
		CHECK(strcmp(pinfo.short_version, "1.0.0") == 0);
		rime_plist_info_free(&pinfo);

		rlen = readlink(bin1_path, link_target,
				sizeof(link_target) - 1);
		CHECK(rlen > 0);
		link_target[rlen] = '\0';
		CHECK(strstr(link_target, "/RbApp.app/Contents/MacOS/testcli") !=
		      NULL);

		rlen = readlink(bin2_path, link_target,
				sizeof(link_target) - 1);
		CHECK(rlen > 0);
		link_target[rlen] = '\0';
		CHECK(strcmp(link_target, "/usr/bin/true") == 0);

		{
			const char *const argv[] = {
				RIME_BIN_PATH, "outdated", "--json", NULL
			};
			bool found_rb = false;
			size_t idx;

			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
			CHECK(doc != NULL);
			root_json = yyjson_doc_get_root(doc);
			apps_arr = yyjson_obj_get(root_json, "apps");
			for (idx = 0; idx < yyjson_arr_size(apps_arr); idx++) {
				item = yyjson_arr_get(apps_arr, idx);
				if (strcmp(yyjson_get_str(
						   yyjson_obj_get(item,
								  "token")),
					   "rbapp") == 0) {
					CHECK(strcmp(yyjson_get_str(
							     yyjson_obj_get(
								     item,
								     "installed_upstream_version")),
						     "1.0.0") == 0);
					found_rb = true;
					break;
				}
			}
			CHECK(found_rb);
			yyjson_doc_free(doc);
			doc = NULL;
			rime_proc_result_free(&res);
		}

		/* No leftover .rime-tmp-* or .rime-bak-* files */
		dir = opendir(user_paths.apps_dir);
		CHECK(dir != NULL);
		while ((ent = readdir(dir)) != NULL)
			CHECK(strncmp(ent->d_name, ".rime-", 6) != 0);
		closedir(dir);
		dir = opendir(user_paths.bin_dir);
		CHECK(dir != NULL);
		while ((ent = readdir(dir)) != NULL)
			CHECK(strncmp(ent->d_name, ".rime-", 6) != 0);
		closedir(dir);
	}

	/* 5. Cask checksum mismatch and .tar.gz staging smoke test */
	{
		char tar_src[PATH_MAX];
		char tar_file[PATH_MAX];
		char tar_rec_bad[PATH_MAX];
		char tar_rec_ok[PATH_MAX];
		char tar_sha[RIME_SHA256_HEX_LEN + 1];
		char tar_app[PATH_MAX];
		struct rime_proc_opts topts;
		const char *const targv[] = {
			"/usr/bin/tar", "-czf", tar_file, "-C", tar_src,
			"TarApp.app", NULL
		};

		snprintf(tar_src, sizeof(tar_src), "%s/tar_src", tmp_root);
		snprintf(tar_file, sizeof(tar_file), "%s/TarApp.tar.gz",
			 tmp_root);
		snprintf(tar_rec_bad, sizeof(tar_rec_bad),
			 "%s/tarapp-bad.toml", tmp_root);
		snprintf(tar_rec_ok, sizeof(tar_rec_ok),
			 "%s/tarapp-ok.toml", tmp_root);
		snprintf(tar_app, sizeof(tar_app), "%s/TarApp.app",
			 user_paths.apps_dir);

		CHECK(build_app_dir_fixture(tar_src, "TarApp.app",
					    "com.example.TarApp", "1.4.0",
					    "140", false) == 0);
		memset(&topts, 0, sizeof(topts));
		topts.argv = targv;
		CHECK(rime_proc_run(&topts, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
		CHECK(rime_sha256_file(tar_file, tar_sha) == 0);

		CHECK(write_app_recipe(
			      tar_rec_bad, "tarapp", "1.4.0", "TarApp.app",
			      tar_file,
			      "0000000000000000000000000000000000000000000000000000000000000000",
			      false) == 0);
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", tar_rec_bad, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 1);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(tar_app, &exists) == 0 && !exists);

		CHECK(write_app_recipe(tar_rec_ok, "tarapp", "1.4.0",
				       "TarApp.app", tar_file, tar_sha,
				       false) == 0);
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "install", tar_rec_ok, NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}
		CHECK(rime_fs_exists(tar_app, &exists) == 0 && exists);
		{
			const char *const argv[] = {
				RIME_BIN_PATH, "verify", "--json", NULL
			};
			CHECK(run_rime(argv, user_root, global_root, fake_home,
				       &res) == 0);
			CHECK(res.exit_code == 0);
			rime_proc_result_free(&res);
		}
	}
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	(void)unsetenv("HOME");
	yyjson_doc_free(doc);
	rime_plist_info_free(&pinfo);
	rime_proc_result_free(&res);
	return ret;
}

static int write_app_recipe_rules(const char *recipe_path, const char *token,
				  const char *version, const char *artifact,
				  const char *archive_path, const char *sha256,
				  const char *del_path,
				  const char *zap_path1,
				  const char *zap_path2)
{
	int ret = 0;
	char toml[4096];
	int n;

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
		     "%s%s%s"
		     "%s%s%s%s%s",
		     token, version, archive_path, sha256, artifact,
		     del_path ? "delete = [\"" : "",
		     del_path ? del_path : "",
		     del_path ? "\"]\n" : "",
		     zap_path1 ? "zap = [\"" : "",
		     zap_path1 ? zap_path1 : "",
		     (zap_path1 && zap_path2) ? "\", \"" : "",
		     zap_path2 ? zap_path2 : "",
		     zap_path1 ? "\"]\n" : "");
	if (n < 0 || (size_t)n >= sizeof(toml)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_write_file_atomic(recipe_path, toml, (size_t)n, 0644);
out:
	return ret;
}

static int test_zap_symlink_leaf_and_home_guards(const char *tmp_root)
{
	static const char *const blocked_home_paths[] = {
		"~/Pictures",
		"~/Pictures/Precious",
		"~/Pictures/Precious/secret.txt",
		"~/Music",
		"~/Music/iTunes",
		"~/Movies",
		"~/Desktop",
		"~/Documents",
		"~/Downloads",
		"~/Public",
		"~/RandomDirectChild",
		"~/RandomDirectChild/nested",
		"~/.ssh",
		"~/.ssh/id_ed25519",
		"~/.gnupg",
		"~/.gnupg/private-keys-v1.d",
		"~/.aws",
		"~/.aws/credentials",
		"~/.kube/config",
		"~/.zshrc",
		"~/.gitconfig",
		"~/.Trash",
		"~/.config",
		"~/.cache",
		"~/.local",
		"~/.local/share",
		"~/.local/rime/var/rime.sqlite",
		"~/Library",
		"~/Library/Keychains",
		"~/Library/Keychains/login.keychain-db",
		"~/Library/Mobile Documents",
		"~/Library/Mobile Documents/com~apple~CloudDocs/doc.txt",
		"~/Library/Mail",
		"~/Library/Mail/V10",
		"~/Library/Safari",
		"~/Library/Application Support",
		"~/Library/Caches",
		"~/Library/Preferences",
		"~/Library/Preferences/com.apple.finder.plist",
		"~/Library/Preferences/ByHost",
		"~/Library/Application Support/AddressBook",
		"~/Library/Application Support/MobileSync",
		"~/Library/Cookies/Cookies.binarycookies",
		"~/Applications",
		NULL
	};
	static const char *const allowed_home_paths[] = {
		"~/Library/Application Support/ValidApp",
		"~/Library/Caches/com.example.ValidApp",
		"~/Library/Preferences/com.example.ValidApp.plist",
		"~/Library/Preferences/ByHost/com.example.ValidApp.1234.plist",
		"~/Library/Logs/ValidApp",
		"~/Library/Containers/com.example.ValidApp",
		"~/Library/Group Containers/group.com.example.ValidApp",
		"~/Library/Saved Application State/com.example.ValidApp.savedState",
		"~/Library/WebKit/com.example.ValidApp",
		"~/Library/HTTPStorages/com.example.ValidApp",
		"~/Library/Cookies/com.example.ValidApp.binarycookies",
		"~/.config/validapp",
		"~/.cache/validapp",
		"~/.local/share/validapp",
		NULL
	};
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char fake_home[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_proc_result res = { 0 };
	char resolved[PATH_MAX];
	char err[256];
	char precious_dir[PATH_MAX];
	char precious_file[PATH_MAX];
	char unrelated_dir[PATH_MAX];
	char unrelated_file[PATH_MAX];
	char global_precious_dir[PATH_MAX];
	char global_precious_file[PATH_MAX];
	char ssh_dir[PATH_MAX];
	char ssh_key[PATH_MAX];
	char keychain_dir[PATH_MAX];
	char keychain_file[PATH_MAX];
	char mobile_dir[PATH_MAX];
	char mobile_file[PATH_MAX];
	char lib_sup[PATH_MAX];
	char lib_cache[PATH_MAX];
	char lib_logs[PATH_MAX];
	char sym_zap_user[PATH_MAX];
	char sym_zap_trail[PATH_MAX];
	char sym_del_user[PATH_MAX];
	char sym_zap_global[PATH_MAX];
	char sym_del_global[PATH_MAX];
	char src_u1[PATH_MAX];
	char src_u2[PATH_MAX];
	char src_g[PATH_MAX];
	char src_bad[PATH_MAX];
	char zip_u1[PATH_MAX];
	char zip_u2[PATH_MAX];
	char zip_g[PATH_MAX];
	char zip_bad[PATH_MAX];
	char rec_u1[PATH_MAX];
	char rec_u2[PATH_MAX];
	char rec_g[PATH_MAX];
	char rec_bad[PATH_MAX];
	char sha_u1[RIME_SHA256_HEX_LEN + 1];
	char sha_u2[RIME_SHA256_HEX_LEN + 1];
	char sha_g[RIME_SHA256_HEX_LEN + 1];
	char sha_bad[RIME_SHA256_HEX_LEN + 1];
	char abs_home_pictures[PATH_MAX];
	char abs_home_ssh[PATH_MAX];
	char abs_home_keychain[PATH_MAX];
	char abs_home_valid[PATH_MAX];
	struct stat st;
	bool exists = false;
	size_t i;

	snprintf(user_root, sizeof(user_root), "%s/dl_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/dl_global", tmp_root);
	snprintf(fake_home, sizeof(fake_home), "%s/dl_home", tmp_root);
	CHECK(rime_fs_mkdir_p(fake_home, 0755) == 0);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(setenv("HOME", fake_home, 1) == 0);
	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(rime_paths_ensure_dirs(&user_paths) == 0);
	CHECK(rime_paths_ensure_dirs(&global_paths) == 0);

	/* 1. Own-home guard validation in both user and global scopes */
	for (i = 0; blocked_home_paths[i]; i++) {
		CHECK(rime_cask_validate_zap_path(&user_paths,
						  blocked_home_paths[i],
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  blocked_home_paths[i],
						  resolved, sizeof(resolved),
						  err, sizeof(err)) < 0);
	}
	for (i = 0; allowed_home_paths[i]; i++) {
		CHECK(rime_cask_validate_zap_path(&user_paths,
						  allowed_home_paths[i],
						  resolved, sizeof(resolved),
						  err, sizeof(err)) == 0);
		CHECK(rime_cask_validate_zap_path(&global_paths,
						  allowed_home_paths[i],
						  resolved, sizeof(resolved),
						  err, sizeof(err)) == 0);
	}

	snprintf(abs_home_pictures, sizeof(abs_home_pictures),
		 "%s/Pictures/Precious", fake_home);
	snprintf(abs_home_ssh, sizeof(abs_home_ssh), "%s/.ssh", fake_home);
	snprintf(abs_home_keychain, sizeof(abs_home_keychain),
		 "%s/Library/Keychains", fake_home);
	snprintf(abs_home_valid, sizeof(abs_home_valid),
		 "%s/Library/Application Support/ValidGlobalHome", fake_home);
	CHECK(rime_cask_validate_zap_path(&global_paths, abs_home_pictures,
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&global_paths, abs_home_ssh,
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&global_paths, abs_home_keychain,
					  resolved, sizeof(resolved),
					  err, sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&global_paths, abs_home_valid,
					  resolved, sizeof(resolved),
					  err, sizeof(err)) == 0);

	/* 2. Prepare targets that must survive symlink-leaf zap/delete & blocked zap */
	snprintf(precious_dir, sizeof(precious_dir), "%s/Pictures/Precious",
		 fake_home);
	snprintf(precious_file, sizeof(precious_file), "%s/secret.txt",
		 precious_dir);
	snprintf(unrelated_dir, sizeof(unrelated_dir),
		 "%s/Library/Application Support/UnrelatedApp", fake_home);
	snprintf(unrelated_file, sizeof(unrelated_file), "%s/keep.txt",
		 unrelated_dir);
	snprintf(global_precious_dir, sizeof(global_precious_dir),
		 "%s/global_precious", tmp_root);
	snprintf(global_precious_file, sizeof(global_precious_file),
		 "%s/precious.txt", global_precious_dir);
	snprintf(ssh_dir, sizeof(ssh_dir), "%s/.ssh", fake_home);
	snprintf(ssh_key, sizeof(ssh_key), "%s/id_ed25519", ssh_dir);
	snprintf(keychain_dir, sizeof(keychain_dir), "%s/Library/Keychains",
		 fake_home);
	snprintf(keychain_file, sizeof(keychain_file), "%s/login.keychain-db",
		 keychain_dir);
	snprintf(mobile_dir, sizeof(mobile_dir), "%s/Library/Mobile Documents",
		 fake_home);
	snprintf(mobile_file, sizeof(mobile_file), "%s/doc.txt", mobile_dir);

	CHECK(rime_fs_write_file_atomic(precious_file, "precious", 8,
					0644) == 0);
	CHECK(rime_fs_write_file_atomic(unrelated_file, "unrelated", 9,
					0644) == 0);
	CHECK(rime_fs_write_file_atomic(global_precious_file, "global-keep", 11,
					0644) == 0);
	CHECK(rime_fs_write_file_atomic(ssh_key, "private-key", 11,
					0600) == 0);
	CHECK(rime_fs_write_file_atomic(keychain_file, "keychain", 8,
					0600) == 0);
	CHECK(rime_fs_write_file_atomic(mobile_file, "icloud", 6,
					0644) == 0);

	snprintf(lib_sup, sizeof(lib_sup), "%s/Library/Application Support",
		 fake_home);
	snprintf(lib_cache, sizeof(lib_cache), "%s/Library/Caches", fake_home);
	snprintf(lib_logs, sizeof(lib_logs), "%s/Library/Logs", fake_home);
	CHECK(rime_fs_mkdir_p(lib_sup, 0755) == 0);
	CHECK(rime_fs_mkdir_p(lib_cache, 0755) == 0);
	CHECK(rime_fs_mkdir_p(lib_logs, 0755) == 0);

	snprintf(sym_zap_user, sizeof(sym_zap_user), "%s/RevAppUser", lib_sup);
	snprintf(sym_zap_trail, sizeof(sym_zap_trail), "%s/RevAppTrail",
		 lib_cache);
	snprintf(sym_del_user, sizeof(sym_del_user), "%s/RevAppDel", lib_logs);
	snprintf(sym_zap_global, sizeof(sym_zap_global), "%s/RevAppGlobal",
		 lib_sup);
	snprintf(sym_del_global, sizeof(sym_del_global), "%s/HelperSym",
		 global_paths.apps_dir);

	CHECK(rime_fs_symlink_atomic(precious_dir, sym_zap_user) == 0);
	CHECK(rime_fs_symlink_atomic(unrelated_dir, sym_zap_trail) == 0);
	CHECK(rime_fs_symlink_atomic(precious_dir, sym_del_user) == 0);
	CHECK(rime_fs_symlink_atomic(precious_dir, sym_zap_global) == 0);
	CHECK(rime_fs_symlink_atomic(global_precious_dir, sym_del_global) == 0);

	/* 3. User-scope remove --zap unlinks symlink leaves without deleting targets */
	snprintf(src_u1, sizeof(src_u1), "%s/dl_src_u1", tmp_root);
	snprintf(zip_u1, sizeof(zip_u1), "%s/dl_u1.zip", tmp_root);
	snprintf(rec_u1, sizeof(rec_u1), "%s/dl_u1.toml", tmp_root);
	CHECK(build_app_dir_fixture(src_u1, "SymZapUser.app",
				    "com.example.SymZapUser", "1.0.0", "1",
				    false) == 0);
	CHECK(create_zip_from_dir(src_u1, zip_u1, sha_u1) == 0);
	CHECK(write_app_recipe_rules(rec_u1, "symzapuser", "1.0.0",
				     "SymZapUser.app", zip_u1, sha_u1,
				     NULL,
				     "~/Library/Application Support/RevAppUser",
				     "~/Library/Caches/RevAppTrail/") == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_u1, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "--zap", "symzapuser", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(sym_zap_user, &st) < 0 && errno == ENOENT);
	CHECK(lstat(sym_zap_trail, &st) < 0 && errno == ENOENT);
	CHECK(rime_fs_exists(precious_file, &exists) == 0 && exists);
	CHECK(rime_fs_exists(unrelated_file, &exists) == 0 && exists);

	/* 4. User-scope plain remove (delete rule) unlinks symlink leaf safely */
	snprintf(src_u2, sizeof(src_u2), "%s/dl_src_u2", tmp_root);
	snprintf(zip_u2, sizeof(zip_u2), "%s/dl_u2.zip", tmp_root);
	snprintf(rec_u2, sizeof(rec_u2), "%s/dl_u2.toml", tmp_root);
	CHECK(build_app_dir_fixture(src_u2, "SymDelUser.app",
				    "com.example.SymDelUser", "1.0.0", "1",
				    false) == 0);
	CHECK(create_zip_from_dir(src_u2, zip_u2, sha_u2) == 0);
	CHECK(write_app_recipe_rules(rec_u2, "symdeluser", "1.0.0",
				     "SymDelUser.app", zip_u2, sha_u2,
				     "~/Library/Logs/RevAppDel",
				     NULL, NULL) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_u2, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "symdeluser", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(sym_del_user, &st) < 0 && errno == ENOENT);
	CHECK(rime_fs_exists(precious_file, &exists) == 0 && exists);

	/* 5. Global-scope remove --zap unlinks delete & zap symlink leaves safely */
	snprintf(src_g, sizeof(src_g), "%s/dl_src_g", tmp_root);
	snprintf(zip_g, sizeof(zip_g), "%s/dl_g.zip", tmp_root);
	snprintf(rec_g, sizeof(rec_g), "%s/dl_g.toml", tmp_root);
	CHECK(build_app_dir_fixture(src_g, "SymZapGlobal.app",
				    "com.example.SymZapGlobal", "1.0.0", "1",
				    false) == 0);
	CHECK(create_zip_from_dir(src_g, zip_g, sha_g) == 0);
	CHECK(write_app_recipe_rules(
		      rec_g, "symzapglobal", "1.0.0", "SymZapGlobal.app",
		      zip_g, sha_g, sym_del_global,
		      "~/Library/Application Support/RevAppGlobal",
		      NULL) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_g, "--scope=global", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "--zap", "symzapglobal",
			"--scope=global", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(sym_del_global, &st) < 0 && errno == ENOENT);
	CHECK(lstat(sym_zap_global, &st) < 0 && errno == ENOENT);
	CHECK(rime_fs_exists(global_precious_file, &exists) == 0 && exists);
	CHECK(rime_fs_exists(precious_file, &exists) == 0 && exists);

	/* 6. Install and remove --zap both fail closed on protected home paths */
	snprintf(src_bad, sizeof(src_bad), "%s/dl_src_bad", tmp_root);
	snprintf(zip_bad, sizeof(zip_bad), "%s/dl_bad.zip", tmp_root);
	snprintf(rec_bad, sizeof(rec_bad), "%s/dl_bad.toml", tmp_root);
	CHECK(build_app_dir_fixture(src_bad, "BadZap.app",
				    "com.example.BadZap", "1.0.0", "1",
				    false) == 0);
	CHECK(create_zip_from_dir(src_bad, zip_bad, sha_bad) == 0);
	CHECK(write_app_recipe_rules(rec_bad, "badzap", "1.0.0", "BadZap.app",
				     zip_bad, sha_bad,
				     "~/Library/Keychains",
				     "~/Pictures", "~/.ssh") == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_bad, NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		rime_proc_result_free(&res);
	}
	{
		struct rime_db *db = NULL;
		struct rime_db_app app = { 0 };
		struct rime_db_uninstall_rule bad_rules[3] = {
			{ .rule_kind = "delete",
			  .value = "~/Library/Keychains" },
			{ .rule_kind = "zap", .value = "~/Pictures" },
			{ .rule_kind = "zap", .value = "~/.ssh" },
		};
		char app_target[PATH_MAX];

		snprintf(app_target, sizeof(app_target), "%s/BadZap.app",
			 user_paths.apps_dir);
		app.token = "badzap";
		app.install_type = "app";
		app.target_path = app_target;
		app.bundle_id = "com.example.BadZap";
		app.upstream_version = "1.0.0";
		app.recorded_bundle_short_version = "1.0.0";
		app.recorded_bundle_version = "1";
		app.src_url = zip_bad;
		app.src_sha256 = sha_bad;
		CHECK(rime_db_open(&db, user_paths.db_path, false) == 0);
		CHECK(rime_db_begin(db) == 0);
		CHECK(rime_db_insert_app(db, &app, bad_rules, 3) == 0);
		CHECK(rime_db_commit(db) == 0);
		rime_db_close(db);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "--zap", "badzap", NULL
		};
		CHECK(run_rime(argv, user_root, global_root, fake_home,
			       &res) == 0);
		CHECK(res.exit_code == 1);
		rime_proc_result_free(&res);
	}
	CHECK(rime_fs_exists(precious_file, &exists) == 0 && exists);
	CHECK(rime_fs_exists(ssh_key, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keychain_file, &exists) == 0 && exists);
	CHECK(rime_fs_exists(mobile_file, &exists) == 0 && exists);
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	(void)unsetenv("HOME");
	rime_proc_result_free(&res);
	return ret;
}

static int make_file_in(const char *dir, const char *name)
{
	int ret = 0;
	char path[PATH_MAX];

	CHECK(rime_fs_mkdir_p(dir, 0755) == 0);
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	CHECK(rime_fs_write_file_atomic(path, "precious\n", 9, 0644) == 0);
out:
	return ret;
}

static int test_case_insensitive_guard_in_scope(const char *tmp_root,
						enum rime_scope scope,
						bool *fs_ci_out)
{
	static const char *const home_variants[] = {
		"~/.SSH",
		"~/.Ssh/id_ed25519",
		"~/.SSH/id_ed25519",
		"~/.GNUPG",
		"~/.AWS",
		"~/.ZSHRC",
		"~/.local/RIME",
		"~/.local/Rime/var/rime.sqlite",
		"~/.LOCAL",
		"~/.CONFIG",
		"~/PICTURES",
		"~/pictures/Precious",
		"~/MUSIC",
		"~/desktop",
		"~/library",
		"~/LIBRARY/Keychains",
		"~/library/Keychains",
		"~/Library/KEYCHAINS",
		"~/Library/keychains/login.keychain-db",
		"~/Library/Mobile documents",
		"~/Library/MAIL",
		"~/Library/Application Support/addressbook",
		"~/Library/Application Support/ADDRESSBOOK/ab",
		"~/Library/application support/AddressBook",
		"~/Library/Preferences/COM.APPLE.finder.plist",
		"~/Library/Preferences/com.APPLE.finder.plist",
		"~/Library/Preferences/Com.Apple.dock.plist",
		"~/Library/Preferences/BYHOST",
		"~/Library/Caches/com.APPLE.Safari",
		"~/Library/Caches/APPLE",
		"~/APPLICATIONS",
		NULL
	};
	int ret = 0;
	const char *tag = scope == RIME_SCOPE_USER ? "ciu" : "cig";
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char fake_home[PATH_MAX];
	struct rime_paths paths;
	struct rime_paths other;
	char resolved[PATH_MAX];
	char err[256];
	char dir[PATH_MAX];
	char p1[PATH_MAX];
	char p2[PATH_MAX];
	char keep_ssh[PATH_MAX];
	char keep_pic[PATH_MAX];
	char keep_ab[PATH_MAX];
	char keep_kc[PATH_MAX];
	char keep_db[PATH_MAX];
	char keep_kube[PATH_MAX];
	char upper_prefix[PATH_MAX];
	char upper_db[PATH_MAX];
	struct stat st;
	bool exists = false;
	bool fs_ci = false;
	size_t i;
	char *c;

	snprintf(user_root, sizeof(user_root), "%s/%s_user", tmp_root, tag);
	snprintf(global_root, sizeof(global_root), "%s/%s_global", tmp_root,
		 tag);
	snprintf(fake_home, sizeof(fake_home), "%s/%s_home", tmp_root, tag);
	CHECK(rime_fs_mkdir_p(fake_home, 0755) == 0);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(setenv("HOME", fake_home, 1) == 0);
	CHECK(rime_paths_init(&paths, scope) == 0);
	CHECK(rime_paths_init(&other, rime_scope_opposite(scope)) == 0);
	CHECK(rime_paths_ensure_dirs(&paths) == 0);
	CHECK(rime_paths_ensure_dirs(&other) == 0);

	/* protected targets that must survive */
	snprintf(dir, sizeof(dir), "%s/.ssh", fake_home);
	CHECK(make_file_in(dir, "id_ed25519") == 0);
	snprintf(keep_ssh, sizeof(keep_ssh), "%s/id_ed25519", dir);
	snprintf(dir, sizeof(dir), "%s/Pictures/Precious", fake_home);
	CHECK(make_file_in(dir, "secret.txt") == 0);
	snprintf(keep_pic, sizeof(keep_pic), "%s/secret.txt", dir);
	snprintf(dir, sizeof(dir),
		 "%s/Library/Application Support/AddressBook", fake_home);
	CHECK(make_file_in(dir, "ab.db") == 0);
	snprintf(keep_ab, sizeof(keep_ab), "%s/ab.db", dir);
	snprintf(dir, sizeof(dir), "%s/Library/Keychains", fake_home);
	CHECK(make_file_in(dir, "login.keychain-db") == 0);
	snprintf(keep_kc, sizeof(keep_kc), "%s/login.keychain-db", dir);
	snprintf(dir, sizeof(dir), "%s/.local/rime/var", fake_home);
	CHECK(make_file_in(dir, "rime.sqlite") == 0);
	snprintf(keep_db, sizeof(keep_db), "%s/rime.sqlite", dir);
	snprintf(dir, sizeof(dir), "%s/.kube", fake_home);
	CHECK(make_file_in(dir, "credentials") == 0);
	snprintf(keep_kube, sizeof(keep_kube), "%s/credentials", dir);

	/* does the host fs alias a differently-cased leaf onto .ssh? */
	snprintf(p1, sizeof(p1), "%s/.SSH", fake_home);
	fs_ci = lstat(p1, &st) == 0;
	*fs_ci_out = fs_ci;
	if (fs_ci) {
		snprintf(p2, sizeof(p2), "%s/.SSH/id_ed25519", fake_home);
		CHECK(lstat(p2, &st) == 0);
	}

	for (i = 0; home_variants[i]; i++) {
		if (rime_cask_validate_zap_path(&paths, home_variants[i],
						resolved, sizeof(resolved),
						err, sizeof(err)) >= 0) {
			fprintf(stderr, "case variant not refused (%s): %s\n",
				rime_scope_name(scope), home_variants[i]);
			ret = -1;
			goto out;
		}
	}

	/*
	 * Reject all non-ASCII path bytes rather than guessing APFS case-fold
	 * equivalences; this may exclude legitimate Unicode paths intentionally.
	 */
	{
		static const char *const unicode_paths[] = {
			"~/.\xC5\xBFsh",
			"~/.\xE2\x84\xAAube",
			"~/.local/r\xC4\xB1me",
			NULL
		};

		for (i = 0; unicode_paths[i]; i++) {
			int path_ret;

			path_ret = rime_cask_validate_zap_path(
				&paths, unicode_paths[i], resolved,
				sizeof(resolved), err, sizeof(err));
			CHECK(path_ret == -EPERM);
		}
	}

	/* absolute forms under HOME */
	snprintf(p1, sizeof(p1), "%s/.SSH", fake_home);
	CHECK(rime_cask_validate_zap_path(&paths, p1, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);
	snprintf(p1, sizeof(p1), "%s/.local/RIME", fake_home);
	CHECK(rime_cask_validate_zap_path(&paths, p1, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);
	snprintf(p1, sizeof(p1), "%s/PICTURES", fake_home);
	CHECK(rime_cask_validate_zap_path(&paths, p1, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);

	/* rime's own prefix and DB in odd case (leaf left unresolved) */
	snprintf(upper_prefix, sizeof(upper_prefix), "%s", paths.prefix);
	c = strrchr(upper_prefix, '/');
	CHECK(c != NULL);
	for (c++; *c; c++)
		*c = (char)toupper((unsigned char)*c);
	CHECK(rime_cask_validate_zap_path(&paths, upper_prefix, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);
	snprintf(upper_db, sizeof(upper_db), "%s/var/RIME.SQLITE",
		 paths.prefix);
	CHECK(rime_cask_validate_zap_path(&paths, upper_db, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);
	snprintf(upper_db, sizeof(upper_db), "%s/STORE", paths.prefix);
	CHECK(rime_cask_validate_zap_path(&paths, upper_db, resolved,
					  sizeof(resolved), err,
					  sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&paths, "/APPLICATIONS/Safari.app",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&paths, "/library/Frameworks/X",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&paths, "/USR/local/bin/x",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) < 0);
	CHECK(rime_cask_validate_zap_path(&paths, "/Library/Preferences/COM.APPLE.x",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) < 0);

	/* legitimate app-specific nested paths remain accepted */
	CHECK(rime_cask_validate_zap_path(&paths,
					  "~/Library/Application Support/ValidApp",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) == 0);
	CHECK(rime_cask_validate_zap_path(&paths,
					  "~/Library/Caches/com.example.VALIDAPP",
					  resolved, sizeof(resolved), err,
					  sizeof(err)) == 0);

	/* DB-backed remove --zap fails closed on mixed-case variants */
	{
		struct rime_db *db = NULL;
		struct rime_db_app app = { 0 };
		struct rime_db_uninstall_rule rules[8] = {
			{ .rule_kind = "zap", .value = "~/.SSH" },
			{ .rule_kind = "zap", .value = "~/.local/RIME" },
			{ .rule_kind = "zap",
			  .value = "~/Library/Application Support/addressbook" },
			{ .rule_kind = "zap", .value = "~/library/Keychains" },
			{ .rule_kind = "zap", .value = "~/PICTURES" },
			{ .rule_kind = "zap",
			  .value = "~/Library/Preferences/com.APPLE.finder.plist" },
			{ .rule_kind = "delete", .value = "~/.SSH" },
			{ .rule_kind = "delete", .value = "~/PICTURES/Precious" },
		};
		char target[PATH_MAX];
		char token[32];
		struct rime_proc_result res = { 0 };
		const char *argv_user[] = {
			RIME_BIN_PATH, "remove", "--zap", token, NULL
		};
		const char *argv_global[] = {
			RIME_BIN_PATH, "remove", "--zap", token,
			"--scope=global", NULL
		};

		snprintf(token, sizeof(token), "%sapp", tag);
		snprintf(target, sizeof(target), "%s/CiApp.app",
			 paths.apps_dir);
		app.token = token;
		app.install_type = "app";
		app.target_path = target;
		app.bundle_id = "com.example.CiApp";
		app.upstream_version = "1.0.0";
		app.recorded_bundle_short_version = "1.0.0";
		app.recorded_bundle_version = "1";
		app.src_url = "file:///nonexistent";
		app.src_sha256 = "0000000000000000000000000000000000000000000000000000000000000000";
		CHECK(rime_db_open(&db, paths.db_path, false) == 0);
		CHECK(rime_db_begin(db) == 0);
		CHECK(rime_db_insert_app(db, &app, rules, 8) == 0);
		CHECK(rime_db_commit(db) == 0);
		rime_db_close(db);

		CHECK(run_rime(scope == RIME_SCOPE_USER ? argv_user : argv_global,
			       user_root, global_root, fake_home, &res) == 0);
		CHECK(res.exit_code == 1);
		rime_proc_result_free(&res);
	}

	CHECK(rime_fs_exists(keep_ssh, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keep_pic, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keep_ab, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keep_kc, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keep_db, &exists) == 0 && exists);
	CHECK(rime_fs_exists(keep_kube, &exists) == 0 && exists);
	CHECK(rime_fs_exists(paths.db_path, &exists) == 0 && exists);
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	(void)unsetenv("HOME");
	return ret;
}

static int test_case_insensitive_guards(const char *tmp_root)
{
	int ret = 0;
	bool ci_user = false;
	bool ci_global = false;

	CHECK(test_case_insensitive_guard_in_scope(tmp_root,
						   RIME_SCOPE_USER,
						   &ci_user) == 0);
	CHECK(test_case_insensitive_guard_in_scope(tmp_root,
						   RIME_SCOPE_GLOBAL,
						   &ci_global) == 0);
	printf("test_cask: host fs case-insensitive: %s\n",
	       ci_user && ci_global ? "yes" : "no");
out:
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
	    test_pkg_rejection_and_security_guards(tmp_root) < 0 ||
	    test_cask_fixes_rollback_tar_pkgutil_and_global_zap(tmp_root) < 0 ||
	    test_zap_symlink_leaf_and_home_guards(tmp_root) < 0 ||
	    test_case_insensitive_guards(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_cask: all checks passed\n");
out:
	return ret;
}
