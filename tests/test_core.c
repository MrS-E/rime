#include "core/fs.h"
#include "core/hash.h"
#include "core/proc.h"
#include "core/scope.h"
#include "registry/registry.h"
#include "tomlc99/toml.h"
#include "yyjson/yyjson.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

	n = snprintf(buf, cap, "/tmp/rime-test-core-XXXXXX");
	if (n < 0 || (size_t)n >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(buf);
out:
	return ret;
}

static int test_scope_paths(const char *tmp_root)
{
	int ret = 0;
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char expected[PATH_MAX];
	bool exists = false;

	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");

	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(strcmp(global_paths.prefix, "/opt/rime") == 0);
	CHECK(strcmp(global_paths.store_dir, "/opt/rime/store") == 0);
	CHECK(strcmp(global_paths.db_path, "/opt/rime/var/rime.sqlite") == 0);
	CHECK(strcmp(global_paths.apps_dir, "/Applications") == 0);

	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(strstr(user_paths.prefix, "/.local/rime") != NULL);
	CHECK(strstr(user_paths.apps_dir, "/Applications") != NULL);

	snprintf(user_root, sizeof(user_root), "%s/user_root///", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/global_root/", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);

	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root", tmp_root);
	CHECK(strcmp(user_paths.prefix, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/var/rime.sqlite", tmp_root);
	CHECK(strcmp(user_paths.db_path, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/Applications", tmp_root);
	CHECK(strcmp(user_paths.apps_dir, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/registry", tmp_root);
	CHECK(strcmp(user_paths.registry_dir, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/registry/local", tmp_root);
	CHECK(strcmp(user_paths.local_registry_dir, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/registry/registries.toml", tmp_root);
	CHECK(strcmp(user_paths.registries_conf, expected) == 0);
	snprintf(expected, sizeof(expected), "%s/user_root/cache/registries", tmp_root);
	CHECK(strcmp(user_paths.registry_cache_dir, expected) == 0);

	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	snprintf(expected, sizeof(expected), "%s/global_root/store", tmp_root);
	CHECK(strcmp(global_paths.store_dir, expected) == 0);

	CHECK(rime_paths_ensure_dirs(&user_paths) == 0);
	CHECK(rime_fs_exists(user_paths.store_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.bin_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.var_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.cache_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.apps_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.registry_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.local_registry_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.registry_cache_dir, &exists) == 0 && exists);

	CHECK(rime_scope_opposite(RIME_SCOPE_USER) == RIME_SCOPE_GLOBAL);
	CHECK(rime_scope_opposite(RIME_SCOPE_GLOBAL) == RIME_SCOPE_USER);
	CHECK(strcmp(rime_scope_name(RIME_SCOPE_USER), "user") == 0);
	CHECK(strcmp(rime_scope_name(RIME_SCOPE_GLOBAL), "global") == 0);
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	return ret;
}

static int test_sha256(const char *tmp_root)
{
	int ret = 0;
	char hex[RIME_SHA256_HEX_LEN + 1];
	char fpath[PATH_MAX];
	static const char empty_sha[] =
		"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
	static const char abc_sha[] =
		"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
	static const char abc_upper[] =
		"BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD";
	static const char wrong_sha[] =
		"0000000000000000000000000000000000000000000000000000000000000000";

	CHECK(rime_sha256_buf("", 0, hex) == 0);
	CHECK(strcmp(hex, empty_sha) == 0);

	CHECK(rime_sha256_buf("abc", 3, hex) == 0);
	CHECK(strcmp(hex, abc_sha) == 0);

	snprintf(fpath, sizeof(fpath), "%s/sha_test.txt", tmp_root);
	CHECK(rime_fs_write_file_atomic(fpath, "abc", 3, 0644) == 0);
	CHECK(rime_sha256_file(fpath, hex) == 0);
	CHECK(strcmp(hex, abc_sha) == 0);

	CHECK(rime_sha256_verify_file(fpath, abc_sha) == 0);
	CHECK(rime_sha256_verify_file(fpath, abc_upper) == 0);
	CHECK(rime_sha256_verify_file(fpath, wrong_sha) == -EBADMSG);
	CHECK(rime_sha256_verify_file(fpath, "deadbeef") == -EINVAL);
	CHECK(rime_sha256_file("/nonexistent/rime/path", hex) == -ENOENT);
out:
	return ret;
}

static int test_fs_ops(const char *tmp_root)
{
	int ret = 0;
	char nested[PATH_MAX];
	char file_path[PATH_MAX];
	char link_path[PATH_MAX];
	char target_buf[PATH_MAX];
	char ro_dir[PATH_MAX];
	char ro_file[PATH_MAX];
	char *read_data = NULL;
	size_t read_len = 0;
	ssize_t rlen;
	bool exists = false;

	snprintf(nested, sizeof(nested), "%s/a/b/c", tmp_root);
	CHECK(rime_fs_mkdir_p(nested, 0755) == 0);
	CHECK(rime_fs_exists(nested, &exists) == 0 && exists);

	snprintf(file_path, sizeof(file_path), "%s/a/b/c/data.txt", tmp_root);
	CHECK(rime_fs_write_file_atomic(file_path, "hello rime", 10, 0644) == 0);
	CHECK(rime_fs_read_file(file_path, &read_data, &read_len) == 0);
	CHECK(read_len == 10 && strcmp(read_data, "hello rime") == 0);
	free(read_data);
	read_data = NULL;

	snprintf(link_path, sizeof(link_path), "%s/bin/tool", tmp_root);
	CHECK(rime_fs_symlink_atomic("/first/target", link_path) == 0);
	CHECK(rime_fs_symlink_atomic("/second/target", link_path) == 0);
	rlen = readlink(link_path, target_buf, sizeof(target_buf) - 1);
	CHECK(rlen > 0);
	target_buf[rlen] = '\0';
	CHECK(strcmp(target_buf, "/second/target") == 0);

	/* Verify rm_rf handles read-only store-like directories and files */
	snprintf(ro_dir, sizeof(ro_dir), "%s/ro_store/sub", tmp_root);
	CHECK(rime_fs_mkdir_p(ro_dir, 0755) == 0);
	snprintf(ro_file, sizeof(ro_file), "%s/ro_store/sub/lib.dylib", tmp_root);
	CHECK(rime_fs_write_file_atomic(ro_file, "bin", 3, 0444) == 0);
	CHECK(chmod(ro_dir, 0555) == 0);
	snprintf(ro_dir, sizeof(ro_dir), "%s/ro_store", tmp_root);
	CHECK(chmod(ro_dir, 0555) == 0);

	CHECK(rime_fs_rm_rf(ro_dir) == 0);
	CHECK(rime_fs_exists(ro_dir, &exists) == 0 && !exists);

	/* Guard against deleting '/' while still allowing unlinking a symlink to '/' */
	CHECK(rime_fs_rm_rf("/") == -EPERM);
	CHECK(rime_fs_rm_rf("///") == -EPERM);
	CHECK(rime_fs_rm_rf("/.") == -EPERM);

	snprintf(link_path, sizeof(link_path), "%s/root_symlink", tmp_root);
	CHECK(rime_fs_symlink_atomic("/", link_path) == 0);
	CHECK(rime_fs_rm_rf(link_path) == 0);
	CHECK(rime_fs_exists(link_path, &exists) == 0 && !exists);
out:
	free(read_data);
	return ret;
}

static int test_proc_spawn(const char *tmp_root)
{
	int ret = 0;
	struct rime_env_list env;
	struct rime_proc_opts opts;
	struct rime_proc_result res;
	const char *env_argv[] = { "/usr/bin/env", NULL };
	const char *cat_argv[] = { "/bin/cat", NULL };
	const char *pwd_argv[] = { "/bin/pwd", NULL };
	const char *false_argv[] = { "/usr/bin/false", NULL };
	const char *true_argv[] = { "/usr/bin/true", NULL };
	const char *missing_argv[] = { "/nonexistent/rime/binary", NULL };
	const char *awk_argv[] = {
		"/usr/bin/awk",
		"BEGIN { s = sprintf(\"%0255d\", 0); "
		"for (i = 0; i < 1024; i++) { "
		"print s > \"/dev/stdout\"; print s > \"/dev/stderr\"; } }",
		NULL,
	};
	char resolved_tmp[PATH_MAX];
	char *big_in = NULL;
	size_t big_len = 262144;
	size_t i;
	int leak_pipe[2] = { -1, -1 };
	char fd_check_cmd[128];
	const char *sh_argv[4] = { "/bin/sh", "-c", fd_check_cmd, NULL };

	rime_env_list_init(&env);
	memset(&res, 0, sizeof(res));

	CHECK(rime_env_list_set(&env, "PATH", "/usr/bin:/bin") == 0);
	CHECK(rime_env_list_set(&env, "RIME_FOO", "old") == 0);
	CHECK(rime_env_list_set(&env, "RIME_FOO", "bar") == 0);
	CHECK(rime_env_list_set(&env, "RIME_DROP", "gone") == 0);
	CHECK(rime_env_list_unset(&env, "RIME_DROP") == 0);

	memset(&opts, 0, sizeof(opts));
	opts.argv = env_argv;
	opts.envp = rime_env_list_envp(&env);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0 && res.term_signal == 0);
	CHECK(strstr(res.stdout_buf, "RIME_FOO=bar") != NULL);
	CHECK(strstr(res.stdout_buf, "RIME_DROP=") == NULL);
	rime_proc_result_free(&res);

	/* Test stdin piping */
	memset(&opts, 0, sizeof(opts));
	opts.argv = cat_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.stdin_data = "piped-payload\n";
	opts.stdin_len = strlen(opts.stdin_data);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	CHECK(strcmp(res.stdout_buf, "piped-payload\n") == 0);
	rime_proc_result_free(&res);

	/* Test early-closing child with stdin (must not SIGPIPE parent) */
	memset(&opts, 0, sizeof(opts));
	opts.argv = true_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.stdin_data = "ignored-stdin";
	opts.stdin_len = strlen(opts.stdin_data);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	rime_proc_result_free(&res);

	/* Test cwd */
	CHECK(realpath(tmp_root, resolved_tmp) != NULL);
	memset(&opts, 0, sizeof(opts));
	opts.argv = pwd_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.cwd = tmp_root;
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	CHECK(strncmp(res.stdout_buf, resolved_tmp, strlen(resolved_tmp)) == 0);
	rime_proc_result_free(&res);

	/* Test non-zero exit status */
	memset(&opts, 0, sizeof(opts));
	opts.argv = false_argv;
	opts.envp = rime_env_list_envp(&env);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 1);
	rime_proc_result_free(&res);

	/* Simultaneous stdout and stderr larger than 64 KB pipe buffer */
	memset(&opts, 0, sizeof(opts));
	opts.argv = awk_argv;
	opts.envp = rime_env_list_envp(&env);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	CHECK(res.stdout_len == 262144);
	CHECK(res.stderr_len == 262144);
	rime_proc_result_free(&res);

	/* Stdin larger than 64 KB pipe buffer */
	big_in = malloc(big_len);
	CHECK(big_in != NULL);
	for (i = 0; i < big_len; i++)
		big_in[i] = (char)('A' + (i % 26));

	memset(&opts, 0, sizeof(opts));
	opts.argv = cat_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.stdin_data = big_in;
	opts.stdin_len = big_len;
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	CHECK(res.stdout_len == big_len);
	CHECK(memcmp(res.stdout_buf, big_in, big_len) == 0);
	rime_proc_result_free(&res);

	/* Capture truncation at max_capture without blocking */
	memset(&opts, 0, sizeof(opts));
	opts.argv = cat_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.stdin_data = big_in;
	opts.stdin_len = big_len;
	opts.max_capture = 1000;
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
	CHECK(res.stdout_len == 1000);
	CHECK(memcmp(res.stdout_buf, big_in, 1000) == 0);
	rime_proc_result_free(&res);

	/* Missing executable and missing cwd return -ENOENT */
	memset(&opts, 0, sizeof(opts));
	opts.argv = missing_argv;
	opts.envp = rime_env_list_envp(&env);
	CHECK(rime_proc_run(&opts, &res) == -ENOENT);
	rime_proc_result_free(&res);

	memset(&opts, 0, sizeof(opts));
	opts.argv = true_argv;
	opts.envp = rime_env_list_envp(&env);
	opts.cwd = "/nonexistent/rime/cwd";
	CHECK(rime_proc_run(&opts, &res) == -ENOENT);
	rime_proc_result_free(&res);

	/* Parent FDs without FD_CLOEXEC are not inherited by spawned child */
	CHECK(pipe(leak_pipe) == 0);
	snprintf(fd_check_cmd, sizeof(fd_check_cmd),
		 "if (: >&%d) 2>/dev/null; then exit 42; else exit 0; fi",
		 leak_pipe[1]);
	memset(&opts, 0, sizeof(opts));
	opts.argv = sh_argv;
	opts.envp = rime_env_list_envp(&env);
	CHECK(rime_proc_run(&opts, &res) == 0);
	CHECK(res.exit_code == 0);
out:
	if (leak_pipe[0] >= 0)
		close(leak_pipe[0]);
	if (leak_pipe[1] >= 0)
		close(leak_pipe[1]);
	free(big_in);
	rime_proc_result_free(&res);
	rime_env_list_free(&env);
	return ret;
}

static int test_vendored_parsers(void)
{
	int ret = 0;
	char toml_buf[] = "[package]\nname = \"bat\"\n";
	char errbuf[128];
	toml_table_t *tab = NULL;
	toml_table_t *pkg = NULL;
	toml_datum_t d = { 0 };
	static const char json_buf[] = "{\"name\":\"firefox\",\"version\":\"135.0\"}";
	yyjson_doc *doc = NULL;
	yyjson_val *root = NULL;
	yyjson_val *ver = NULL;

	tab = toml_parse(toml_buf, errbuf, sizeof(errbuf));
	CHECK(tab != NULL);
	pkg = toml_table_in(tab, "package");
	CHECK(pkg != NULL);
	d = toml_string_in(pkg, "name");
	CHECK(d.ok && strcmp(d.u.s, "bat") == 0);
	free(d.u.s);
	d.u.s = NULL;

	doc = yyjson_read(json_buf, strlen(json_buf), 0);
	CHECK(doc != NULL);
	root = yyjson_doc_get_root(doc);
	ver = yyjson_obj_get(root, "version");
	CHECK(ver != NULL && strcmp(yyjson_get_str(ver), "135.0") == 0);
out:
	if (doc)
		yyjson_doc_free(doc);
	if (tab)
		toml_free(tab);
	return ret;
}

static int test_registry(const char *tmp_root)
{
	int ret = 0;
	struct rime_paths paths;
	char reg_root[PATH_MAX];
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;
	char err[256];
	char out_path[PATH_MAX];
	char small_buf[4];
	char **local_names = NULL;
	size_t local_count = 0;
	char bad_dir[PATH_MAX];
	char bad_link[PATH_MAX];
	char pkg_path[PATH_MAX];
	bool exists = false;
	static const char valid_recipe[] =
		"[package]\n"
		"name = \"libsigc++\"\n"
		"kind = \"cli\"\n"
		"upstream_version = \"3.6.0\"\n"
		"\n"
		"[source]\n"
		"url = \"https://example.com/libsigc++-3.6.0.tar.xz\"\n"
		"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
		"\n"
		"[build]\n"
		"preset = \"meson\"\n"
		"\n"
		"[outputs]\n"
		"bins = [\"sigc\"]\n";

	snprintf(reg_root, sizeof(reg_root), "%s/reg_test", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", reg_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_ensure_dirs(&paths) == 0);

	/* Missing config yields empty list */
	CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == 0);
	CHECK(count == 0);

	/* Invalid URLs rejected */
	CHECK(rime_registry_add(&paths, "bad", "https://x/\nfoo", err, sizeof(err)) == -EINVAL);
	CHECK(rime_registry_add(&paths, "bad", "ftp://example.com/reg", err, sizeof(err)) == -EINVAL);

	/* Add, duplicate, list, remove */
	CHECK(rime_registry_add(&paths, "official", "https://example.com/rime", err, sizeof(err)) == 0);
	CHECK(rime_registry_add(&paths, "official", "https://example.com/rime", err, sizeof(err)) == -EEXIST);
	CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == 0);
	CHECK(count == 1);
	CHECK(strcmp(entries[0].name, "official") == 0);
	CHECK(strcmp(entries[0].url, "https://example.com/rime") == 0);
	CHECK(entries[0].enabled == true);
	rime_registry_entries_free(entries, count);
	entries = NULL;
	count = 0;

	CHECK(rime_registry_remove(&paths, "official", err, sizeof(err)) == 0);
	CHECK(rime_registry_remove(&paths, "official", err, sizeof(err)) == -ENOENT);

	/* Invalid config on read: unsafe name, duplicate, invalid URL or enabled */
	{
		static const char bad_name_conf[] =
			"[[registry]]\nname = \"../../evil\"\nurl = \"https://example.com\"\n";
		static const char dup_conf[] =
			"[[registry]]\nname = \"dup\"\nurl = \"https://a.com\"\n"
			"[[registry]]\nname = \"dup\"\nurl = \"https://b.com\"\n";
		static const char bad_url_conf[] =
			"[[registry]]\nname = \"bad-url\"\nurl = \"ftp://example.com\"\n";
		static const char bad_url_control_conf[] =
			"[[registry]]\nname = \"bad-url\"\nurl = \"https://example.com/\\npath\"\n";
		static const char bad_en_conf[] =
			"[[registry]]\nname = \"ok\"\nurl = \"https://a.com\"\nenabled = \"no\"\n";
		static const char bad_en_array_conf[] =
			"[[registry]]\nname = \"ok\"\nurl = \"https://a.com\"\nenabled = [true]\n";
		static const char bad_en_table_conf[] =
			"[[registry]]\nname = \"ok\"\nurl = \"https://a.com\"\nenabled = { value = true }\n";
		static const char bad_top_level_conf[] = "registry = 5\n";

		CHECK(rime_fs_write_file_atomic(paths.registries_conf, bad_name_conf,
						strlen(bad_name_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf, dup_conf,
						strlen(dup_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf, bad_url_conf,
						strlen(bad_url_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf,
						bad_url_control_conf,
						strlen(bad_url_control_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf, bad_en_conf,
						strlen(bad_en_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf,
						bad_en_array_conf,
						strlen(bad_en_array_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf,
						bad_en_table_conf,
						strlen(bad_en_table_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(paths.registries_conf,
						bad_top_level_conf,
						strlen(bad_top_level_conf), 0644) == 0);
		CHECK(rime_registry_list(&paths, &entries, &count, err, sizeof(err)) == -EINVAL);
	}

	/* local_add: out_cap too small must fail before writing file */
	CHECK(rime_registry_local_add(&paths, valid_recipe, small_buf,
				      sizeof(small_buf), err, sizeof(err)) == -ENAMETOOLONG);
	snprintf(pkg_path, sizeof(pkg_path), "%s/libsigc++.toml",
		 paths.local_registry_dir);
	CHECK(rime_fs_exists(pkg_path, &exists) == 0 && !exists);

	/* local_add: valid '+' package name */
	CHECK(rime_registry_local_add(&paths, valid_recipe, out_path,
				      sizeof(out_path), err, sizeof(err)) == 0);
	CHECK(strcmp(out_path, pkg_path) == 0);

	/* local_list: ignores directories and symlinks */
	snprintf(bad_dir, sizeof(bad_dir), "%s/adir.toml", paths.local_registry_dir);
	CHECK(rime_fs_mkdir_p(bad_dir, 0755) == 0);
	snprintf(bad_link, sizeof(bad_link), "%s/link.toml", paths.local_registry_dir);
	CHECK(symlink("/etc/hosts", bad_link) == 0);

	CHECK(rime_registry_local_list(&paths, &local_names, &local_count,
				       err, sizeof(err)) == 0);
	CHECK(local_count == 1);
	CHECK(strcmp(local_names[0], "libsigc++") == 0);

out:
	rime_registry_entries_free(entries, count);
	rime_registry_local_list_free(local_names, local_count);
	(void)unsetenv("RIME_USER_ROOT");
	return ret;
}

static int test_registry_remote_and_resolve(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char remote_dir[PATH_MAX];
	char remote_recipes_dir[PATH_MAX];
	char remote_url[PATH_MAX + 16];
	char index_path[PATH_MAX];
	char recipe_path[PATH_MAX];
	char cached_index[PATH_MAX];
	char resolved[PATH_MAX];
	char err[512] = { 0 };
	struct rime_paths paths;
	char sha_jq[RIME_SHA256_HEX_LEN + 1];
	char index_json[2048];
	static const char jq_recipe[] =
		"[package]\n"
		"name = \"jq\"\n"
		"upstream_version = \"1.7.1\"\n"
		"kind = \"cli\"\n"
		"[source]\n"
		"url = \"https://example.com/jq-1.7.1.tar.gz\"\n"
		"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
		"[build]\n"
		"preset = \"meson\"\n"
		"[outputs]\n"
		"bins = [\"jq\"]\n";
	static const char local_jq_recipe[] =
		"[package]\n"
		"name = \"jq\"\n"
		"upstream_version = \"1.7.0\"\n"
		"kind = \"cli\"\n"
		"[source]\n"
		"url = \"https://example.com/jq-1.7.0.tar.gz\"\n"
		"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
		"[build]\n"
		"preset = \"meson\"\n"
		"[outputs]\n"
		"bins = [\"jq\"]\n";
	static const char wrong_name_recipe[] =
		"[package]\n"
		"name = \"other\"\n"
		"upstream_version = \"1.0.0\"\n"
		"kind = \"cli\"\n"
		"[source]\n"
		"url = \"https://example.com/other.tar.gz\"\n"
		"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
		"[build]\n"
		"preset = \"meson\"\n"
		"[outputs]\n"
		"bins = [\"other\"]\n";

	snprintf(user_root, sizeof(user_root), "%s/reg_remote_user", tmp_root);
	snprintf(remote_dir, sizeof(remote_dir), "%s/remote_reg", tmp_root);
	snprintf(remote_recipes_dir, sizeof(remote_recipes_dir),
		 "%s/recipes", remote_dir);
	snprintf(remote_url, sizeof(remote_url), "file://%s", remote_dir);
	snprintf(index_path, sizeof(index_path), "%s/index.json", remote_dir);

	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_ensure_dirs(&paths) == 0);
	CHECK(rime_fs_mkdir_p(remote_recipes_dir, 0755) == 0);

	/* Write valid remote recipes */
	snprintf(recipe_path, sizeof(recipe_path), "%s/jq.toml",
		 remote_recipes_dir);
	CHECK(rime_fs_write_file_atomic(recipe_path, jq_recipe,
					strlen(jq_recipe), 0644) == 0);
	CHECK(rime_sha256_buf(jq_recipe, strlen(jq_recipe), sha_jq) == 0);

	snprintf(recipe_path, sizeof(recipe_path), "%s/badhash.toml",
		 remote_recipes_dir);
	CHECK(rime_fs_write_file_atomic(recipe_path, jq_recipe,
					strlen(jq_recipe), 0644) == 0);

	snprintf(recipe_path, sizeof(recipe_path), "%s/wrongname.toml",
		 remote_recipes_dir);
	CHECK(rime_fs_write_file_atomic(recipe_path, wrong_name_recipe,
					strlen(wrong_name_recipe), 0644) == 0);

	snprintf(index_json, sizeof(index_json),
		 "{\n"
		 "  \"version\": 1,\n"
		 "  \"packages\": [\n"
		 "    {\"name\": \"jq\", \"version\": \"1.7.1\", \"kind\": \"cli\", \"recipe_url\": \"recipes/jq.toml\", \"sha256\": \"%s\"},\n"
		 "    {\"name\": \"badhash\", \"version\": \"1.0.0\", \"kind\": \"cli\", \"recipe_url\": \"recipes/badhash.toml\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"},\n"
		 "    {\"name\": \"wrongname\", \"version\": \"1.0.0\", \"kind\": \"cli\", \"recipe_url\": \"recipes/wrongname.toml\"}\n"
		 "  ]\n"
		 "}\n",
		 sha_jq);
	CHECK(rime_fs_write_file_atomic(index_path, index_json,
					strlen(index_json), 0644) == 0);

	CHECK(rime_registry_add(&paths, "mock", remote_url,
				err, sizeof(err)) == 0);

	/* Sync remote index */
	CHECK(rime_registry_sync_remote(&paths, "mock", err, sizeof(err)) == 0);
	snprintf(cached_index, sizeof(cached_index), "%s/mock/index.json",
		 paths.registry_cache_dir);
	{
		bool exists = false;
		CHECK(rime_fs_exists(cached_index, &exists) == 0 && exists);
	}

	/* Stale cache safety: invalid index.json must fail without overwriting cache */
	{
		static const char bad_traversal_index[] =
			"{\"version\":1,\"packages\":[{\"name\":\"jq\",\"version\":\"1\",\"recipe_url\":\"../secret.toml\"}]}";
		char *cached_buf = NULL;
		size_t cached_len = 0;

		CHECK(rime_fs_write_file_atomic(index_path, bad_traversal_index,
						strlen(bad_traversal_index),
						0644) == 0);
		CHECK(rime_registry_sync_remote(&paths, "mock",
						err, sizeof(err)) == -EINVAL);
		CHECK(rime_fs_read_file(cached_index, &cached_buf,
					&cached_len) == 0);
		CHECK(cached_len == strlen(index_json));
		free(cached_buf);

		/* Restore valid index */
		CHECK(rime_fs_write_file_atomic(index_path, index_json,
						strlen(index_json), 0644) == 0);
	}

	/* Remote resolution */
	CHECK(rime_registry_resolve(&paths, "jq", resolved, sizeof(resolved),
				    err, sizeof(err)) == 0);
	CHECK(strstr(resolved, "/mock/recipes/jq.toml") != NULL);

	/* Digest mismatch and package.name mismatch */
	CHECK(rime_registry_resolve(&paths, "badhash", resolved,
				    sizeof(resolved), err, sizeof(err)) == -EIO);
	CHECK(rime_registry_resolve(&paths, "wrongname", resolved,
				    sizeof(resolved), err, sizeof(err)) == -EINVAL);
	CHECK(rime_registry_resolve(&paths, "nonexistent", resolved,
				    sizeof(resolved), err, sizeof(err)) == -ENOENT);

	/* Local-first precedence */
	CHECK(rime_registry_local_add(&paths, local_jq_recipe, NULL, 0,
				      err, sizeof(err)) == 0);
	CHECK(rime_registry_resolve(&paths, "jq", resolved, sizeof(resolved),
				    err, sizeof(err)) == 0);
	CHECK(strstr(resolved, "/registry/local/jq.toml") != NULL);

	/* Schema validation failures */
	{
		static const char bad_ver_str[] =
			"{\"version\":\"1\",\"packages\":[]}";
		static const char bad_ver_num[] =
			"{\"version\":2,\"packages\":[]}";
		static const char missing_pkgs[] =
			"{\"version\":1}";

		CHECK(rime_fs_write_file_atomic(index_path, bad_ver_str,
						strlen(bad_ver_str),
						0644) == 0);
		CHECK(rime_registry_sync_remote(&paths, "mock",
						err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(index_path, bad_ver_num,
						strlen(bad_ver_num),
						0644) == 0);
		CHECK(rime_registry_sync_remote(&paths, "mock",
						err, sizeof(err)) == -EINVAL);

		CHECK(rime_fs_write_file_atomic(index_path, missing_pkgs,
						strlen(missing_pkgs),
						0644) == 0);
		CHECK(rime_registry_sync_remote(&paths, "mock",
						err, sizeof(err)) == -EINVAL);
	}

	/* Absolute recipe_url scheme restriction */
	{
		static const char scheme_mismatch_index[] =
			"{\"version\":1,\"packages\":[{\"name\":\"jq\",\"version\":\"1.7.1\",\"recipe_url\":\"https://example.com/jq.toml\"}]}";

		CHECK(rime_fs_write_file_atomic(index_path,
						scheme_mismatch_index,
						strlen(scheme_mismatch_index),
						0644) == 0);
		CHECK(rime_registry_sync_remote(&paths, "mock",
						err, sizeof(err)) == -EINVAL);
	}

	/* Multi-registry resolution: disabled, unreachable, and first-wins */
	{
		char reg1_dir[PATH_MAX];
		char reg1_recipes[PATH_MAX];
		char reg1_index[PATH_MAX];
		char reg1_url[PATH_MAX + 16];
		char reg2_dir[PATH_MAX];
		char reg2_recipes[PATH_MAX];
		char reg2_index[PATH_MAX];
		char reg2_url[PATH_MAX + 16];
		char reg_toml[4096];
		static const char foo_recipe[] =
			"[package]\n"
			"name = \"foo\"\n"
			"upstream_version = \"1.0.0\"\n"
			"kind = \"cli\"\n"
			"[source]\n"
			"url = \"https://example.com/foo.tar.gz\"\n"
			"sha256 = \"0000000000000000000000000000000000000000000000000000000000000000\"\n"
			"[build]\n"
			"preset = \"meson\"\n"
			"[outputs]\n"
			"bins = [\"foo\"]\n";
		static const char foo_index[] =
			"{\"version\":1,\"packages\":[{\"name\":\"foo\",\"version\":\"1.0.0\",\"kind\":\"cli\",\"recipe_url\":\"recipes/foo.toml\"}]}";

		snprintf(reg1_dir, sizeof(reg1_dir), "%s/reg1", tmp_root);
		snprintf(reg1_recipes, sizeof(reg1_recipes), "%s/recipes",
			 reg1_dir);
		snprintf(reg1_index, sizeof(reg1_index), "%s/index.json",
			 reg1_dir);
		snprintf(reg1_url, sizeof(reg1_url), "file://%s", reg1_dir);

		snprintf(reg2_dir, sizeof(reg2_dir), "%s/reg2", tmp_root);
		snprintf(reg2_recipes, sizeof(reg2_recipes), "%s/recipes",
			 reg2_dir);
		snprintf(reg2_index, sizeof(reg2_index), "%s/index.json",
			 reg2_dir);
		snprintf(reg2_url, sizeof(reg2_url), "file://%s", reg2_dir);

		CHECK(rime_fs_mkdir_p(reg1_recipes, 0755) == 0);
		CHECK(rime_fs_mkdir_p(reg2_recipes, 0755) == 0);
		snprintf(recipe_path, sizeof(recipe_path), "%s/foo.toml",
			 reg1_recipes);
		CHECK(rime_fs_write_file_atomic(recipe_path, foo_recipe,
						strlen(foo_recipe),
						0644) == 0);
		snprintf(recipe_path, sizeof(recipe_path), "%s/foo.toml",
			 reg2_recipes);
		CHECK(rime_fs_write_file_atomic(recipe_path, foo_recipe,
						strlen(foo_recipe),
						0644) == 0);
		CHECK(rime_fs_write_file_atomic(reg1_index, foo_index,
						strlen(foo_index), 0644) == 0);
		CHECK(rime_fs_write_file_atomic(reg2_index, foo_index,
						strlen(foo_index), 0644) == 0);

		/*
		 * Order:
		 * 1. disabled_reg (disabled = true? no, enabled = false)
		 * 2. down_reg (unreachable file:// path)
		 * 3. reg1 (has foo)
		 * 4. reg2 (also has foo -> reg1 must win)
		 */
		snprintf(reg_toml, sizeof(reg_toml),
			 "[[registry]]\n"
			 "name = \"disabled_reg\"\n"
			 "url = \"%s\"\n"
			 "enabled = false\n\n"
			 "[[registry]]\n"
			 "name = \"down_reg\"\n"
			 "url = \"file://%s/does_not_exist\"\n"
			 "enabled = true\n\n"
			 "[[registry]]\n"
			 "name = \"reg1\"\n"
			 "url = \"%s\"\n"
			 "enabled = true\n\n"
			 "[[registry]]\n"
			 "name = \"reg2\"\n"
			 "url = \"%s\"\n"
			 "enabled = true\n",
			 reg2_url, tmp_root, reg1_url, reg2_url);
		CHECK(rime_fs_write_file_atomic(paths.registries_conf, reg_toml,
						strlen(reg_toml), 0644) == 0);

		CHECK(rime_registry_resolve(&paths, "foo", resolved,
					    sizeof(resolved),
					    err, sizeof(err)) == 0);
		CHECK(strstr(resolved, "/reg1/recipes/foo.toml") != NULL);

		/* Missing package reports diagnostic including skipped down_reg */
		CHECK(rime_registry_resolve(&paths, "missingpkg", resolved,
					    sizeof(resolved),
					    err, sizeof(err)) == -ENOENT);
		CHECK(strstr(err, "down_reg") != NULL);
	}

out:
	(void)unsetenv("RIME_USER_ROOT");
	return ret;
}

static int test_registry_update_all(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char remote_dir[PATH_MAX];
	char remote_url[PATH_MAX + 16];
	char index_path[PATH_MAX];
	char nix_path[PATH_MAX];
	char local_nix_recipe[PATH_MAX];
	char err[256] = { 0 };
	struct rime_paths paths;
	struct rime_update_result *results = NULL;
	size_t count = 0;
	size_t i;
	static const char no_origin_recipe[] =
		"[package]\n"
		"name = \"plain\"\n"
		"upstream_version = \"1.0.0\"\n"
		"kind = \"cli\"\n"
		"[source]\n"
		"url = \"https://example.com/plain.tar.gz\"\n"
		"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
		"[build]\n"
		"preset = \"meson\"\n"
		"[outputs]\n"
		"bins = [\"plain\"]\n";
	static const char index_v1[] =
		"{\"version\":1,\"packages\":[]}\n";

	snprintf(user_root, sizeof(user_root), "%s/reg_update_user", tmp_root);
	snprintf(remote_dir, sizeof(remote_dir), "%s/reg_update_remote", tmp_root);
	snprintf(remote_url, sizeof(remote_url), "file://%s", remote_dir);
	snprintf(index_path, sizeof(index_path), "%s/index.json", remote_dir);
	snprintf(nix_path, sizeof(nix_path), "%s/demo.nix", tmp_root);

	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_ensure_dirs(&paths) == 0);
	CHECK(rime_fs_mkdir_p(remote_dir, 0755) == 0);

	CHECK(rime_fs_write_file_atomic(index_path, index_v1,
					strlen(index_v1), 0644) == 0);
	CHECK(rime_registry_add(&paths, "mock", remote_url,
				err, sizeof(err)) == 0);
	CHECK(rime_registry_local_add(&paths, no_origin_recipe, NULL, 0,
				      err, sizeof(err)) == 0);

	/* Nix recipe with nixpkgs importer */
	{
		char nix_buf[1024];
		snprintf(nix_buf, sizeof(nix_buf),
			 "{ stdenv, fetchurl }:\n"
			 "stdenv.mkDerivation rec {\n"
			 "  pname = \"demo\";\n"
			 "  version = \"1.0.0\";\n"
			 "  src = fetchurl {\n"
			 "    url = \"https://example.com/demo-1.0.0.tar.gz\";\n"
			 "    sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\";\n"
			 "  };\n"
			 "}\n");
		CHECK(rime_fs_write_file_atomic(nix_path, nix_buf,
						strlen(nix_buf), 0644) == 0);

		char recipe_buf[4096];
		snprintf(recipe_buf, sizeof(recipe_buf),
			 "[package]\n"
			 "name = \"demo\"\n"
			 "upstream_version = \"1.0.0\"\n"
			 "kind = \"cli\"\n"
			 "[source]\n"
			 "url = \"https://example.com/demo-1.0.0.tar.gz\"\n"
			 "sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
			 "importer = \"nixpkgs\"\n"
			 "origin_ref = \"%s\"\n"
			 "[build]\n"
			 "preset = \"make\"\n"
			 "[outputs]\n"
			 "bins = [\"demo\"]\n",
			 nix_path);
		CHECK(rime_registry_local_add(&paths, recipe_buf,
					      local_nix_recipe,
					      sizeof(local_nix_recipe),
					      err, sizeof(err)) == 0);
	}

	/* First update: remote synced, demo up_to_date, plain skipped */
	CHECK(rime_registry_update_all(&paths, &results, &count,
				       err, sizeof(err)) == 0);
	CHECK(count == 3);
	{
		bool saw_remote = false;
		bool saw_plain = false;
		bool saw_demo = false;
		for (i = 0; i < count; i++) {
			if (results[i].kind == RIME_UPDATE_REMOTE) {
				CHECK(results[i].status == RIME_UPDATE_UPDATED);
				saw_remote = true;
			} else if (strcmp(results[i].name, "plain") == 0) {
				CHECK(results[i].status == RIME_UPDATE_SKIPPED);
				saw_plain = true;
			} else if (strcmp(results[i].name, "demo") == 0) {
				CHECK(results[i].status == RIME_UPDATE_UP_TO_DATE);
				saw_demo = true;
			}
		}
		CHECK(saw_remote && saw_plain && saw_demo);
	}
	rime_update_results_free(results, count);
	results = NULL;
	count = 0;

	/* Second update: remote unchanged -> up_to_date; bump nix version -> updated */
	{
		char nix_buf[1024];
		snprintf(nix_buf, sizeof(nix_buf),
			 "{ stdenv, fetchurl }:\n"
			 "stdenv.mkDerivation rec {\n"
			 "  pname = \"demo\";\n"
			 "  version = \"1.1.0\";\n"
			 "  src = fetchurl {\n"
			 "    url = \"https://example.com/demo-1.1.0.tar.gz\";\n"
			 "    sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\";\n"
			 "  };\n"
			 "}\n");
		CHECK(rime_fs_write_file_atomic(nix_path, nix_buf,
						strlen(nix_buf), 0644) == 0);
	}
	CHECK(rime_registry_update_all(&paths, &results, &count,
				       err, sizeof(err)) == 0);
	CHECK(count == 3);
	{
		bool saw_remote = false;
		bool saw_plain = false;
		bool saw_demo = false;
		for (i = 0; i < count; i++) {
			if (results[i].kind == RIME_UPDATE_REMOTE) {
				CHECK(results[i].status == RIME_UPDATE_UP_TO_DATE);
				saw_remote = true;
			} else if (strcmp(results[i].name, "plain") == 0) {
				CHECK(results[i].status == RIME_UPDATE_SKIPPED);
				saw_plain = true;
			} else if (strcmp(results[i].name, "demo") == 0) {
				CHECK(results[i].status == RIME_UPDATE_UPDATED);
				CHECK(strcmp(results[i].old_version, "1.0.0") == 0);
				CHECK(strcmp(results[i].new_version, "1.1.0") == 0);
				saw_demo = true;
			}
		}
		CHECK(saw_remote && saw_plain && saw_demo);
	}
	rime_update_results_free(results, count);
	results = NULL;
	count = 0;

	/* Name mismatch rejection */
	{
		char nix_buf[1024];
		snprintf(nix_buf, sizeof(nix_buf),
			 "{ stdenv, fetchurl }:\n"
			 "stdenv.mkDerivation rec {\n"
			 "  pname = \"renamed\";\n"
			 "  version = \"2.0.0\";\n"
			 "  src = fetchurl {\n"
			 "    url = \"https://example.com/demo-2.0.0.tar.gz\";\n"
			 "    sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\";\n"
			 "  };\n"
			 "}\n");
		CHECK(rime_fs_write_file_atomic(nix_path, nix_buf,
						strlen(nix_buf), 0644) == 0);
	}
	CHECK(rime_registry_update_all(&paths, &results, &count,
				       err, sizeof(err)) == 0);
	CHECK(count == 3);
	{
		bool saw_demo_err = false;
		char *disk_buf = NULL;
		size_t disk_len = 0;
		for (i = 0; i < count; i++) {
			if (strcmp(results[i].name, "demo") == 0) {
				CHECK(results[i].status == RIME_UPDATE_ERROR);
				saw_demo_err = true;
			}
		}
		CHECK(saw_demo_err);
		CHECK(rime_fs_read_file(local_nix_recipe, &disk_buf, &disk_len) == 0);
		CHECK(strstr(disk_buf, "upstream_version = \"1.1.0\"") != NULL);
		CHECK(strstr(disk_buf, "name = \"demo\"") != NULL);
		free(disk_buf);
	}
	rime_update_results_free(results, count);
	results = NULL;
	count = 0;

	/* Placeholder downgrade blocked */
	{
		char nix_buf[1024];
		snprintf(nix_buf, sizeof(nix_buf),
			 "{ stdenv, fetchurl }:\n"
			 "stdenv.mkDerivation rec {\n"
			 "  pname = \"demo\";\n"
			 "  version = \"2.0.0\";\n"
			 "  src = fetchurl {\n"
			 "    url = \"https://example.com/demo-2.0.0.tar.gz\";\n"
			 "  };\n"
			 "}\n");
		CHECK(rime_fs_write_file_atomic(nix_path, nix_buf,
						strlen(nix_buf), 0644) == 0);
	}
	CHECK(rime_registry_update_all(&paths, &results, &count,
				       err, sizeof(err)) == 0);
	CHECK(count == 3);
	{
		bool saw_demo_err = false;
		char *disk_buf = NULL;
		size_t disk_len = 0;
		for (i = 0; i < count; i++) {
			if (strcmp(results[i].name, "demo") == 0) {
				CHECK(results[i].status == RIME_UPDATE_ERROR);
				saw_demo_err = true;
			}
		}
		CHECK(saw_demo_err);
		CHECK(rime_fs_read_file(local_nix_recipe, &disk_buf, &disk_len) == 0);
		CHECK(strstr(disk_buf, "upstream_version = \"1.1.0\"") != NULL);
		CHECK(strstr(disk_buf, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") != NULL);
		free(disk_buf);
	}
	rime_update_results_free(results, count);
	results = NULL;
	count = 0;

	/* Corrupt registries.toml preserves local results + adds remote error */
	{
		static const char bad_conf[] = "registry = 5\n";
		bool saw_local = false;
		bool saw_remote_err = false;

		CHECK(rime_fs_write_file_atomic(paths.registries_conf, bad_conf,
						strlen(bad_conf), 0644) == 0);
		CHECK(rime_registry_update_all(&paths, &results, &count,
					       err, sizeof(err)) == 0);
		for (i = 0; i < count; i++) {
			if (results[i].kind == RIME_UPDATE_LOCAL)
				saw_local = true;
			if (results[i].kind == RIME_UPDATE_REMOTE &&
			    results[i].status == RIME_UPDATE_ERROR)
				saw_remote_err = true;
		}
		CHECK(saw_local);
		CHECK(saw_remote_err);
	}

out:
	rime_update_results_free(results, count);
	(void)unsetenv("RIME_USER_ROOT");
	return ret;
}

static int test_registry_provider_types(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	struct rime_paths paths;
	struct rime_registry_entry *entries = NULL;
	size_t count = 0;
	struct rime_update_result *results = NULL;
	size_t res_count = 0;
	char err[256] = { 0 };
	size_t i;
	bool saw_brew = false;
	bool saw_nix = false;

	snprintf(user_root, sizeof(user_root), "%s/reg_providers_user", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_ensure_dirs(&paths) == 0);

	CHECK(rime_registry_add(&paths, "brew", "brew://",
				err, sizeof(err)) == 0);
	CHECK(rime_registry_add(&paths, "nixpkgs", "nixpkgs://",
				err, sizeof(err)) == 0);
	CHECK(rime_registry_add_typed(&paths, "bad", "brew://",
				      RIME_REGISTRY_HTTP,
				      err, sizeof(err)) < 0);

	CHECK(rime_registry_list(&paths, &entries, &count,
				 err, sizeof(err)) == 0);
	CHECK(count == 2);
	CHECK(strcmp(entries[0].name, "brew") == 0);
	CHECK(entries[0].type == RIME_REGISTRY_BREW);
	CHECK(strcmp(entries[1].name, "nixpkgs") == 0);
	CHECK(entries[1].type == RIME_REGISTRY_NIXPKGS);
	rime_registry_entries_free(entries, count);
	entries = NULL;
	count = 0;

	CHECK(rime_registry_sync_remote(&paths, NULL, err, sizeof(err)) == 0);
	CHECK(rime_registry_update_all(&paths, &results, &res_count,
				       err, sizeof(err)) == 0);
	CHECK(res_count == 2);
	for (i = 0; i < res_count; i++) {
		CHECK(results[i].kind == RIME_UPDATE_REMOTE);
		CHECK(results[i].status == RIME_UPDATE_UP_TO_DATE);
		if (strcmp(results[i].name, "brew") == 0)
			saw_brew = true;
		if (strcmp(results[i].name, "nixpkgs") == 0)
			saw_nix = true;
	}
	CHECK(saw_brew);
	CHECK(saw_nix);

out:
	rime_update_results_free(results, res_count);
	rime_registry_entries_free(entries, count);
	(void)unsetenv("RIME_USER_ROOT");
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

	if (test_scope_paths(tmp_root) < 0 ||
	    test_sha256(tmp_root) < 0 ||
	    test_fs_ops(tmp_root) < 0 ||
	    test_proc_spawn(tmp_root) < 0 ||
	    test_vendored_parsers() < 0 ||
	    test_registry(tmp_root) < 0 ||
	    test_registry_remote_and_resolve(tmp_root) < 0 ||
	    test_registry_update_all(tmp_root) < 0 ||
	    test_registry_provider_types(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_core: all checks passed\n");
out:
	return ret;
}
