#include "build/builder.h"
#include "core/fs.h"
#include "core/hash.h"
#include "core/proc.h"
#include "core/scope.h"
#include "db/db.h"
#include "fetch/fetch.h"
#include "macho/macho.h"
#include "macho/relocate.h"
#include "store/hash_input.h"
#include "store/store.h"
#include "yyjson/yyjson.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <mach/machine.h>
#include <sqlite3.h>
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

static int write_text_file(const char *path, const char *text, mode_t mode)
{
	return rime_fs_write_file_atomic(path, text, strlen(text), mode);
}

static int run_cmd(const char *const *argv, const char *cwd,
		   const char *user_root, const char *global_root,
		   struct rime_proc_result *res)
{
	int ret = 0;
	struct rime_env_list env;
	struct rime_proc_opts opts = { 0 };

	rime_env_list_init(&env);
	ret = rime_env_list_set(&env, "PATH", "/usr/bin:/bin:/usr/sbin:/sbin");
	if (ret == 0 && user_root)
		ret = rime_env_list_set(&env, "RIME_USER_ROOT", user_root);
	if (ret == 0 && global_root)
		ret = rime_env_list_set(&env, "RIME_GLOBAL_ROOT", global_root);
	if (ret < 0)
		goto out;

	opts.argv = argv;
	opts.envp = rime_env_list_envp(&env);
	opts.cwd = cwd;
	opts.use_path = false;
	opts.max_capture = 1024U * 1024U;

	ret = rime_proc_run(&opts, res);
out:
	rime_env_list_free(&env);
	return ret;
}

static int make_tar_gz(const char *parent_dir, const char *src_subdir,
		       const char *out_tgz, char out_sha[RIME_SHA256_HEX_LEN + 1])
{
	int ret = 0;
	const char *const argv[] = {
		"/usr/bin/tar", "-czf", out_tgz, "-C", parent_dir,
		src_subdir, NULL
	};
	struct rime_proc_result res = { 0 };

	ret = run_cmd(argv, NULL, NULL, NULL, &res);
	if (ret < 0 || res.exit_code != 0) {
		fprintf(stderr, "tar failed: %s\n",
			res.stderr_buf ? res.stderr_buf : "");
		ret = -EIO;
		goto out;
	}

	ret = rime_sha256_file(out_tgz, out_sha);
out:
	rime_proc_result_free(&res);
	return ret;
}

static int count_staging_dirs(const char *store_dir, size_t *out_count)
{
	int ret = 0;
	DIR *d = opendir(store_dir);
	struct dirent *ent;
	size_t n = 0;

	*out_count = 0;
	if (!d) {
		if (errno == ENOENT)
			goto out;
		ret = -errno;
		goto out;
	}

	while ((ent = readdir(d)) != NULL) {
		if (strncmp(ent->d_name, ".staging-", 9) == 0 ||
		    strncmp(ent->d_name, ".backup-", 8) == 0)
			n++;
	}
	closedir(d);
	*out_count = n;
out:
	return ret;
}

static int test_fetch_cache_and_checksum(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char src_file[PATH_MAX];
	char url[PATH_MAX + 16];
	char sha[RIME_SHA256_HEX_LEN + 1];
	char cached_path[PATH_MAX];
	char cached_path2[PATH_MAX];
	char err[256] = { 0 };
	struct rime_paths paths;
	const char payload[] = "rime-fetch-payload-12345\n";
	char bad_sha[RIME_SHA256_HEX_LEN + 1];

	snprintf(user_root, sizeof(user_root), "%s/fetch_user", tmp_root);
	snprintf(src_file, sizeof(src_file), "%s/sample-1.0.tar.gz", tmp_root);
	CHECK(rime_fs_write_file_atomic(src_file, payload, sizeof(payload) - 1,
					0644) == 0);
	CHECK(rime_sha256_file(src_file, sha) == 0);
	snprintf(url, sizeof(url), "file://%s", src_file);

	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);

	/* Successful fetch and cache */
	CHECK(rime_fetch_source(&paths, url, sha, cached_path,
				sizeof(cached_path), err, sizeof(err)) == 0);
	CHECK(rime_sha256_verify_file(cached_path, sha) == 0);

	/* Cache hit even if source file temporarily gone */
	CHECK(unlink(src_file) == 0);
	CHECK(rime_fetch_source(&paths, url, sha, cached_path2,
				sizeof(cached_path2), err, sizeof(err)) == 0);
	CHECK(strcmp(cached_path, cached_path2) == 0);

	/* Corrupted cache is re-fetched once source restored */
	CHECK(rime_fs_write_file_atomic(src_file, payload, sizeof(payload) - 1,
					0644) == 0);
	CHECK(rime_fs_write_file_atomic(cached_path, "corrupt", 7, 0644) == 0);
	CHECK(rime_fetch_source(&paths, url, sha, cached_path2,
				sizeof(cached_path2), err, sizeof(err)) == 0);
	CHECK(rime_sha256_verify_file(cached_path2, sha) == 0);

	/* Checksum mismatch rejects fetch */
	memset(bad_sha, '0', RIME_SHA256_HEX_LEN);
	bad_sha[RIME_SHA256_HEX_LEN] = '\0';
	CHECK(rime_fetch_source(&paths, url, bad_sha, cached_path2,
				sizeof(cached_path2), err, sizeof(err)) == -EBADMSG);
	CHECK(strstr(err, "sha256 mismatch") != NULL);

out:
	(void)unsetenv("RIME_USER_ROOT");
	return ret;
}

static const char *find_env_val(const char *const *envp, const char *key)
{
	size_t klen = strlen(key);
	size_t i;
	const char *res = NULL;

	for (i = 0; envp[i] != NULL; i++) {
		if (strncmp(envp[i], key, klen) == 0 && envp[i][klen] == '=') {
			res = envp[i] + klen + 1;
			break;
		}
	}

	return res;
}

static int test_builder_env_scrubbing(const char *tmp_root)
{
	int ret = 0;
	char dep_build[PATH_MAX];
	char dep_static[PATH_MAX];
	char dep_bin[PATH_MAX];
	char dep_pc[PATH_MAX];
	char dep_inc[PATH_MAX];
	char dep_lib[PATH_MAX];
	char staging[PATH_MAX];
	char work[PATH_MAX];
	struct rime_recipe rec;
	struct rime_paths paths;
	struct rime_input_identity id = { 0 };
	struct rime_build_dep deps[2];
	struct rime_build_opts bopts = { 0 };
	struct rime_env_list env;
	const char *const *envp;
	const char *val;
	char err[256] = { 0 };

	snprintf(dep_build, sizeof(dep_build), "%s/dep-tool", tmp_root);
	snprintf(dep_bin, sizeof(dep_bin), "%s/bin", dep_build);
	snprintf(dep_static, sizeof(dep_static), "%s/dep-lib", tmp_root);
	snprintf(dep_pc, sizeof(dep_pc), "%s/lib/pkgconfig", dep_static);
	snprintf(dep_inc, sizeof(dep_inc), "%s/include", dep_static);
	snprintf(dep_lib, sizeof(dep_lib), "%s/lib", dep_static);
	snprintf(staging, sizeof(staging), "%s/staging", tmp_root);
	snprintf(work, sizeof(work), "%s/work", tmp_root);

	CHECK(rime_fs_mkdir_p(dep_bin, 0755) == 0);
	CHECK(rime_fs_mkdir_p(dep_pc, 0755) == 0);
	CHECK(rime_fs_mkdir_p(dep_inc, 0755) == 0);
	CHECK(rime_fs_mkdir_p(dep_lib, 0755) == 0);

	CHECK(setenv("DYLD_LIBRARY_PATH", "/opt/homebrew/lib", 1) == 0);
	CHECK(setenv("DYLD_INSERT_LIBRARIES", "/tmp/evil.dylib", 1) == 0);
	CHECK(setenv("CPATH", "/opt/homebrew/include", 1) == 0);
	CHECK(setenv("LIBRARY_PATH", "/opt/homebrew/lib", 1) == 0);
	CHECK(setenv("PKG_CONFIG_PATH", "/opt/homebrew/lib/pkgconfig", 1) == 0);

	rime_recipe_init(&rec, RIME_RECIPE_CLI);
	rec.package.name = strdup("demo");
	rec.package.upstream_version = strdup("1.0.0");
	rec.source.url = strdup("https://example.org/demo.tar.gz");
	rec.source.sha256 = strdup("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
	CHECK(rime_paths_init(&paths, RIME_SCOPE_USER) == 0);
	snprintf(id.store_id, sizeof(id.store_id), "demo-1.0.0-12345678-arm64");
	snprintf(id.store_path, sizeof(id.store_path), "%s/%s",
		 paths.store_dir, id.store_id);

	deps[0].name = "my-tool";
	deps[0].kind = "build";
	deps[0].store_id = "my-tool-1.0";
	deps[0].store_path = dep_build;
	deps[1].name = "libz";
	deps[1].kind = "static";
	deps[1].store_id = "libz-1.0";
	deps[1].store_path = dep_static;

	bopts.recipe = &rec;
	bopts.paths = &paths;
	bopts.identity = &id;
	bopts.deps = deps;
	bopts.n_deps = 2;
	bopts.staging_dir = staging;

	rime_env_list_init(&env);
	CHECK(rime_build_prepare_env(&bopts, work, &env, err, sizeof(err)) == 0);
	envp = rime_env_list_envp(&env);

	CHECK(find_env_val(envp, "DYLD_LIBRARY_PATH") == NULL);
	CHECK(find_env_val(envp, "DYLD_INSERT_LIBRARIES") == NULL);
	CHECK(find_env_val(envp, "CPATH") == NULL);
	CHECK(find_env_val(envp, "LIBRARY_PATH") == NULL);

	val = find_env_val(envp, "PATH");
	CHECK(val != NULL);
	CHECK(strncmp(val, dep_bin, strlen(dep_bin)) == 0);
	CHECK(strstr(val, "/usr/bin:/bin:/usr/sbin:/sbin") != NULL);
	CHECK(strstr(val, "/opt/homebrew") == NULL);

	val = find_env_val(envp, "PKG_CONFIG_PATH");
	CHECK(val != NULL && strcmp(val, dep_pc) == 0);

	val = find_env_val(envp, "LDFLAGS");
	CHECK(val != NULL && strstr(val, "-Wl,-headerpad_max_install_names") != NULL);
	CHECK(strstr(val, dep_lib) != NULL);

	val = find_env_val(envp, "SDKROOT");
	CHECK(val != NULL && val[0] == '/');

	val = find_env_val(envp, "RIME_DEPS_MY_TOOL");
	CHECK(val != NULL && strcmp(val, dep_build) == 0);

out:
	rime_env_list_free(&env);
	rime_recipe_free(&rec);
	(void)unsetenv("DYLD_LIBRARY_PATH");
	(void)unsetenv("DYLD_INSERT_LIBRARIES");
	(void)unsetenv("CPATH");
	(void)unsetenv("LIBRARY_PATH");
	(void)unsetenv("PKG_CONFIG_PATH");
	return ret;
}

static int test_macho_thin_and_universal(const char *tmp_root)
{
	int ret = 0;
	char src_c[PATH_MAX];
	char bin_arm[PATH_MAX];
	char bin_x86[PATH_MAX];
	char bin_uni[PATH_MAX];
	char txt_file[PATH_MAX];
	struct rime_proc_result res = { 0 };
	struct rime_macho_info info = { 0 };
	bool is_mo = true;
	size_t i;
	bool saw_libsystem = false;

	snprintf(src_c, sizeof(src_c), "%s/uni.c", tmp_root);
	snprintf(bin_arm, sizeof(bin_arm), "%s/uni_arm64", tmp_root);
	snprintf(bin_x86, sizeof(bin_x86), "%s/uni_x86_64", tmp_root);
	snprintf(bin_uni, sizeof(bin_uni), "%s/uni_fat", tmp_root);
	snprintf(txt_file, sizeof(txt_file), "%s/script.sh", tmp_root);

	CHECK(write_text_file(txt_file, "#!/bin/sh\necho hi\n", 0755) == 0);
	CHECK(rime_macho_is_macho(txt_file, &is_mo) == 0);
	CHECK(is_mo == false);

	CHECK(write_text_file(src_c,
			      "#include <stdio.h>\n"
			      "int main(void) { puts(\"ok\"); return 0; }\n",
			      0644) == 0);

	{
		const char *const argv[] = {
			"/usr/bin/clang", "-arch", "arm64", "-O2",
			src_c, "-o", bin_arm, NULL
		};
		CHECK(run_cmd(argv, NULL, NULL, NULL, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	CHECK(rime_macho_is_macho(bin_arm, &is_mo) == 0);
	CHECK(is_mo == true);
	CHECK(rime_macho_inspect(bin_arm, &info) == 0);
	CHECK(info.is_fat == false);
	CHECK(info.n_slices == 1);
	CHECK(info.slices[0].cputype == CPU_TYPE_ARM64);
	for (i = 0; i < info.slices[0].n_deps; i++) {
		if (strcmp(info.slices[0].deps[i].name,
			   "/usr/lib/libSystem.B.dylib") == 0)
			saw_libsystem = true;
	}
	CHECK(saw_libsystem);
	rime_macho_info_free(&info);

	{
		const char *const argv_x86[] = {
			"/usr/bin/clang", "-arch", "x86_64", "-O2",
			src_c, "-o", bin_x86, NULL
		};
		const char *const argv_lipo[] = {
			"/usr/bin/lipo", "-create", "-output", bin_uni,
			bin_arm, bin_x86, NULL
		};
		CHECK(run_cmd(argv_x86, NULL, NULL, NULL, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);

		CHECK(run_cmd(argv_lipo, NULL, NULL, NULL, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	CHECK(rime_macho_is_macho(bin_uni, &is_mo) == 0);
	CHECK(is_mo == true);
	CHECK(rime_macho_inspect(bin_uni, &info) == 0);
	CHECK(info.is_fat == true);
	CHECK(info.n_slices == 2);
	CHECK(info.slices[0].n_deps > 0);
	CHECK(info.slices[1].n_deps > 0);
	rime_macho_info_free(&info);

out:
	rime_macho_info_free(&info);
	rime_proc_result_free(&res);
	return ret;
}

static int create_cli_fixtures(const char *tmp_root, char *recipes_dir,
			       size_t cap)
{
	int ret = 0;
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char libbar_dir[PATH_MAX];
	char libfoo_dir[PATH_MAX];
	char hello_dir[PATH_MAX];
	char p[PATH_MAX];
	char tgz_bar[PATH_MAX];
	char tgz_foo[PATH_MAX];
	char tgz_hello[PATH_MAX];
	char sha_bar[RIME_SHA256_HEX_LEN + 1];
	char sha_foo[RIME_SHA256_HEX_LEN + 1];
	char sha_hello[RIME_SHA256_HEX_LEN + 1];
	char toml[2048];

	snprintf(src_root, sizeof(src_root), "%s/fixtures_src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/fixtures_tar", tmp_root);
	snprintf(recipes_dir, cap, "%s/recipes", tmp_root);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(recipes_dir, 0755) == 0);

	/* 1. libbar (static library) */
	snprintf(libbar_dir, sizeof(libbar_dir), "%s/libbar-1.0.0", src_root);
	CHECK(rime_fs_mkdir_p(libbar_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/bar.h", libbar_dir);
	CHECK(write_text_file(p, "int bar_value(void);\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/bar.c", libbar_dir);
	CHECK(write_text_file(p, "int bar_value(void) { return 40; }\n",
			      0644) == 0);
	snprintf(p, sizeof(p), "%s/Makefile", libbar_dir);
	CHECK(write_text_file(
		p,
		"PREFIX ?= /usr/local\n"
		"all: libbar.a\n"
		"libbar.a: bar.c\n"
		"\t/usr/bin/clang -O2 -c bar.c -o bar.o\n"
		"\t/usr/bin/ar rcs libbar.a bar.o\n"
		"install:\n"
		"\t/bin/mkdir -p $(PREFIX)/lib $(PREFIX)/include\n"
		"\t/bin/cp libbar.a $(PREFIX)/lib/libbar.a\n"
		"\t/bin/cp bar.h $(PREFIX)/include/bar.h\n",
		0644) == 0);
	snprintf(tgz_bar, sizeof(tgz_bar), "%s/libbar-1.0.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "libbar-1.0.0", tgz_bar, sha_bar) == 0);

	/* 2. libfoo (shared dylib + intra-package helper dylib) */
	snprintf(libfoo_dir, sizeof(libfoo_dir), "%s/libfoo-1.0.0", src_root);
	CHECK(rime_fs_mkdir_p(libfoo_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/foo.h", libfoo_dir);
	CHECK(write_text_file(p, "int foo_value(void);\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/foo_helper.c", libfoo_dir);
	CHECK(write_text_file(p, "int foo_helper(void) { return 2; }\n",
			      0644) == 0);
	snprintf(p, sizeof(p), "%s/foo.c", libfoo_dir);
	CHECK(write_text_file(
		p,
		"extern int foo_helper(void);\n"
		"int foo_value(void) { return foo_helper(); }\n",
		0644) == 0);
	snprintf(p, sizeof(p), "%s/Makefile", libfoo_dir);
	CHECK(write_text_file(
		p,
		"PREFIX ?= /usr/local\n"
		"all: libfoo.dylib\n"
		"libfoo_helper.dylib: foo_helper.c\n"
		"\t/usr/bin/clang -shared -O2 $(LDFLAGS) -install_name @rpath/libfoo_helper.dylib foo_helper.c -o libfoo_helper.dylib\n"
		"libfoo.dylib: foo.c libfoo_helper.dylib\n"
		"\t/usr/bin/clang -shared -O2 $(LDFLAGS) -install_name @rpath/libfoo.dylib -Wl,-rpath,/tmp/bogus_rpath foo.c libfoo_helper.dylib -o libfoo.dylib\n"
		"install:\n"
		"\t/bin/mkdir -p $(PREFIX)/lib $(PREFIX)/include\n"
		"\t/bin/cp libfoo_helper.dylib $(PREFIX)/lib/libfoo_helper.dylib\n"
		"\t/bin/cp libfoo.dylib $(PREFIX)/lib/libfoo.dylib\n"
		"\t/bin/cp foo.h $(PREFIX)/include/foo.h\n",
		0644) == 0);
	snprintf(tgz_foo, sizeof(tgz_foo), "%s/libfoo-1.0.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "libfoo-1.0.0", tgz_foo, sha_foo) == 0);

	/* 3. hello_foo (CLI binary using libfoo dynamically + libbar statically) */
	snprintf(hello_dir, sizeof(hello_dir), "%s/hello_foo-1.0.0", src_root);
	CHECK(rime_fs_mkdir_p(hello_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/main.c", hello_dir);
	CHECK(write_text_file(
		p,
		"#include <stdio.h>\n"
		"#include \"foo.h\"\n"
		"#include \"bar.h\"\n"
		"int main(void) {\n"
		"  printf(\"hello_foo: %d\\n\", foo_value() + bar_value());\n"
		"  return 0;\n"
		"}\n",
		0644) == 0);
	snprintf(p, sizeof(p), "%s/Makefile", hello_dir);
	CHECK(write_text_file(
		p,
		"PREFIX ?= /usr/local\n"
		"all: hello_foo\n"
		"hello_foo: main.c\n"
		"\t/usr/bin/clang -O2 $(CPPFLAGS) $(LDFLAGS) main.c -lfoo -lbar -o hello_foo\n"
		"install:\n"
		"\t/bin/mkdir -p $(PREFIX)/bin\n"
		"\t/bin/cp hello_foo $(PREFIX)/bin/hello_foo\n",
		0644) == 0);
	snprintf(tgz_hello, sizeof(tgz_hello), "%s/hello_foo-1.0.0.tar.gz",
		 tar_dir);
	CHECK(make_tar_gz(src_root, "hello_foo-1.0.0", tgz_hello, sha_hello) == 0);

	/* Write recipes */
	snprintf(p, sizeof(p), "%s/libbar.toml", recipes_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"libbar\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"make\"\n",
		 tgz_bar, sha_bar);
	CHECK(rime_fs_write_file_atomic(p, toml, strlen(toml), 0644) == 0);

	snprintf(p, sizeof(p), "%s/libfoo.toml", recipes_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"libfoo\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"make\"\n",
		 tgz_foo, sha_foo);
	CHECK(rime_fs_write_file_atomic(p, toml, strlen(toml), 0644) == 0);

	snprintf(p, sizeof(p), "%s/hello_foo.toml", recipes_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"hello_foo\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[deps]\n"
		 "static = [\"libbar\"]\n"
		 "dynamic = [\"libfoo\"]\n\n"
		 "[build]\n"
		 "preset = \"make\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/hello_foo\"]\n",
		 tgz_hello, sha_hello);
	CHECK(rime_fs_write_file_atomic(p, toml, strlen(toml), 0644) == 0);

out:
	return ret;
}

static int test_end_to_end_cli_build_verify_and_gc(const char *tmp_root,
						   const char *recipes_dir)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char hello_recipe[PATH_MAX];
	char hello_bin[PATH_MAX];
	char libfoo_store_id[256] = { 0 };
	char libfoo_store_path[PATH_MAX] = { 0 };
	char hello_store_path[PATH_MAX] = { 0 };
	char libfoo_dylib[PATH_MAX];
	char probe_file[PATH_MAX];
	struct rime_proc_result res = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	yyjson_val *arr;
	struct rime_macho_info minfo = { 0 };
	struct rime_paths paths;
	size_t i;
	bool saw_abs_libfoo = false;
	bool saw_loader_helper = false;

	snprintf(user_root, sizeof(user_root), "%s/e2e_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/e2e_global", tmp_root);
	snprintf(hello_recipe, sizeof(hello_recipe), "%s/hello_foo.toml",
		 recipes_dir);

	/* Install hello_foo -> automatically builds/installs libbar & libfoo */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", "-y", hello_recipe, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "install err: %s\n",
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Verify top-level bin/hello_foo executes and outputs 42 */
	snprintf(hello_bin, sizeof(hello_bin), "%s/bin/hello_foo", user_root);
	{
		const char *const argv[] = { hello_bin, NULL };
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "hello_foo: 42\n") == 0);
		rime_proc_result_free(&res);
	}

	/* Inspect hello_foo receipt via rime info --json */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info", "hello_foo", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		snprintf(hello_store_path, sizeof(hello_store_path), "%s",
			 yyjson_get_str(yyjson_obj_get(root, "store_path")));
		CHECK(yyjson_get_bool(yyjson_obj_get(root,
						     "installed_on_request")));
		arr = yyjson_obj_get(root, "dynamic_store_deps");
		CHECK(yyjson_arr_size(arr) == 1);
		snprintf(libfoo_store_id, sizeof(libfoo_store_id), "%s",
			 yyjson_get_str(yyjson_obj_get(
				 yyjson_arr_get_first(arr), "store_id")));
		arr = yyjson_obj_get(root, "static_deps");
		CHECK(yyjson_arr_size(arr) == 1);
		CHECK(strcmp(yyjson_get_str(yyjson_obj_get(
				     yyjson_arr_get_first(arr), "name")),
			     "libbar") == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Inspect libfoo receipt for store_path & installed_on_request == false */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "info", "libfoo", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		snprintf(libfoo_store_path, sizeof(libfoo_store_path), "%s",
			 yyjson_get_str(yyjson_obj_get(root, "store_path")));
		CHECK(!yyjson_get_bool(yyjson_obj_get(root,
						      "installed_on_request")));
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Check Mach-O rewriting on hello_foo binary and libfoo.dylib */
	snprintf(libfoo_dylib, sizeof(libfoo_dylib), "%s/lib/libfoo.dylib",
		 libfoo_store_path);
	CHECK(rime_macho_inspect(hello_bin, &minfo) == 0);
	CHECK(minfo.n_slices == 1);
	CHECK(minfo.slices[0].n_rpaths == 0);
	for (i = 0; i < minfo.slices[0].n_deps; i++) {
		if (strcmp(minfo.slices[0].deps[i].name, libfoo_dylib) == 0)
			saw_abs_libfoo = true;
	}
	CHECK(saw_abs_libfoo);
	rime_macho_info_free(&minfo);

	CHECK(rime_macho_inspect(libfoo_dylib, &minfo) == 0);
	CHECK(minfo.n_slices == 1);
	CHECK(minfo.slices[0].id_dylib != NULL);
	CHECK(strcmp(minfo.slices[0].id_dylib, libfoo_dylib) == 0);
	CHECK(minfo.slices[0].n_rpaths == 0);
	for (i = 0; i < minfo.slices[0].n_deps; i++) {
		if (strcmp(minfo.slices[0].deps[i].name,
			   "@loader_path/libfoo_helper.dylib") == 0)
			saw_loader_helper = true;
	}
	CHECK(saw_loader_helper);
	rime_macho_info_free(&minfo);

	/* Store directory must be read-only */
	snprintf(probe_file, sizeof(probe_file), "%s/tamper", hello_store_path);
	{
		FILE *fp = fopen(probe_file, "w");

		CHECK(fp == NULL);
		CHECK(errno == EACCES || errno == EPERM);
	}

	/* rime verify --json passes all 3 packages */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "packages_checked")) == 3);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "failures")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* rime gc collects static dep libbar while keeping dynamic dep libfoo */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "gc", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "removed_count")) == 1);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "kept_count")) == 2);
		arr = yyjson_obj_get(root, "removed_store_ids");
		CHECK(strncmp(yyjson_get_str(yyjson_arr_get_first(arr)),
			      "libbar-", 7) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* hello_foo still runs and still retains static_deps record after GC */
	{
		const char *const argv_run[] = { hello_bin, NULL };
		const char *const argv_info[] = {
			RIME_BIN_PATH, "info", "hello_foo", "--json", NULL
		};
		CHECK(run_cmd(argv_run, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "hello_foo: 42\n") == 0);
		rime_proc_result_free(&res);

		CHECK(run_cmd(argv_info, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		arr = yyjson_obj_get(root, "static_deps");
		CHECK(yyjson_arr_size(arr) == 1);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Cannot remove libfoo while hello_foo dynamically depends on it */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "libfoo", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "dynamically required") != NULL);
		rime_proc_result_free(&res);
	}

	/* Remove hello_foo, then gc collects libfoo */
	{
		const char *const argv_rm[] = {
			RIME_BIN_PATH, "remove", "hello_foo", NULL
		};
		const char *const argv_gc[] = {
			RIME_BIN_PATH, "gc", "--json", NULL
		};
		struct stat st;

		CHECK(run_cmd(argv_rm, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
		CHECK(lstat(hello_bin, &st) < 0 && errno == ENOENT);

		CHECK(run_cmd(argv_gc, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "removed_count")) == 1);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "kept_count")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Global scope stayed completely untouched */
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(rime_paths_init(&paths, RIME_SCOPE_GLOBAL) == 0);
	{
		struct stat st;

		CHECK(lstat(paths.db_path, &st) < 0 && errno == ENOENT);
	}

out:
	(void)unsetenv("RIME_GLOBAL_ROOT");
	rime_macho_info_free(&minfo);
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	return ret;
}

static int test_audit_rejects_stray_link_and_undeclared_dyn(
	const char *tmp_root, const char *recipes_dir)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char stray_dir[PATH_MAX];
	char stray_c[PATH_MAX];
	char stray_dylib[PATH_MAX];
	char bad_src_root[PATH_MAX];
	char bad_dir[PATH_MAX];
	char bad_tgz[PATH_MAX];
	char bad_sha[RIME_SHA256_HEX_LEN + 1];
	char bad_recipe[PATH_MAX];
	char sneaky_dir[PATH_MAX];
	char sneaky_tgz[PATH_MAX];
	char sneaky_sha[RIME_SHA256_HEX_LEN + 1];
	char sneaky_recipe[PATH_MAX];
	char p[PATH_MAX];
	char toml[2048];
	char store_dir[PATH_MAX];
	struct rime_proc_result res = { 0 };
	size_t staging_count = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;

	snprintf(user_root, sizeof(user_root), "%s/audit_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/audit_global", tmp_root);
	snprintf(stray_dir, sizeof(stray_dir), "%s/stray_host_lib", tmp_root);
	snprintf(bad_src_root, sizeof(bad_src_root), "%s/bad_src", tmp_root);
	CHECK(rime_fs_mkdir_p(stray_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(bad_src_root, 0755) == 0);

	/* Compile a simulated /opt/homebrew/lib/libstray.dylib */
	snprintf(stray_c, sizeof(stray_c), "%s/stray.c", stray_dir);
	snprintf(stray_dylib, sizeof(stray_dylib), "%s/libstray.dylib",
		 stray_dir);
	CHECK(write_text_file(stray_c, "int stray_fn(void) { return 7; }\n",
			      0644) == 0);
	{
		const char *const argv[] = {
			"/usr/bin/clang", "-shared", "-O2",
			"-install_name", "/opt/homebrew/lib/libstray.dylib",
			stray_c, "-o", stray_dylib, NULL
		};
		CHECK(run_cmd(argv, NULL, NULL, NULL, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Build bad_pkg recipe that links against stray_dylib */
	snprintf(bad_dir, sizeof(bad_dir), "%s/bad_pkg-1.0.0", bad_src_root);
	CHECK(rime_fs_mkdir_p(bad_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/bad.c", bad_dir);
	CHECK(write_text_file(
		p,
		"extern int stray_fn(void);\n"
		"int main(void) { return stray_fn(); }\n",
		0644) == 0);
	snprintf(bad_tgz, sizeof(bad_tgz), "%s/bad_pkg-1.0.0.tar.gz", tmp_root);
	CHECK(make_tar_gz(bad_src_root, "bad_pkg-1.0.0", bad_tgz, bad_sha) == 0);

	snprintf(bad_recipe, sizeof(bad_recipe), "%s/bad_pkg.toml", tmp_root);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"bad_pkg\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "build = \"/usr/bin/clang -O2 bad.c %s -o bad_pkg\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/cp bad_pkg $RIME_PREFIX/bin/bad_pkg\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/bad_pkg\"]\n",
		 bad_tgz, bad_sha, stray_dylib);
	CHECK(rime_fs_write_file_atomic(bad_recipe, toml, strlen(toml),
					0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", bad_recipe, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "/opt/homebrew/lib/libstray.dylib") != NULL);
		rime_proc_result_free(&res);
	}

	/* Verify zero staging leftovers and zero packages in DB */
	snprintf(store_dir, sizeof(store_dir), "%s/store", user_root);
	CHECK(count_staging_dirs(store_dir, &staging_count) == 0);
	CHECK(staging_count == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "packages")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Undeclared dynamic dependency on libfoo (declared only in static) must fail */
	snprintf(sneaky_dir, sizeof(sneaky_dir), "%s/sneaky-1.0.0",
		 bad_src_root);
	CHECK(rime_fs_mkdir_p(sneaky_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/sneaky.c", sneaky_dir);
	CHECK(write_text_file(
		p,
		"#include \"foo.h\"\n"
		"int main(void) { return foo_value(); }\n",
		0644) == 0);
	snprintf(sneaky_tgz, sizeof(sneaky_tgz), "%s/sneaky-1.0.0.tar.gz",
		 tmp_root);
	CHECK(make_tar_gz(bad_src_root, "sneaky-1.0.0", sneaky_tgz,
			  sneaky_sha) == 0);

	snprintf(sneaky_recipe, sizeof(sneaky_recipe), "%s/sneaky.toml",
		 recipes_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"sneaky\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[deps]\n"
		 "static = [\"libfoo\"]\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "build = \"/usr/bin/clang -O2 $CPPFLAGS $LDFLAGS sneaky.c -lfoo -o sneaky\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/cp sneaky $RIME_PREFIX/bin/sneaky\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/sneaky\"]\n",
		 sneaky_tgz, sneaky_sha);
	CHECK(rime_fs_write_file_atomic(sneaky_recipe, toml, strlen(toml),
					0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", "-y", sneaky_recipe, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "not declared in [deps].dynamic") != NULL);
		rime_proc_result_free(&res);
	}

	CHECK(count_staging_dirs(store_dir, &staging_count) == 0);
	CHECK(staging_count == 0);

out:
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	return ret;
}

static int test_universal_conflict_verify_fail_and_cmake_preset(
	const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char rec_dir[PATH_MAX];
	char uni_dir[PATH_MAX];
	char clash_dir[PATH_MAX];
	char mock_cmake_dir[PATH_MAX];
	char cmake_app_dir[PATH_MAX];
	char p[PATH_MAX];
	char tgz_uni[PATH_MAX];
	char tgz_clash[PATH_MAX];
	char tgz_cmake[PATH_MAX];
	char tgz_capp[PATH_MAX];
	char sha_uni[RIME_SHA256_HEX_LEN + 1];
	char sha_clash[RIME_SHA256_HEX_LEN + 1];
	char sha_cmake[RIME_SHA256_HEX_LEN + 1];
	char sha_capp[RIME_SHA256_HEX_LEN + 1];
	char rec_uni[PATH_MAX];
	char rec_clash[PATH_MAX];
	char rec_capp[PATH_MAX];
	char toml[2048];
	char uni_bin[PATH_MAX];
	char capp_bin[PATH_MAX];
	struct rime_proc_result res = { 0 };
	struct rime_macho_info minfo = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root;
	size_t s;
	size_t d;

	snprintf(user_root, sizeof(user_root), "%s/ext_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/ext_global", tmp_root);
	snprintf(src_root, sizeof(src_root), "%s/ext_src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/ext_tar", tmp_root);
	snprintf(rec_dir, sizeof(rec_dir), "%s/ext_rec", tmp_root);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(rec_dir, 0755) == 0);

	/* 1. Universal (fat) dylib + universal binary */
	snprintf(uni_dir, sizeof(uni_dir), "%s/unipkg-1.0.0", src_root);
	CHECK(rime_fs_mkdir_p(uni_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/ulib.c", uni_dir);
	CHECK(write_text_file(p, "int uval(void) { return 9; }\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/umain.c", uni_dir);
	CHECK(write_text_file(
		p,
		"#include <stdio.h>\n"
		"extern int uval(void);\n"
		"int main(void) { printf(\"uni:%d\\n\", uval()); return 0; }\n",
		0644) == 0);
	snprintf(tgz_uni, sizeof(tgz_uni), "%s/unipkg-1.0.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "unipkg-1.0.0", tgz_uni, sha_uni) == 0);

	snprintf(rec_uni, sizeof(rec_uni), "%s/unipkg.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"unipkg\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "build = \"/usr/bin/clang -arch arm64 -shared -O2 $LDFLAGS -install_name @rpath/libu.dylib ulib.c -o libu_arm.dylib && "
		 "/usr/bin/clang -arch x86_64 -shared -O2 $LDFLAGS -install_name @rpath/libu.dylib ulib.c -o libu_x86.dylib && "
		 "/usr/bin/lipo -create -output libu.dylib libu_arm.dylib libu_x86.dylib && "
		 "/usr/bin/clang -arch arm64 -O2 $LDFLAGS umain.c libu.dylib -o uni_arm && "
		 "/usr/bin/clang -arch x86_64 -O2 $LDFLAGS umain.c libu.dylib -o uni_x86 && "
		 "/usr/bin/lipo -create -output unibin uni_arm uni_x86\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/lib $RIME_PREFIX/bin && "
		 "/bin/cp libu.dylib $RIME_PREFIX/lib/libu.dylib && "
		 "/bin/cp unibin $RIME_PREFIX/bin/unibin\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/unibin\"]\n",
		 tgz_uni, sha_uni);
	CHECK(write_text_file(rec_uni, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_uni, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "uni install err: %s\n",
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	snprintf(uni_bin, sizeof(uni_bin), "%s/bin/unibin", user_root);
	{
		const char *const argv[] = { uni_bin, NULL };
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "uni:9\n") == 0);
		rime_proc_result_free(&res);
	}

	/* Inspect both slices of universal unibin for @loader_path/../lib/libu.dylib */
	CHECK(rime_macho_inspect(uni_bin, &minfo) == 0);
	CHECK(minfo.is_fat == true);
	CHECK(minfo.n_slices == 2);
	for (s = 0; s < minfo.n_slices; s++) {
		bool found_loader = false;

		for (d = 0; d < minfo.slices[s].n_deps; d++) {
			if (strcmp(minfo.slices[s].deps[d].name,
				   "@loader_path/../lib/libu.dylib") == 0)
				found_loader = true;
		}
		CHECK(found_loader);
	}
	rime_macho_info_free(&minfo);

	/* --force reinstall succeeds atomically */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", "--force", rec_uni, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* 2. Different package exposing same bin/unibin is rejected without --force */
	snprintf(clash_dir, sizeof(clash_dir), "%s/clash-1.0.0", src_root);
	CHECK(rime_fs_mkdir_p(clash_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/unibin.sh", clash_dir);
	CHECK(write_text_file(p, "#!/bin/sh\necho clash\n", 0755) == 0);
	snprintf(tgz_clash, sizeof(tgz_clash), "%s/clash-1.0.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "clash-1.0.0", tgz_clash, sha_clash) == 0);

	snprintf(rec_clash, sizeof(rec_clash), "%s/clash.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"clash\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/cp unibin.sh $RIME_PREFIX/bin/unibin\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/unibin\"]\n",
		 tgz_clash, sha_clash);
	CHECK(write_text_file(rec_clash, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_clash, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		CHECK(strstr(res.stderr_buf, "already provided by 'unipkg'") != NULL);
		rime_proc_result_free(&res);
	}

	/* 3. Broken bin symlink causes rime verify --json to report failure */
	CHECK(unlink(uni_bin) == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "verify", "--json", NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 1);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_get_uint(yyjson_obj_get(root, "failures")) == 1);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* 4. cmake preset with mock cmake tool provided via deps.build */
	snprintf(mock_cmake_dir, sizeof(mock_cmake_dir), "%s/mockcmake-1.0.0",
		 src_root);
	CHECK(rime_fs_mkdir_p(mock_cmake_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/cmake", mock_cmake_dir);
	CHECK(write_text_file(
		p,
		"#!/bin/sh\n"
		"if [ \"$1\" = \"--install\" ]; then\n"
		"  /bin/mkdir -p \"$RIME_PREFIX/bin\"\n"
		"  /bin/cat > \"$RIME_PREFIX/bin/cmaketool\" <<'EOF'\n"
		"#!/bin/sh\n"
		"echo cmake_preset_ok\n"
		"EOF\n"
		"  /bin/chmod 0755 \"$RIME_PREFIX/bin/cmaketool\"\n"
		"fi\n"
		"exit 0\n",
		0755) == 0);
	snprintf(tgz_cmake, sizeof(tgz_cmake), "%s/mockcmake-1.0.0.tar.gz",
		 tar_dir);
	CHECK(make_tar_gz(src_root, "mockcmake-1.0.0", tgz_cmake, sha_cmake) == 0);

	snprintf(p, sizeof(p), "%s/mockcmake.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"mockcmake\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/cp cmake $RIME_PREFIX/bin/cmake && /bin/chmod 0755 $RIME_PREFIX/bin/cmake\"\n",
		 tgz_cmake, sha_cmake);
	CHECK(write_text_file(p, toml, 0644) == 0);

	snprintf(cmake_app_dir, sizeof(cmake_app_dir), "%s/cmakeapp-1.0.0",
		 src_root);
	CHECK(rime_fs_mkdir_p(cmake_app_dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/CMakeLists.txt", cmake_app_dir);
	CHECK(write_text_file(p, "# mock\n", 0644) == 0);
	snprintf(tgz_capp, sizeof(tgz_capp), "%s/cmakeapp-1.0.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "cmakeapp-1.0.0", tgz_capp, sha_capp) == 0);

	snprintf(rec_capp, sizeof(rec_capp), "%s/cmakeapp.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"cmakeapp\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[deps]\n"
		 "build = [\"mockcmake\"]\n\n"
		 "[build]\n"
		 "preset = \"cmake\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/cmaketool\"]\n",
		 tgz_capp, sha_capp);
	CHECK(write_text_file(rec_capp, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", "-y", rec_capp, NULL
		};
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "cmakeapp err: %s\n",
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	snprintf(capp_bin, sizeof(capp_bin), "%s/bin/cmaketool", user_root);
	{
		const char *const argv[] = { capp_bin, NULL };
		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "cmake_preset_ok\n") == 0);
		rime_proc_result_free(&res);
	}

out:
	rime_macho_info_free(&minfo);
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	return ret;
}

static int exec_sqlite_sql(const char *db_path, const char *sql)
{
	int ret = 0;
	sqlite3 *conn = NULL;
	char *errmsg = NULL;
	int rc;

	if (sqlite3_open(db_path, &conn) != SQLITE_OK) {
		ret = -EIO;
		goto out;
	}

	rc = sqlite3_exec(conn, sql, NULL, NULL, &errmsg);
	if (rc != SQLITE_OK) {
		fprintf(stderr, "sqlite3_exec failed: %s\n",
			errmsg ? errmsg : "unknown");
		ret = -EIO;
	}
	sqlite3_free(errmsg);
out:
	if (conn)
		sqlite3_close(conn);
	return ret;
}

static int test_staged_symlink_escape_rejection(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char store_dir[PATH_MAX];
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char rec_dir[PATH_MAX];
	char outside_file[PATH_MAX];
	char p[PATH_MAX];
	char tgz[PATH_MAX];
	char sha[RIME_SHA256_HEX_LEN + 1];
	char toml[4096];
	struct rime_proc_result res = { 0 };
	struct stat st;
	size_t n_staging = 0;

	snprintf(user_root, sizeof(user_root), "%s/sym-user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/sym-global", tmp_root);
	snprintf(store_dir, sizeof(store_dir), "%s/store", user_root);
	snprintf(src_root, sizeof(src_root), "%s/sym-src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/sym-tar", tmp_root);
	snprintf(rec_dir, sizeof(rec_dir), "%s/sym-rec", tmp_root);
	snprintf(outside_file, sizeof(outside_file), "%s/outside-target.sh",
		 tmp_root);

	CHECK(rime_fs_mkdir_p(user_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(global_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(rec_dir, 0755) == 0);
	CHECK(write_text_file(outside_file, "#!/bin/sh\necho outside\n", 0755) == 0);

	/* Dummy tarball shared by custom-install symlink tests */
	snprintf(p, sizeof(p), "%s/symtest-1.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/symtest-1.0/README", src_root);
	CHECK(write_text_file(p, "ok\n", 0644) == 0);
	snprintf(tgz, sizeof(tgz), "%s/symtest-1.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "symtest-1.0", tgz, sha) == 0);

	/* Case A: declared bin is an absolute symlink -> /bin/ls */
	snprintf(p, sizeof(p), "%s/abs.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"symabs\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/ln -s /bin/ls $RIME_PREFIX/bin/evilabs\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/evilabs\"]\n",
		 tgz, sha);
	CHECK(write_text_file(p, toml, 0644) == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	snprintf(p, sizeof(p), "%s/bin/evilabs", user_root);
	CHECK(lstat(p, &st) < 0 && errno == ENOENT);
	CHECK(count_staging_dirs(store_dir, &n_staging) == 0 && n_staging == 0);

	/* Case B: declared bin escapes via .. to an outside file */
	snprintf(p, sizeof(p), "%s/dotdot.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"symdot\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/ln -s ../../../../../../outside-target.sh $RIME_PREFIX/bin/evildot\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/evildot\"]\n",
		 tgz, sha);
	CHECK(write_text_file(p, toml, 0644) == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(count_staging_dirs(store_dir, &n_staging) == 0 && n_staging == 0);

	/* Case C: non-bin dangling symlink escaping via .. */
	snprintf(p, sizeof(p), "%s/dangling_esc.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"symdangesc\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/share && /bin/ln -s ../../nonexistent/escape $RIME_PREFIX/share/bad\"\n",
		 tgz, sha);
	CHECK(write_text_file(p, toml, 0644) == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(count_staging_dirs(store_dir, &n_staging) == 0 && n_staging == 0);

	/* Case D: declared bin is an internal dangling symlink */
	snprintf(p, sizeof(p), "%s/dangling_bin.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"symdangbin\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/ln -s missing_target $RIME_PREFIX/bin/dangling\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/dangling\"]\n",
		 tgz, sha);
	CHECK(write_text_file(p, toml, 0644) == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}

	/* Case E: valid intra-package relative symlink bin -> ../libexec/tool */
	snprintf(p, sizeof(p), "%s/valid_rel.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"symvalid\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin $RIME_PREFIX/libexec && printf '#!/bin/sh\\necho sym_valid_ok\\n' > $RIME_PREFIX/libexec/realtool && /bin/chmod 0755 $RIME_PREFIX/libexec/realtool && /bin/ln -s ../libexec/realtool $RIME_PREFIX/bin/goodtool\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/goodtool\"]\n",
		 tgz, sha);
	CHECK(write_text_file(p, toml, 0644) == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	snprintf(p, sizeof(p), "%s/bin/goodtool", user_root);
	{
		const char *const argv[] = { p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "sym_valid_ok\n") == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = { RIME_BIN_PATH, "verify", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

out:
	rime_proc_result_free(&res);
	return ret;
}

static int test_db_store_path_containment_in_gc_and_remove(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char victim_dir[PATH_MAX];
	char victim_file[PATH_MAX];
	char db_path[PATH_MAX];
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char rec_path[PATH_MAX];
	char p[PATH_MAX];
	char tgz[PATH_MAX];
	char sha[RIME_SHA256_HEX_LEN + 1];
	char toml[4096];
	char sql[4096];
	struct rime_proc_result res = { 0 };
	struct stat st;
	struct rime_db *db = NULL;
	bool found = false;
	struct rime_db_package pkg = { 0 };

	snprintf(user_root, sizeof(user_root), "%s/sec-user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/sec-global", tmp_root);
	snprintf(victim_dir, sizeof(victim_dir), "%s/victim-dir", tmp_root);
	snprintf(victim_file, sizeof(victim_file), "%s/keep.txt", victim_dir);
	snprintf(db_path, sizeof(db_path), "%s/var/rime.sqlite", user_root);
	snprintf(src_root, sizeof(src_root), "%s/sec-src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/sec-tar", tmp_root);

	CHECK(rime_fs_mkdir_p(user_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(global_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(victim_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(write_text_file(victim_file, "do_not_delete\n", 0644) == 0);

	snprintf(p, sizeof(p), "%s/safe-1.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/safe-1.0/README", src_root);
	CHECK(write_text_file(p, "safe\n", 0644) == 0);
	snprintf(tgz, sizeof(tgz), "%s/safe-1.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "safe-1.0", tgz, sha) == 0);

	snprintf(rec_path, sizeof(rec_path), "%s/safe.toml", tmp_root);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"safepkg\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/share && /bin/cp README $RIME_PREFIX/share/README\"\n",
		 tgz, sha);
	CHECK(write_text_file(rec_path, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_path, NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Inject malicious row pointing outside active store */
	snprintf(sql, sizeof(sql),
		 "INSERT INTO packages "
		 "(store_id, name, upstream_version, revision, arch, macos_sdk, "
		 "input_hash, store_path, src_url, src_sha256, "
		 "installed_on_request, exposed_bins_json, installed_at) "
		 "VALUES ('evil-1.0-deadbeef-arm64', 'evil', '1.0', 1, 'arm64', "
		 "'15.0', 'deadbeef', '%s', 'file://x', '0', 0, '[]', 1);",
		 victim_dir);
	CHECK(exec_sqlite_sql(db_path, sql) == 0);

	{
		const char *const argv[] = { RIME_BIN_PATH, "gc", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(victim_file, &st) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "evil-1.0-deadbeef-arm64", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(victim_file, &st) == 0);

	/* Also verify store_id containing '..' / '/' is rejected even if store_path matches concat */
	snprintf(sql, sizeof(sql),
		 "UPDATE packages SET store_id = '../victim-dir', "
		 "store_path = '%s/store/../victim-dir' "
		 "WHERE store_id = 'evil-1.0-deadbeef-arm64';",
		 user_root);
	CHECK(exec_sqlite_sql(db_path, sql) == 0);

	{
		const char *const argv[] = { RIME_BIN_PATH, "gc", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(victim_file, &st) == 0);

	CHECK(rime_db_open(&db, db_path, true) == 0);
	CHECK(rime_db_get_package(db, "../victim-dir", &pkg, &found) == 0);
	CHECK(found == true);
	rime_db_package_free(&pkg);
	rime_db_close(db);
	db = NULL;

out:
	rime_db_package_free(&pkg);
	rime_db_close(db);
	rime_proc_result_free(&res);
	return ret;
}

static int test_upgrade_transfers_ownership_and_gc(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char rec_dir[PATH_MAX];
	char db_path[PATH_MAX];
	char p[PATH_MAX];
	char tgz_v1[PATH_MAX];
	char tgz_v2[PATH_MAX];
	char tgz_cons[PATH_MAX];
	char sha_v1[RIME_SHA256_HEX_LEN + 1];
	char sha_v2[RIME_SHA256_HEX_LEN + 1];
	char sha_cons[RIME_SHA256_HEX_LEN + 1];
	char rec_v1[PATH_MAX];
	char rec_v2[PATH_MAX];
	char rec_cons[PATH_MAX];
	char toml[4096];
	struct rime_proc_result res = { 0 };
	struct rime_db *db = NULL;
	struct rime_db_package *pkgs = NULL;
	size_t n_pkgs = 0;
	char v1_id[256] = { 0 };
	char v2_id[256] = { 0 };
	size_t i;
	struct stat st;
	yyjson_doc *doc = NULL;

	snprintf(user_root, sizeof(user_root), "%s/upg-user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/upg-global", tmp_root);
	snprintf(src_root, sizeof(src_root), "%s/upg-src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/upg-tar", tmp_root);
	snprintf(rec_dir, sizeof(rec_dir), "%s/upg-rec", tmp_root);
	snprintf(db_path, sizeof(db_path), "%s/var/rime.sqlite", user_root);

	CHECK(rime_fs_mkdir_p(user_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(global_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(rec_dir, 0755) == 0);

	/* libup v1: libup.dylib + bin/upcli + bin/upold */
	snprintf(p, sizeof(p), "%s/libup-1.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/libup-1.0/up.h", src_root);
	CHECK(write_text_file(p, "int up_ver(void);\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-1.0/up.c", src_root);
	CHECK(write_text_file(p, "int up_ver(void) { return 1; }\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-1.0/cli.c", src_root);
	CHECK(write_text_file(
		p,
		"#include <stdio.h>\n"
		"#include \"up.h\"\n"
		"int main(void) { printf(\"up=%d\\n\", up_ver()); return 0; }\n",
		0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-1.0/Makefile", src_root);
	CHECK(write_text_file(
		p,
		"all:\n"
		"\tclang -fPIC -dynamiclib up.c -Wl,-install_name,@rpath/libup.dylib -Wl,-headerpad_max_install_names -o libup.dylib\n"
		"\tclang cli.c -L. -lup -Wl,-rpath,@loader_path/../lib -Wl,-headerpad_max_install_names -o upcli\n"
		"install:\n"
		"\tmkdir -p $(PREFIX)/lib $(PREFIX)/include $(PREFIX)/bin\n"
		"\tcp libup.dylib $(PREFIX)/lib/\n"
		"\tcp up.h $(PREFIX)/include/\n"
		"\tcp upcli $(PREFIX)/bin/upcli\n"
		"\tcp upcli $(PREFIX)/bin/upold\n",
		0644) == 0);
	snprintf(tgz_v1, sizeof(tgz_v1), "%s/libup-1.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "libup-1.0", tgz_v1, sha_v1) == 0);

	snprintf(rec_v1, sizeof(rec_v1), "%s/libup.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"libup\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"make\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/upcli\", \"bin/upold\"]\n",
		 tgz_v1, sha_v1);
	CHECK(write_text_file(rec_v1, toml, 0644) == 0);

	/* consumer dynamically linked against libup v1 */
	snprintf(p, sizeof(p), "%s/upcons-1.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/upcons-1.0/main.c", src_root);
	CHECK(write_text_file(
		p,
		"#include <stdio.h>\n"
		"#include <up.h>\n"
		"int main(void) { printf(\"cons=%d\\n\", up_ver()); return 0; }\n",
		0644) == 0);
	snprintf(p, sizeof(p), "%s/upcons-1.0/Makefile", src_root);
	CHECK(write_text_file(
		p,
		"all:\n"
		"\tclang $(CPPFLAGS) main.c -L$(RIME_DEPS_LIBUP)/lib -lup -Wl,-headerpad_max_install_names -o upcons\n"
		"install:\n"
		"\tmkdir -p $(PREFIX)/bin\n"
		"\tcp upcons $(PREFIX)/bin/upcons\n",
		0644) == 0);
	snprintf(tgz_cons, sizeof(tgz_cons), "%s/upcons-1.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "upcons-1.0", tgz_cons, sha_cons) == 0);

	snprintf(rec_cons, sizeof(rec_cons), "%s/upcons.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"upcons\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[deps]\n"
		 "dynamic = [\"libup\"]\n\n"
		 "[build]\n"
		 "preset = \"make\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/upcons\"]\n",
		 tgz_cons, sha_cons);
	CHECK(write_text_file(rec_cons, toml, 0644) == 0);

	/* Install libup v1 explicitly, then upcons */
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", rec_v1, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", rec_cons, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Create libup v2 (revision 2 / version 2.0.0, dropping bin/upold) */
	snprintf(p, sizeof(p), "%s/libup-2.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/libup-2.0/up.h", src_root);
	CHECK(write_text_file(p, "int up_ver(void);\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-2.0/up.c", src_root);
	CHECK(write_text_file(p, "int up_ver(void) { return 2; }\n", 0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-2.0/cli.c", src_root);
	CHECK(write_text_file(
		p,
		"#include <stdio.h>\n"
		"#include \"up.h\"\n"
		"int main(void) { printf(\"up=%d\\n\", up_ver()); return 0; }\n",
		0644) == 0);
	snprintf(p, sizeof(p), "%s/libup-2.0/Makefile", src_root);
	CHECK(write_text_file(
		p,
		"all:\n"
		"\tclang -fPIC -dynamiclib up.c -Wl,-install_name,@rpath/libup.dylib -Wl,-headerpad_max_install_names -o libup.dylib\n"
		"\tclang cli.c -L. -lup -Wl,-rpath,@loader_path/../lib -Wl,-headerpad_max_install_names -o upcli\n"
		"install:\n"
		"\tmkdir -p $(PREFIX)/lib $(PREFIX)/include $(PREFIX)/bin\n"
		"\tcp libup.dylib $(PREFIX)/lib/\n"
		"\tcp up.h $(PREFIX)/include/\n"
		"\tcp upcli $(PREFIX)/bin/upcli\n",
		0644) == 0);
	snprintf(tgz_v2, sizeof(tgz_v2), "%s/libup-2.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "libup-2.0", tgz_v2, sha_v2) == 0);

	snprintf(rec_v2, sizeof(rec_v2), "%s/libup_v2.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"libup\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"2.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"make\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/upcli\"]\n",
		 tgz_v2, sha_v2);
	CHECK(write_text_file(rec_v2, toml, 0644) == 0);

	/* Upgrade libup -> v2 */
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", rec_v2, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		if (res.exit_code != 0)
			fprintf(stderr, "upgrade err: %s\n",
				res.stderr_buf ? res.stderr_buf : "");
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* verify must pass, upcli prints up=2, upcons still prints cons=1, upold is gone */
	{
		const char *const argv[] = { RIME_BIN_PATH, "verify", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	snprintf(p, sizeof(p), "%s/bin/upcli", user_root);
	{
		const char *const argv[] = { p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "up=2\n") == 0);
		rime_proc_result_free(&res);
	}
	snprintf(p, sizeof(p), "%s/bin/upcons", user_root);
	{
		const char *const argv[] = { p, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "cons=1\n") == 0);
		rime_proc_result_free(&res);
	}
	snprintf(p, sizeof(p), "%s/bin/upold", user_root);
	CHECK(lstat(p, &st) < 0 && errno == ENOENT);

	/* Check DB state: v1 has installed_on_request=0 & exposed_bins_json=[] */
	CHECK(rime_db_open(&db, db_path, true) == 0);
	CHECK(rime_db_list_packages(db, &pkgs, &n_pkgs) == 0);
	for (i = 0; i < n_pkgs; i++) {
		if (strcmp(pkgs[i].name, "libup") == 0) {
			if (strcmp(pkgs[i].upstream_version, "1.0.0") == 0) {
				snprintf(v1_id, sizeof(v1_id), "%s",
					 pkgs[i].store_id);
				CHECK(pkgs[i].installed_on_request == false);
				CHECK(strcmp(pkgs[i].exposed_bins_json,
					     "[]") == 0);
			} else if (strcmp(pkgs[i].upstream_version,
					  "2.0.0") == 0) {
				snprintf(v2_id, sizeof(v2_id), "%s",
					 pkgs[i].store_id);
				CHECK(pkgs[i].installed_on_request == true);
			}
		}
	}
	CHECK(v1_id[0] != '\0' && v2_id[0] != '\0');
	rime_db_package_list_free(pkgs, n_pkgs);
	pkgs = NULL;
	n_pkgs = 0;
	rime_db_close(db);
	db = NULL;

	/* GC while upcons still depends on v1 -> keeps v1 */
	{
		const char *const argv[] = { RIME_BIN_PATH, "gc", "--json", NULL };
		yyjson_val *root;
		yyjson_val *rem;

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		rem = yyjson_obj_get(root, "removed_store_ids");
		CHECK(rem != NULL);
		CHECK(yyjson_arr_size(rem) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

	/* Remove upcons, then GC -> collects v1, keeps v2, verify passes */
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "upcons", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = { RIME_BIN_PATH, "gc", "--json", NULL };
		yyjson_val *root;
		yyjson_val *rem;

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		rem = yyjson_obj_get(root, "removed_store_ids");
		CHECK(rem != NULL);
		CHECK(yyjson_arr_size(rem) == 1);
		CHECK(strcmp(yyjson_get_str(yyjson_arr_get_first(rem)),
			     v1_id) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = { RIME_BIN_PATH, "verify", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "libup", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

out:
	yyjson_doc_free(doc);
	rime_db_package_list_free(pkgs, n_pkgs);
	rime_db_close(db);
	rime_proc_result_free(&res);
	return ret;
}

static int test_rollback_restores_bins_and_remove_post_commit(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char store_dir[PATH_MAX];
	char db_path[PATH_MAX];
	char src_root[PATH_MAX];
	char tar_dir[PATH_MAX];
	char rec_dir[PATH_MAX];
	char p[PATH_MAX];
	char link_path[PATH_MAX];
	char link_target_before[PATH_MAX];
	char link_target_after[PATH_MAX];
	ssize_t rlen;
	char tgz1[PATH_MAX];
	char tgz2[PATH_MAX];
	char sha1[RIME_SHA256_HEX_LEN + 1];
	char sha2[RIME_SHA256_HEX_LEN + 1];
	char rec1[PATH_MAX];
	char rec2[PATH_MAX];
	char rec_ow[PATH_MAX];
	char ow_bin[PATH_MAX];
	char toml[4096];
	struct rime_proc_result res = { 0 };
	struct stat st;
	size_t n_staging = 0;
	char *file_buf = NULL;
	size_t file_len = 0;

	snprintf(user_root, sizeof(user_root), "%s/rb-user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/rb-global", tmp_root);
	snprintf(store_dir, sizeof(store_dir), "%s/store", user_root);
	snprintf(db_path, sizeof(db_path), "%s/var/rime.sqlite", user_root);
	snprintf(src_root, sizeof(src_root), "%s/rb-src", tmp_root);
	snprintf(tar_dir, sizeof(tar_dir), "%s/rb-tar", tmp_root);
	snprintf(rec_dir, sizeof(rec_dir), "%s/rb-rec", tmp_root);

	CHECK(rime_fs_mkdir_p(user_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(global_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(src_root, 0755) == 0);
	CHECK(rime_fs_mkdir_p(tar_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(rec_dir, 0755) == 0);

	snprintf(p, sizeof(p), "%s/rbtool-1.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/rbtool-1.0/README", src_root);
	CHECK(write_text_file(p, "v1\n", 0644) == 0);
	snprintf(tgz1, sizeof(tgz1), "%s/rbtool-1.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "rbtool-1.0", tgz1, sha1) == 0);

	snprintf(p, sizeof(p), "%s/rbtool-2.0", src_root);
	CHECK(rime_fs_mkdir_p(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/rbtool-2.0/README", src_root);
	CHECK(write_text_file(p, "v2\n", 0644) == 0);
	snprintf(tgz2, sizeof(tgz2), "%s/rbtool-2.0.tar.gz", tar_dir);
	CHECK(make_tar_gz(src_root, "rbtool-2.0", tgz2, sha2) == 0);

	snprintf(rec1, sizeof(rec1), "%s/rbtool_v1.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"rbtool\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && printf '#!/bin/sh\\necho rb_v1\\n' > $RIME_PREFIX/bin/myrb && /bin/chmod 0755 $RIME_PREFIX/bin/myrb\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/myrb\"]\n",
		 tgz1, sha1);
	CHECK(write_text_file(rec1, toml, 0644) == 0);

	snprintf(rec2, sizeof(rec2), "%s/rbtool_v2.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"rbtool\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"2.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && printf '#!/bin/sh\\necho rb_v2\\n' > $RIME_PREFIX/bin/myrb && /bin/chmod 0755 $RIME_PREFIX/bin/myrb\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/myrb\"]\n",
		 tgz2, sha2);
	CHECK(write_text_file(rec2, toml, 0644) == 0);

	/* Install v1 */
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", rec1, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	snprintf(link_path, sizeof(link_path), "%s/bin/myrb", user_root);
	rlen = readlink(link_path, link_target_before,
			sizeof(link_target_before) - 1);
	CHECK(rlen > 0);
	link_target_before[rlen] = '\0';

	/* Subtest A: inject DB insert failure during upgrade to v2 */
	CHECK(exec_sqlite_sql(
		db_path,
		"CREATE TRIGGER fail_ins BEFORE INSERT ON packages "
		"BEGIN SELECT RAISE(ABORT, 'injected insert failure'); END;") == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "install", rec2, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(exec_sqlite_sql(db_path, "DROP TRIGGER fail_ins;") == 0);

	/* Original v1 symlink and binary must be restored intact */
	CHECK(lstat(link_path, &st) == 0 && S_ISLNK(st.st_mode));
	rlen = readlink(link_path, link_target_after,
			sizeof(link_target_after) - 1);
	CHECK(rlen > 0);
	link_target_after[rlen] = '\0';
	CHECK(strcmp(link_target_before, link_target_after) == 0);
	{
		const char *const argv[] = { link_path, NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		CHECK(strcmp(res.stdout_buf, "rb_v1\n") == 0);
		rime_proc_result_free(&res);
	}
	CHECK(count_staging_dirs(store_dir, &n_staging) == 0 && n_staging == 0);
	{
		const char *const argv[] = { RIME_BIN_PATH, "verify", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}

	/* Subtest B: --force over regular file restored on DB insert failure */
	snprintf(ow_bin, sizeof(ow_bin), "%s/bin/overwritten", user_root);
	CHECK(write_text_file(ow_bin, "keep_regular_file\n", 0755) == 0);

	snprintf(rec_ow, sizeof(rec_ow), "%s/rbow.toml", rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"rbow\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && printf '#!/bin/sh\\necho new\\n' > $RIME_PREFIX/bin/overwritten && /bin/chmod 0755 $RIME_PREFIX/bin/overwritten\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/overwritten\"]\n",
		 tgz1, sha1);
	CHECK(write_text_file(rec_ow, toml, 0644) == 0);

	CHECK(exec_sqlite_sql(
		db_path,
		"CREATE TRIGGER fail_ins BEFORE INSERT ON packages "
		"BEGIN SELECT RAISE(ABORT, 'injected insert failure'); END;") == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", "--force", rec_ow, NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(exec_sqlite_sql(db_path, "DROP TRIGGER fail_ins;") == 0);

	CHECK(lstat(ow_bin, &st) == 0 && S_ISREG(st.st_mode));
	CHECK(rime_fs_read_file(ow_bin, &file_buf, &file_len) == 0);
	CHECK(strcmp(file_buf, "keep_regular_file\n") == 0);
	free(file_buf);
	file_buf = NULL;

	/* Subtest C: remove must not unlink bin/myrb before DB commit */
	CHECK(exec_sqlite_sql(
		db_path,
		"CREATE TRIGGER fail_del BEFORE DELETE ON packages "
		"BEGIN SELECT RAISE(ABORT, 'injected delete failure'); END;") == 0);
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "rbtool", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		rime_proc_result_free(&res);
	}
	CHECK(exec_sqlite_sql(db_path, "DROP TRIGGER fail_del;") == 0);

	CHECK(lstat(link_path, &st) == 0 && S_ISLNK(st.st_mode));
	{
		const char *const argv[] = { RIME_BIN_PATH, "verify", NULL };

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	{
		const char *const argv[] = {
			RIME_BIN_PATH, "remove", "rbtool", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(lstat(link_path, &st) < 0 && errno == ENOENT);

out:
	free(file_buf);
	rime_proc_result_free(&res);
	return ret;
}

static int count_store_entries(const char *store_dir, size_t *out_count)
{
	int ret = 0;
	DIR *d = opendir(store_dir);
	struct dirent *ent;
	size_t n = 0;

	*out_count = 0;
	if (!d) {
		if (errno == ENOENT)
			goto out;
		ret = -errno;
		goto out;
	}

	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;
		n++;
	}
	closedir(d);
	*out_count = n;
out:
	return ret;
}

static int test_hardlink_rejection_end_to_end(const char *tmp_root,
					      const char *rec_dir)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char store_dir[PATH_MAX];
	char bin_hlm[PATH_MAX];
	char ext_file[PATH_MAX];
	char ext_macho_src[PATH_MAX];
	char ext_macho[PATH_MAX];
	char empty_dir[PATH_MAX];
	char empty_tgz[PATH_MAX];
	char sha[RIME_SHA256_HEX_LEN + 1];
	char ext_sha_before[RIME_SHA256_HEX_LEN + 1];
	char ext_sha_after[RIME_SHA256_HEX_LEN + 1];
	char macho_sha_before[RIME_SHA256_HEX_LEN + 1];
	char macho_sha_after[RIME_SHA256_HEX_LEN + 1];
	char rec_plain[PATH_MAX];
	char rec_macho[PATH_MAX];
	char toml[4096];
	struct stat st_before;
	struct stat st_after;
	struct rime_proc_result res = { 0 };
	size_t store_entries = 0;
	yyjson_doc *doc = NULL;
	yyjson_val *root;

	snprintf(user_root, sizeof(user_root), "%s/hl_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/hl_global", tmp_root);
	snprintf(store_dir, sizeof(store_dir), "%s/store", user_root);
	snprintf(bin_hlm, sizeof(bin_hlm), "%s/bin/hlm", user_root);

	snprintf(empty_dir, sizeof(empty_dir), "%s/hl_empty_dir", tmp_root);
	CHECK(rime_fs_mkdir_p(empty_dir, 0755) == 0);
	snprintf(empty_tgz, sizeof(empty_tgz), "%s/hl_empty.tar.gz", tmp_root);
	CHECK(make_tar_gz(tmp_root, "hl_empty_dir", empty_tgz, sha) == 0);

	/* 1. Plain external file hardlinked into staging root */
	snprintf(ext_file, sizeof(ext_file), "%s/hl_external_file", tmp_root);
	CHECK(write_text_file(ext_file, "content\n", 0644) == 0);
	CHECK(stat(ext_file, &st_before) == 0);
	CHECK((st_before.st_mode & 07777) == 0644);
	CHECK(rime_sha256_file(ext_file, ext_sha_before) == 0);

	snprintf(rec_plain, sizeof(rec_plain), "%s/hardlink_plain.toml",
		 rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"hl_plain\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/ln %s $RIME_PREFIX/hardlink_target\"\n\n"
		 "[outputs]\n"
		 "bins = []\n",
		 empty_tgz, sha, ext_file);
	CHECK(write_text_file(rec_plain, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_plain, NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		CHECK(res.stderr_buf != NULL);
		CHECK(strstr(res.stderr_buf,
			     "refusing hardlinked staged file") != NULL);
		rime_proc_result_free(&res);
	}

	CHECK(stat(ext_file, &st_after) == 0);
	CHECK(st_after.st_ino == st_before.st_ino);
	CHECK((st_after.st_mode & 07777) == 0644);
	CHECK(st_after.st_nlink == 1);
	CHECK(rime_sha256_file(ext_file, ext_sha_after) == 0);
	CHECK(strcmp(ext_sha_before, ext_sha_after) == 0);

	/* 2. Read-only Mach-O with LC_RPATH hardlinked into staging bin/ */
	snprintf(ext_macho_src, sizeof(ext_macho_src), "%s/hl_macho.c", tmp_root);
	snprintf(ext_macho, sizeof(ext_macho), "%s/hl_external_macho", tmp_root);
	CHECK(write_text_file(ext_macho_src, "int main(void) { return 0; }\n",
			      0644) == 0);
	{
		const char *const argv[] = {
			"/usr/bin/clang", "-O2",
			"-Wl,-rpath,/opt/homebrew/lib",
			ext_macho_src, "-o", ext_macho, NULL
		};

		CHECK(run_cmd(argv, NULL, NULL, NULL, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
	}
	CHECK(chmod(ext_macho, 0555) == 0);
	CHECK(stat(ext_macho, &st_before) == 0);
	CHECK((st_before.st_mode & 07777) == 0555);
	CHECK(rime_sha256_file(ext_macho, macho_sha_before) == 0);

	snprintf(rec_macho, sizeof(rec_macho), "%s/hardlink_macho.toml",
		 rec_dir);
	snprintf(toml, sizeof(toml),
		 "[package]\n"
		 "name = \"hl_macho\"\n"
		 "kind = \"cli\"\n"
		 "upstream_version = \"1.0.0\"\n"
		 "revision = 1\n\n"
		 "[source]\n"
		 "url = \"file://%s\"\n"
		 "sha256 = \"%s\"\n\n"
		 "[build]\n"
		 "preset = \"custom\"\n"
		 "install = \"/bin/mkdir -p $RIME_PREFIX/bin && /bin/ln %s $RIME_PREFIX/bin/hlm\"\n\n"
		 "[outputs]\n"
		 "bins = [\"bin/hlm\"]\n",
		 empty_tgz, sha, ext_macho);
	CHECK(write_text_file(rec_macho, toml, 0644) == 0);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "install", rec_macho, NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code != 0);
		CHECK(res.stderr_buf != NULL);
		CHECK(strstr(res.stderr_buf,
			     "refusing hardlinked staged file") != NULL);
		rime_proc_result_free(&res);
	}

	CHECK(stat(ext_macho, &st_after) == 0);
	CHECK(st_after.st_ino == st_before.st_ino);
	CHECK((st_after.st_mode & 07777) == 0555);
	CHECK(st_after.st_nlink == 1);
	CHECK(rime_sha256_file(ext_macho, macho_sha_after) == 0);
	CHECK(strcmp(macho_sha_before, macho_sha_after) == 0);

	/* Verify zero store/staging/bin/DB leftovers */
	CHECK(count_store_entries(store_dir, &store_entries) == 0);
	CHECK(store_entries == 0);
	CHECK(lstat(bin_hlm, &st_after) < 0 && errno == ENOENT);

	{
		const char *const argv[] = {
			RIME_BIN_PATH, "list", "--json", NULL
		};

		CHECK(run_cmd(argv, NULL, user_root, global_root, &res) == 0);
		CHECK(res.exit_code == 0);
		doc = yyjson_read(res.stdout_buf, res.stdout_len, 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_arr_size(yyjson_obj_get(root, "packages")) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		rime_proc_result_free(&res);
	}

out:
	yyjson_doc_free(doc);
	rime_proc_result_free(&res);
	return ret;
}

int main(void)
{
	int ret = 0;
	char tmp_root[PATH_MAX];
	char recipes_dir[PATH_MAX];

	snprintf(tmp_root, sizeof(tmp_root), "/tmp/rime-test-bld-XXXXXX");
	if (rime_fs_mkdtemp(tmp_root) < 0) {
		fprintf(stderr, "failed to create temp root\n");
		ret = 1;
		goto out;
	}

	if (test_fetch_cache_and_checksum(tmp_root) < 0 ||
	    test_builder_env_scrubbing(tmp_root) < 0 ||
	    test_macho_thin_and_universal(tmp_root) < 0 ||
	    create_cli_fixtures(tmp_root, recipes_dir,
				sizeof(recipes_dir)) < 0 ||
	    test_end_to_end_cli_build_verify_and_gc(tmp_root,
						     recipes_dir) < 0 ||
	    test_audit_rejects_stray_link_and_undeclared_dyn(tmp_root,
							     recipes_dir) < 0 ||
	    test_universal_conflict_verify_fail_and_cmake_preset(tmp_root) < 0 ||
	    test_staged_symlink_escape_rejection(tmp_root) < 0 ||
	    test_db_store_path_containment_in_gc_and_remove(tmp_root) < 0 ||
	    test_upgrade_transfers_ownership_and_gc(tmp_root) < 0 ||
	    test_hardlink_rejection_end_to_end(tmp_root, recipes_dir) < 0 ||
	    test_rollback_restores_bins_and_remove_post_commit(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_cli_build: all checks passed\n");
out:
	return ret;
}
