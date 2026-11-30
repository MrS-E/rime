#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "core/proc.h"
#include "recipe/recipe.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", \
			__FILE__, __LINE__, #cond); \
		ret = -1; \
		goto out; \
	} \
} while (0)

static int fixture_path(char *path, size_t cap, const char *name)
{
	int ret = 0;
	int n;

	n = snprintf(path, cap, "%s/tests/fixtures/%s", RIME_SOURCE_DIR,
		     name);
	if (n < 0 || (size_t)n >= cap)
		ret = -ENAMETOOLONG;
	return ret;
}

static int test_real_cask_fixture(void)
{
	int ret = 0;
	char path[PATH_MAX];
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	char *source;
	char *checksum_todo;
	char *url;

	CHECK(fixture_path(path, sizeof(path),
			   "visual-studio-code-cask.json") == 0);
	CHECK(rime_import_brew_cask(path, &toml, &toml_len,
				    err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml,
		     "sha256 = \"0000000000000000000000000000000000000000000000000000000000000000\"") != NULL);
	CHECK(strstr(toml, "$APPDIR/") == NULL);
	CHECK(strstr(toml, "Contents/Resources/app/bin/code") != NULL);
	CHECK(strstr(toml,
		     "binary target '$HOMEBREW_PREFIX/bin/code-insiders'") != NULL);
	source = strstr(toml, "[source]\n");
	CHECK(source != NULL);
	checksum_todo = strstr(source, "TODO(rime-import): sha256 was missing");
	url = strstr(source, "url = ");
	CHECK(checksum_todo != NULL && url != NULL && checksum_todo < url);
	CHECK(rime_recipe_load_string(toml, &recipe,
				      err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.package.kind == RIME_RECIPE_CASK);
	CHECK(strcmp(recipe.package.name, "visual-studio-code") == 0);
	CHECK(recipe.u.cask.binaries.count == 1);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/Resources/app/bin/code") == 0);
	CHECK(recipe.u.cask.zap.count == 1);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_formula_normalization(void)
{
	int ret = 0;
	char path[PATH_MAX];
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(fixture_path(path, sizeof(path), "openssl-3-formula.json") == 0);
	CHECK(rime_import_brew_formula(path, &toml, &toml_len,
				       err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml,
		     "normalized Homebrew name 'openssl@3' -> 'openssl-3'") != NULL);
	CHECK(strstr(toml,
		     "normalized build dep 'python@3.13' -> 'python-3.13'") != NULL);
	CHECK(strstr(toml, "openssl-3.bottle.tar.gz") == NULL);
	CHECK(rime_recipe_load_string(toml, &recipe,
				      err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.package.kind == RIME_RECIPE_CLI);
	CHECK(strcmp(recipe.package.name, "openssl-3") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "3.5.0") == 0);
	CHECK(recipe.u.cli.deps.build.count == 2);
	CHECK(strcmp(recipe.u.cli.deps.build.items[1], "python-3.13") == 0);
	CHECK(recipe.u.cli.deps.dynamic.count == 2);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_invalid_tokens(void)
{
	int ret = 0;
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256] = { 0 };

	ret = rime_import_brew_cask("../not-a-token", &toml, &toml_len,
				    err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew cask token") != NULL);
	free(toml);
	toml = NULL;
	err[0] = '\0';
	ret = rime_import_brew_formula("../not-a-token", &toml, &toml_len,
				       err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew formula token") != NULL);
	ret = 0;

out:
	free(toml);
	return ret;
}

static int test_git_formula_checksum_todo(void)
{
	int ret = 0;
	char path[PATH_MAX];
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	char *source;
	char *git_todo;
	char *url;

	CHECK(fixture_path(path, sizeof(path), "git-formula.json") == 0);
	CHECK(rime_import_brew_formula(path, &toml, &toml_len,
				       err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	source = strstr(toml, "[source]\n");
	CHECK(source != NULL);
	git_todo = strstr(source, "TODO(rime-import): source uses git");
	url = strstr(source, "url = ");
	CHECK(git_todo != NULL && url != NULL && git_todo < url);
	CHECK(strstr(git_todo, "v1.2.0") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe,
				      err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(strcmp(recipe.source.sha256,
		     "0000000000000000000000000000000000000000000000000000000000000000") == 0);
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(strcmp(recipe.u.cli.deps.dynamic.items[0], "openssl-3") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_import_help(void)
{
	int ret = 0;
	const char *const argv[] = {
		RIME_BIN_PATH, "import", "--help", NULL
	};
	struct rime_proc_opts opts = { 0 };
	struct rime_proc_result result = { 0 };

	opts.argv = argv;
	CHECK(rime_proc_run(&opts, &result) == 0);
	CHECK(result.exit_code == 0);
	CHECK(strstr(result.stdout_buf,
		     "Usage: rime import <brew-cask|brew-formula|nix>") != NULL);
	CHECK(strstr(result.stdout_buf, "Review all TODO comments") != NULL);

out:
	rime_proc_result_free(&result);
	return ret;
}

int main(void)
{
	int ret = 0;

	if (test_real_cask_fixture() != 0)
		ret = 1;
	if (test_formula_normalization() != 0)
		ret = 1;
	if (test_git_formula_checksum_todo() != 0)
		ret = 1;
	if (test_invalid_tokens() != 0)
		ret = 1;
	if (test_import_help() != 0)
		ret = 1;
	return ret;
}