#include "core/fs.h"
#include "core/proc.h"
#include "core/scope.h"
#include "yyjson/yyjson.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", \
			__FILE__, __LINE__, #cond); \
		ret = -1; \
		goto out; \
	} \
} while (0)

struct cli_out {
	char *stdout_buf;
	char *stderr_buf;
	int exit_code;
};

static void cli_out_free(struct cli_out *o)
{
	free(o->stdout_buf);
	free(o->stderr_buf);
	o->stdout_buf = NULL;
	o->stderr_buf = NULL;
	o->exit_code = -1;
}

static int run_rime(const char *const argv[], const char *cwd,
		    const char *user_root, const char *global_root,
		    const char *home_dir, struct cli_out *out)
{
	int ret = 0;
	struct rime_env_list env = { 0 };
	struct rime_proc_result proc_res = { 0 };

	memset(out, 0, sizeof(*out));
	out->exit_code = -1;

	if (rime_env_list_set(&env, "PATH", "/usr/bin:/bin:/usr/sbin:/sbin") < 0 ||
	    rime_env_list_set(&env, "RIME_USER_ROOT", user_root) < 0 ||
	    rime_env_list_set(&env, "RIME_GLOBAL_ROOT", global_root) < 0 ||
	    rime_env_list_set(&env, "HOME", home_dir) < 0) {
		rime_env_list_free(&env);
		return -ENOMEM;
	}

	struct rime_proc_opts opts = {
		.argv = argv,
		.cwd = cwd,
		.envp = (const char *const *)env.items,
	};

	ret = rime_proc_run(&opts, &proc_res);
	rime_env_list_free(&env);
	if (ret < 0) {
		rime_proc_result_free(&proc_res);
		return ret;
	}

	out->stdout_buf = proc_res.stdout_buf;
	out->stderr_buf = proc_res.stderr_buf;
	out->exit_code = proc_res.exit_code;
	proc_res.stdout_buf = NULL;
	proc_res.stderr_buf = NULL;
	rime_proc_result_free(&proc_res);
	return 0;
}

static int make_temp_root(char *buf, size_t cap)
{
	char tmpl[PATH_MAX];
	int n;

	n = snprintf(tmpl, sizeof(tmpl), "/tmp/rime_cli_reg_XXXXXX");
	if (n < 0 || (size_t)n >= sizeof(tmpl))
		return -ENAMETOOLONG;
	if (!mkdtemp(tmpl))
		return -errno;
	n = snprintf(buf, cap, "%s", tmpl);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

static int test_cli_registry_crud(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX], global_root[PATH_MAX], home_dir[PATH_MAX];
	struct cli_out out = { 0 };
	yyjson_doc *doc = NULL;

	snprintf(user_root, sizeof(user_root), "%s/crud_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/crud_global", tmp_root);
	snprintf(home_dir, sizeof(home_dir), "%s/crud_home", tmp_root);
	CHECK(rime_fs_mkdir_p(home_dir, 0755) == 0);

	/* registry add */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"official", "file:///tmp/nonexistent_reg", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	/* duplicate add fails */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"official", "file:///tmp/other", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		cli_out_free(&out);
	}

	/* --json rejected on add and remove */
	{
		const char *argv_add[] = {
			RIME_BIN_PATH, "registry", "add",
			"second", "file:///tmp/second", "--json", NULL
		};
		const char *argv_rm[] = {
			RIME_BIN_PATH, "registry", "remove",
			"official", "--json", NULL
		};
		CHECK(run_rime(argv_add, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		cli_out_free(&out);

		CHECK(run_rime(argv_rm, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		cli_out_free(&out);
	}

	/* registry list --json */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "list", "--json", NULL
		};
		yyjson_val *root, *item;

		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root));
		CHECK(yyjson_arr_size(root) == 1);
		item = yyjson_arr_get_first(root);
		{
			const char *name = yyjson_get_str(
				yyjson_obj_get(item, "name"));
			const char *url = yyjson_get_str(
				yyjson_obj_get(item, "url"));

			CHECK(name && strcmp(name, "official") == 0);
			CHECK(url && strcmp(url,
					    "file:///tmp/nonexistent_reg") == 0);
		}
		CHECK(yyjson_get_bool(yyjson_obj_get(item, "enabled")) == true);
		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

	/* registry remove */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "remove", "official", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	/* list --json is now empty */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "list", "--json", NULL
		};
		yyjson_val *root;

		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root) && yyjson_arr_size(root) == 0);
		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

out:
	if (doc)
		yyjson_doc_free(doc);
	cli_out_free(&out);
	return ret;
}

static int test_cli_import_and_update(const char *tmp_root)
{
	static const char remote_index_contents[] =
		"{\"version\":1,\"packages\":[{\"name\":\"hello\",\"version\":\"9.9.9\",\"kind\":\"cli\",\"recipe_url\":\"recipes/hello.toml\"}]}\n";
	int ret = 0;
	char user_root[PATH_MAX], global_root[PATH_MAX], home_dir[PATH_MAX];
	char work_dir[PATH_MAX], other_cwd[PATH_MAX];
	char nix_file[PATH_MAX], canonical_nix_file[PATH_MAX];
	char out_file[PATH_MAX], local_recipe[PATH_MAX];
	char remote_dir[PATH_MAX], remote_recipes[PATH_MAX];
	char remote_recipe[PATH_MAX], remote_url[PATH_MAX + 16];
	char remote_index[PATH_MAX], remote_cache_recipe[PATH_MAX];
	char remote_cache_index[PATH_MAX];
	struct cli_out out = { 0 };
	yyjson_doc *doc = NULL;
	bool exists = false;
	char *recipe_text = NULL;
	char *cached_index = NULL;
	size_t file_len = 0;

	snprintf(user_root, sizeof(user_root), "%s/imp_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/imp_global", tmp_root);
	snprintf(home_dir, sizeof(home_dir), "%s/imp_home", tmp_root);
	snprintf(work_dir, sizeof(work_dir), "%s/imp_work", tmp_root);
	snprintf(other_cwd, sizeof(other_cwd), "%s/imp_other_cwd", tmp_root);
	snprintf(nix_file, sizeof(nix_file), "%s/hello.nix", work_dir);
	snprintf(out_file, sizeof(out_file), "%s/explicit.toml", tmp_root);
	snprintf(local_recipe, sizeof(local_recipe),
		 "%s/registry/local/hello.toml", user_root);
	snprintf(remote_dir, sizeof(remote_dir), "%s/imp_remote", tmp_root);
	snprintf(remote_recipes, sizeof(remote_recipes), "%s/recipes",
		 remote_dir);
	snprintf(remote_recipe, sizeof(remote_recipe),
		 "%s/hello.toml", remote_recipes);
	snprintf(remote_url, sizeof(remote_url), "file://%s", remote_dir);
	snprintf(remote_index, sizeof(remote_index), "%s/index.json", remote_dir);
	snprintf(remote_cache_recipe, sizeof(remote_cache_recipe),
		 "%s/cache/registries/localmock/recipes/hello.toml", user_root);
	snprintf(remote_cache_index, sizeof(remote_cache_index),
		 "%s/cache/registries/localmock/index.json", user_root);

	CHECK(rime_fs_mkdir_p(home_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(work_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(other_cwd, 0755) == 0);
	CHECK(rime_fs_mkdir_p(remote_recipes, 0755) == 0);

	{
		static const char nix_v1[] =
			"{ stdenv, fetchurl }:\n"
			"stdenv.mkDerivation rec {\n"
			"  pname = \"hello\";\n"
			"  version = \"1.0.0\";\n"
			"  src = fetchurl {\n"
			"    url = \"http://127.0.0.1:1/local-hello-1.0.0.tar.gz\";\n"
			"    sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\";\n"
			"  };\n"
			"}\n";
		static const char remote_recipe_text[] =
			"[package]\n"
			"name = \"hello\"\n"
			"upstream_version = \"9.9.9\"\n"
			"kind = \"cli\"\n"
			"[source]\n"
			"url = \"file:///nonexistent/remote-hello-9.9.9.tar.gz\"\n"
			"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
			"[build]\n"
			"preset = \"make\"\n"
			"[outputs]\n"
			"bins = [\"hello\"]\n";
		CHECK(rime_fs_write_file_atomic(nix_file, nix_v1,
						strlen(nix_v1), 0644) == 0);
		CHECK(realpath(nix_file, canonical_nix_file) != NULL);
		CHECK(rime_fs_write_file_atomic(remote_recipe,
						remote_recipe_text,
						strlen(remote_recipe_text),
						0644) == 0);
		CHECK(rime_fs_write_file_atomic(remote_index,
						remote_index_contents,
						strlen(remote_index_contents),
						0644) == 0);
	}

	/* import with -o writes explicit file and NOT local registry */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "import", "nix", "hello.nix",
			"-o", out_file, NULL
		};
		CHECK(run_rime(argv, work_dir, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
		CHECK(rime_fs_exists(out_file, &exists) == 0 && exists);
		CHECK(rime_fs_exists(local_recipe, &exists) == 0 && !exists);
	}

	/* import without -o auto-registers into local registry with canonical origin_ref */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "import", "nix", "hello.nix", NULL
		};
		CHECK(run_rime(argv, work_dir, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
		CHECK(rime_fs_exists(local_recipe, &exists) == 0 && exists);
		CHECK(rime_fs_read_file(local_recipe, &recipe_text,
					&file_len) == 0);
		{
			char expected_origin[PATH_MAX + 32];
			int n = snprintf(expected_origin, sizeof(expected_origin),
					 "origin_ref = \"%s\"", canonical_nix_file);

			CHECK(n > 0 && (size_t)n < sizeof(expected_origin));
			CHECK(strstr(recipe_text, "importer = \"nixpkgs\"") != NULL);
			CHECK(strstr(recipe_text, expected_origin) != NULL);
			CHECK(strstr(recipe_text,
				     "http://127.0.0.1:1/local-hello-1.0.0.tar.gz") != NULL);
		}
		free(recipe_text);
		recipe_text = NULL;
	}

	/* add remote registry */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"localmock", remote_url, NULL
		};
		CHECK(run_rime(argv, work_dir, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	/* Name install must prefer the imported local recipe over a remote duplicate. */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "install", "hello", NULL
		};

		CHECK(run_rime(argv, other_cwd, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		CHECK(strstr(out.stderr_buf, "download failed") != NULL);
		CHECK(strstr(out.stderr_buf,
			     "http://127.0.0.1:1/local-hello-1.0.0.tar.gz") != NULL);
		CHECK(strstr(out.stderr_buf,
			     "file:///nonexistent/remote-hello-9.9.9.tar.gz") == NULL);
		CHECK(rime_fs_exists(remote_cache_recipe, &exists) == 0 && !exists);
		cli_out_free(&out);
	}

	/* bump nix_file version, then run `rime update --json` from other_cwd */
	{
		static const char nix_v2[] =
			"{ stdenv, fetchurl }:\n"
			"stdenv.mkDerivation rec {\n"
			"  pname = \"hello\";\n"
			"  version = \"1.2.0\";\n"
			"  src = fetchurl {\n"
			"    url = \"http://127.0.0.1:1/local-hello-1.2.0.tar.gz\";\n"
			"    sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\";\n"
			"  };\n"
			"}\n";
		const char *argv[] = {
			RIME_BIN_PATH, "update", "--json", NULL
		};
		yyjson_val *root, *item;
		size_t idx, max;
		bool saw_hello = false, saw_remote = false;

		CHECK(rime_fs_write_file_atomic(nix_file, nix_v2,
						strlen(nix_v2), 0644) == 0);
		CHECK(run_rime(argv, other_cwd, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root) && yyjson_arr_size(root) == 2);
		yyjson_arr_foreach(root, idx, max, item) {
			const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
			const char *status = yyjson_get_str(yyjson_obj_get(item, "status"));

			CHECK(name != NULL);
			CHECK(status != NULL);
			if (strcmp(name, "hello") == 0) {
				CHECK(strcmp(status, "updated") == 0);
				{
					const char *old_version = yyjson_get_str(
						yyjson_obj_get(item, "old_version"));
					const char *new_version = yyjson_get_str(
						yyjson_obj_get(item, "new_version"));

					CHECK(old_version != NULL);
					CHECK(new_version != NULL);
					CHECK(strcmp(old_version, "1.0.0") == 0);
					CHECK(strcmp(new_version, "1.2.0") == 0);
				}
				saw_hello = true;
			} else if (strcmp(name, "localmock") == 0) {
				CHECK(strcmp(status, "updated") == 0);
				saw_remote = true;
			}
		}
		CHECK(saw_hello && saw_remote);
		CHECK(rime_fs_read_file(local_recipe, &recipe_text,
					&file_len) == 0);
		CHECK(strstr(recipe_text, "upstream_version = \"1.2.0\"") != NULL);
		CHECK(strstr(recipe_text,
			     "http://127.0.0.1:1/local-hello-1.2.0.tar.gz") != NULL);
		free(recipe_text);
		recipe_text = NULL;
		CHECK(rime_fs_read_file(remote_cache_index, &cached_index,
					&file_len) == 0);
		CHECK(strcmp(cached_index, remote_index_contents) == 0);
		free(cached_index);
		cached_index = NULL;
		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

	/* remove remote index.json -> `rime update --json` exits non-zero, reports error, keeps local */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "update", "--json", NULL
		};
		yyjson_val *root, *item;
		size_t idx, max;
		bool saw_hello = false, saw_remote_err = false;

		CHECK(unlink(remote_index) == 0);
		CHECK(run_rime(argv, other_cwd, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root) && yyjson_arr_size(root) == 2);
		yyjson_arr_foreach(root, idx, max, item) {
			const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
			const char *status = yyjson_get_str(yyjson_obj_get(item, "status"));

			CHECK(name != NULL);
			CHECK(status != NULL);
			if (strcmp(name, "hello") == 0) {
				CHECK(strcmp(status, "up_to_date") == 0);
				saw_hello = true;
			} else if (strcmp(name, "localmock") == 0) {
				CHECK(strcmp(status, "error") == 0);
				saw_remote_err = true;
			}
		}
		CHECK(saw_hello && saw_remote_err);
		CHECK(rime_fs_read_file(remote_cache_index, &cached_index,
					&file_len) == 0);
		CHECK(strcmp(cached_index, remote_index_contents) == 0);
		free(cached_index);
		cached_index = NULL;
		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

out:
	if (doc)
		yyjson_doc_free(doc);
	free(recipe_text);
	free(cached_index);
	cli_out_free(&out);
	return ret;
}

static int test_cli_install_name_and_path(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX], global_root[PATH_MAX], home_dir[PATH_MAX];
	char remote_dir[PATH_MAX], remote_recipes[PATH_MAX];
	char remote_url[PATH_MAX + 16], index_path[PATH_MAX];
	char recipe_path[PATH_MAX], recipe_cache_path[PATH_MAX];
	bool exists = false;
	struct cli_out out = { 0 };

	snprintf(user_root, sizeof(user_root), "%s/inst_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/inst_global", tmp_root);
	snprintf(home_dir, sizeof(home_dir), "%s/inst_home", tmp_root);
	snprintf(remote_dir, sizeof(remote_dir), "%s/inst_remote", tmp_root);
	snprintf(remote_recipes, sizeof(remote_recipes), "%s/recipes", remote_dir);
	snprintf(remote_url, sizeof(remote_url), "file://%s", remote_dir);
	snprintf(index_path, sizeof(index_path), "%s/index.json", remote_dir);
	snprintf(recipe_path, sizeof(recipe_path), "%s/fakecli.toml", remote_recipes);
	snprintf(recipe_cache_path, sizeof(recipe_cache_path),
		 "%s/cache/registries/rem/recipes/fakecli.toml", user_root);

	CHECK(rime_fs_mkdir_p(home_dir, 0755) == 0);
	CHECK(rime_fs_mkdir_p(remote_recipes, 0755) == 0);

	{
		static const char recipe[] =
			"[package]\n"
			"name = \"fakecli\"\n"
			"upstream_version = \"1.0.0\"\n"
			"kind = \"cli\"\n"
			"[source]\n"
			"url = \"file:///nonexistent/fakecli-1.0.0.tar.gz\"\n"
			"sha256 = \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"\n"
			"[build]\n"
			"preset = \"make\"\n"
			"[outputs]\n"
			"bins = [\"fakecli\"]\n";
		static const char idx[] =
			"{\"version\":1,\"packages\":[{\"name\":\"fakecli\",\"version\":\"1.0.0\",\"kind\":\"cli\",\"recipe_url\":\"recipes/fakecli.toml\"}]}\n";

		CHECK(rime_fs_write_file_atomic(recipe_path, recipe,
						strlen(recipe), 0644) == 0);
		CHECK(rime_fs_write_file_atomic(index_path, idx,
						strlen(idx), 0644) == 0);
	}

	/* Add remote registry */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"rem", remote_url, NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	/*
	 * Install by name: resolves from remote registry `rem` and attempts
	 * fetch of file:///nonexistent/fakecli-1.0.0.tar.gz (fails at fetch,
	 * NOT at package resolution).
	 */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "install", "fakecli", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		CHECK(strstr(out.stderr_buf, "download failed") != NULL);
		CHECK(strstr(out.stderr_buf,
			     "file:///nonexistent/fakecli-1.0.0.tar.gz") != NULL);
		CHECK(rime_fs_exists(recipe_cache_path, &exists) == 0 && exists);
		cli_out_free(&out);
	}

	/* Install unknown package name: fails at registry resolution */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "install", "no_such_pkg", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		CHECK(strstr(out.stderr_buf,
			     "package 'no_such_pkg' not found in any registry") != NULL);
		cli_out_free(&out);
	}

	/* Install by direct .toml path: bypasses registry */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "install", recipe_path, NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code != 0);
		CHECK(strstr(out.stderr_buf, "download failed") != NULL);
		CHECK(strstr(out.stderr_buf,
			     "file:///nonexistent/fakecli-1.0.0.tar.gz") != NULL);
		cli_out_free(&out);
	}

out:
	cli_out_free(&out);
	return ret;
}

static int test_cli_provider_registries(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char home_dir[PATH_MAX];
	struct cli_out out = { 0 };
	yyjson_doc *doc = NULL;
	yyjson_val *root = NULL;

	snprintf(user_root, sizeof(user_root), "%s/prov_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/prov_global", tmp_root);
	snprintf(home_dir, sizeof(home_dir), "%s/prov_home", tmp_root);
	CHECK(rime_fs_mkdir_p(home_dir, 0755) == 0);

	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"brew", "brew://", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "add",
			"nixpkgs", "nixpkgs://", NULL
		};
		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		cli_out_free(&out);
	}

	{
		const char *argv[] = {
			RIME_BIN_PATH, "registry", "list", "--json", NULL
		};
		yyjson_val *item0;
		yyjson_val *item1;
		const char *n0;
		const char *t0;
		const char *n1;
		const char *t1;

		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root));
		CHECK(yyjson_arr_size(root) == 2);

		item0 = yyjson_arr_get(root, 0);
		item1 = yyjson_arr_get(root, 1);
		n0 = yyjson_get_str(yyjson_obj_get(item0, "name"));
		t0 = yyjson_get_str(yyjson_obj_get(item0, "type"));
		n1 = yyjson_get_str(yyjson_obj_get(item1, "name"));
		t1 = yyjson_get_str(yyjson_obj_get(item1, "type"));
		CHECK(n0 && strcmp(n0, "brew") == 0);
		CHECK(t0 && strcmp(t0, "brew") == 0);
		CHECK(n1 && strcmp(n1, "nixpkgs") == 0);
		CHECK(t1 && strcmp(t1, "nixpkgs") == 0);

		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

	{
		const char *argv[] = {
			RIME_BIN_PATH, "update", "--json", NULL
		};
		size_t idx;
		size_t max;
		yyjson_val *item;
		bool saw_brew = false;
		bool saw_nix = false;

		CHECK(run_rime(argv, tmp_root, user_root, global_root,
			       home_dir, &out) == 0);
		CHECK(out.exit_code == 0);
		doc = yyjson_read(out.stdout_buf, strlen(out.stdout_buf), 0);
		CHECK(doc != NULL);
		root = yyjson_doc_get_root(doc);
		CHECK(yyjson_is_arr(root));
		CHECK(yyjson_arr_size(root) == 2);

		yyjson_arr_foreach(root, idx, max, item) {
			const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
			const char *status = yyjson_get_str(yyjson_obj_get(item, "status"));
			CHECK(name != NULL);
			CHECK(status && strcmp(status, "up_to_date") == 0);
			if (strcmp(name, "brew") == 0)
				saw_brew = true;
			if (strcmp(name, "nixpkgs") == 0)
				saw_nix = true;
		}
		CHECK(saw_brew);
		CHECK(saw_nix);

		yyjson_doc_free(doc);
		doc = NULL;
		cli_out_free(&out);
	}

out:
	if (doc)
		yyjson_doc_free(doc);
	cli_out_free(&out);
	return ret;
}

int main(void)
{
	int ret = 0;
	char tmp_root[PATH_MAX];

	if (make_temp_root(tmp_root, sizeof(tmp_root)) < 0) {
		fprintf(stderr, "failed to create temp root\n");
		return 1;
	}

	if (test_cli_registry_crud(tmp_root) < 0 ||
	    test_cli_import_and_update(tmp_root) < 0 ||
	    test_cli_install_name_and_path(tmp_root) < 0 ||
	    test_cli_provider_registries(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_cli_registry: all checks passed\n");
	return ret;
}
