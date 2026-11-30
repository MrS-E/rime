#include "core/fs.h"
#include "core/hash.h"
#include "core/proc.h"
#include "core/scope.h"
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

	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	snprintf(expected, sizeof(expected), "%s/global_root/store", tmp_root);
	CHECK(strcmp(global_paths.store_dir, expected) == 0);

	CHECK(rime_paths_ensure_dirs(&user_paths) == 0);
	CHECK(rime_fs_exists(user_paths.store_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.bin_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.var_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.cache_dir, &exists) == 0 && exists);
	CHECK(rime_fs_exists(user_paths.apps_dir, &exists) == 0 && exists);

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
	    test_vendored_parsers() < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_core: all checks passed\n");
out:
	return ret;
}
