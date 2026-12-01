#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "core/proc.h"
#include "recipe/recipe.h"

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

static int import_cask_fixture(const char *name, char **toml, size_t *len,
			       char *err, size_t err_cap)
{
	char path[PATH_MAX];
	int ret;

	ret = fixture_path(path, sizeof(path), name);
	if (ret == 0)
		ret = rime_import_brew_cask(path, toml, len, err, err_cap);
	return ret;
}

static int import_formula_fixture(const char *name, char **toml, size_t *len,
				  char *err, size_t err_cap)
{
	char path[PATH_MAX];
	int ret;

	ret = fixture_path(path, sizeof(path), name);
	if (ret == 0)
		ret = rime_import_brew_formula(path, toml, len, err, err_cap);
	return ret;
}

static size_t count_occurrences(const char *hay, const char *needle)
{
	size_t count = 0;
	size_t len = strlen(needle);
	const char *p = hay;

	while ((p = strstr(p, needle)) != NULL) {
		count++;
		p += len;
	}
	return count;
}

static int test_visual_studio_code_cask(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("visual-studio-code-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "$APPDIR/") == NULL);
	CHECK(strstr(toml, "is an alias") == NULL);
	CHECK(strstr(toml, "sha256 was missing") == NULL);
	CHECK(strstr(toml,
		     "sha256 = \"5a6d11ecf8bed45860f81379bc55d1551e561c37076cb4ab8e2c562b3017e183\"") != NULL);
	CHECK(strstr(toml, "review uninstall quit/launchctl/script") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.package.kind == RIME_RECIPE_CASK);
	CHECK(strcmp(recipe.package.name, "visual-studio-code") == 0);
	CHECK(recipe.u.cask.install_type == RIME_CASK_APP);
	CHECK(strcmp(recipe.u.cask.artifact, "Visual Studio Code.app") == 0);
	CHECK(recipe.u.cask.binaries.count == 2);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/Resources/app/bin/code") == 0);
	CHECK(strcmp(recipe.u.cask.binaries.items[1],
		     "Contents/Resources/app/bin/code-tunnel") == 0);
	CHECK(recipe.u.cask.zap.count == 8);
	for (size_t i = 0; i < recipe.u.cask.zap.count; i++)
		CHECK(strpbrk(recipe.u.cask.zap.items[i], "*?[") == NULL);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_no_check_cask_placeholder(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	char *source;
	char *todo;
	char *url;

	CHECK(import_cask_fixture("google-chrome-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml,
		     "sha256 = \"0000000000000000000000000000000000000000000000000000000000000000\"") != NULL);
	source = strstr(toml, "[source]\n");
	CHECK(source != NULL);
	todo = strstr(source, "sha256 was missing or 'no_check'");
	url = strstr(source, "url = ");
	CHECK(todo != NULL && url != NULL && todo < url);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.package.kind == RIME_RECIPE_CASK);
	CHECK(strcmp(recipe.source.sha256,
		     "0000000000000000000000000000000000000000000000000000000000000000") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_macvim_binary_dedupe(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("macvim-app-cask.json", &toml, &toml_len,
				  err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(count_occurrences(toml, "is an alias the recipe format cannot express") == 12);
	CHECK(strstr(toml, "binary target '$HOMEBREW_PREFIX/bin/mvim'") == NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.binaries.count == 1);
	CHECK(strcmp(recipe.u.cask.binaries.items[0], "Contents/bin/mvim") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_wezterm_nested_artifact(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("wezterm-cask.json", &toml, &toml_len,
				  err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "outside the selected app artifact") == NULL);
	CHECK(strstr(toml, "is an alias") == NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(strcmp(recipe.u.cask.artifact,
		     "WezTerm-macos-20240203-110809-5046fc22/WezTerm.app") == 0);
	CHECK(recipe.u.cask.binaries.count == 4);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/MacOS/wezterm") == 0);
	CHECK(strcmp(recipe.u.cask.binaries.items[3],
		     "Contents/MacOS/strip-ansi-escapes") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_docker_desktop_targets(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("docker-desktop-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(count_occurrences(toml, "is an alias the recipe format cannot express") == 2);
	CHECK(strstr(toml, "'/usr/local/bin/kubectl.docker' for") != NULL);
	CHECK(strstr(toml, "cli-plugins/docker-compose") != NULL);
	CHECK(strstr(toml, "docker-credential-desktop' for") == NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(strcmp(recipe.u.cask.artifact, "Docker.app") == 0);
	CHECK(recipe.u.cask.binaries.count == 3);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/Resources/bin/docker-credential-desktop") == 0);
	CHECK(strcmp(recipe.u.cask.binaries.items[1],
		     "Contents/Resources/bin/docker-credential-osxkeychain") == 0);
	CHECK(strcmp(recipe.u.cask.binaries.items[2],
		     "Contents/Resources/bin/docker") == 0);
	CHECK(recipe.u.cask.delete_paths.count > 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_alacritty_terminfo_skip(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("alacritty-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, ".terminfo") != NULL);
	CHECK(strstr(toml, "is an alias the recipe format cannot express") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.install_type == RIME_CASK_APP);
	CHECK(strcmp(recipe.u.cask.artifact, "Alacritty.app") == 0);
	CHECK(recipe.u.cask.binaries.count == 1);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/MacOS/alacritty") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_zed_alias_skip(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("zed-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "'$HOMEBREW_PREFIX/bin/zed' for") != NULL);
	CHECK(strstr(toml, "is an alias the recipe format cannot express") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.install_type == RIME_CASK_APP);
	CHECK(strcmp(recipe.u.cask.artifact, "Zed.app") == 0);
	CHECK(recipe.u.cask.binaries.count == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_wireshark_app_preference(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("wireshark-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "ignored secondary pkg artifact 'Install ChmodBPF.pkg'") != NULL);
	CHECK(strstr(toml, "ignored secondary pkg artifact 'Add Wireshark to the system path.pkg'") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.install_type == RIME_CASK_APP);
	CHECK(strcmp(recipe.u.cask.artifact, "Wireshark.app") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_binary_basename_collision(void)
{
	int ret = 0;
	char tmpl[] = "/tmp/rime_coll_XXXXXX.json";
	int fd = -1;
	FILE *fp = NULL;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	const char *json =
		"{\n"
		"  \"token\": \"colltest\",\n"
		"  \"version\": \"1.0.0\",\n"
		"  \"url\": \"https://example.invalid/coll.dmg\",\n"
		"  \"sha256\": \"no_check\",\n"
		"  \"artifacts\": [\n"
		"    { \"app\": [\"Coll.app\"] },\n"
		"    { \"binary\": [\"$APPDIR/Coll.app/Contents/MacOS/tool\"] },\n"
		"    { \"binary\": [\"$APPDIR/Coll.app/Contents/Resources/tool\"] },\n"
		"    { \"binary\": [\"$APPDIR/Coll.app/Contents/Helpers/tool\", { \"target\": \"/opt/homebrew/bin/tool\" }] }\n"
		"  ]\n"
		"}\n";

	fd = mkstemps(tmpl, 5);
	CHECK(fd >= 0);
	fp = fdopen(fd, "w");
	CHECK(fp != NULL);
	fd = -1;
	CHECK(fputs(json, fp) >= 0);
	CHECK(fclose(fp) == 0);
	fp = NULL;

	CHECK(rime_import_brew_cask(tmpl, &toml, &toml_len,
				    err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "skipped binary 'Contents/Resources/tool' colliding on basename 'tool'") != NULL);
	CHECK(strstr(toml, "skipped binary 'Contents/Helpers/tool' colliding on basename 'tool'") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.binaries.count == 1);
	CHECK(strcmp(recipe.u.cask.binaries.items[0],
		     "Contents/MacOS/tool") == 0);

out:
	if (fp)
		fclose(fp);
	if (fd >= 0)
		close(fd);
	unlink(tmpl);
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_pkg_binary_todo(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("pkg-binary-cask.json", &toml, &toml_len,
				  err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml, "binary stanzas are ignored for pkg casks") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.u.cask.install_type == RIME_CASK_PKG);
	CHECK(recipe.u.cask.binaries.count == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_firefox_at_name(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_cask_fixture("firefox_developer-edition-cask.json", &toml,
				  &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml,
		     "normalized Homebrew cask name 'firefox@developer-edition' -> 'firefox-developer-edition'") != NULL);
	CHECK(strstr(toml, "origin_ref = \"homebrew/cask:firefox@developer-edition\"") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(strcmp(recipe.package.name, "firefox-developer-edition") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_formula_normalization(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;

	CHECK(import_formula_fixture("openssl-3-formula.json", &toml,
				     &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	CHECK(strstr(toml,
		     "normalized Homebrew name 'openssl@3' -> 'openssl-3'") != NULL);
	CHECK(strstr(toml, "bottle.tar.gz") == NULL);
	CHECK(strstr(toml, "sha256 was missing") == NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	recipe_loaded = true;
	CHECK(recipe.package.kind == RIME_RECIPE_CLI);
	CHECK(strcmp(recipe.package.name, "openssl-3") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "3.5.9") == 0);
	CHECK(recipe.u.cli.deps.build.count == 0);
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(strcmp(recipe.u.cli.deps.dynamic.items[0], "ca-certificates") == 0);

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_git_formula_checksum_todo(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	char *source;
	char *git_todo;
	char *url;

	CHECK(import_formula_fixture("git-formula.json", &toml, &toml_len,
				     err, sizeof(err)) == 0);
	CHECK(toml != NULL && toml_len == strlen(toml));
	source = strstr(toml, "[source]\n");
	CHECK(source != NULL);
	git_todo = strstr(source, "TODO(rime-import): source uses git");
	url = strstr(source, "url = ");
	CHECK(git_todo != NULL && url != NULL && git_todo < url);
	CHECK(strstr(git_todo, "v1.2.0") != NULL);
	CHECK(strstr(toml,
		     "normalized dynamic dep 'openssl@3' -> 'openssl-3'") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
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

static int test_all_fixtures_round_trip(void)
{
	int ret = 0;
	char err[256] = { 0 };
	char *toml = NULL;
	size_t toml_len = 0;
	struct rime_recipe recipe;
	bool recipe_loaded = false;
	static const char *const casks[] = {
		"visual-studio-code-cask.json",
		"google-chrome-cask.json",
		"macvim-app-cask.json",
		"wezterm-cask.json",
		"docker-desktop-cask.json",
		"firefox_developer-edition-cask.json",
		"pkg-binary-cask.json",
	};
	static const char *const formulae[] = {
		"openssl-3-formula.json",
		"git-formula.json",
	};
	size_t i;

	for (i = 0; i < sizeof(casks) / sizeof(casks[0]); i++) {
		CHECK(import_cask_fixture(casks[i], &toml, &toml_len,
					  err, sizeof(err)) == 0);
		CHECK(rime_recipe_load_string(toml, &recipe, err,
					      sizeof(err)) == 0);
		recipe_loaded = true;
		CHECK(recipe.package.kind == RIME_RECIPE_CASK);
		rime_recipe_free(&recipe);
		recipe_loaded = false;
		free(toml);
		toml = NULL;
	}
	for (i = 0; i < sizeof(formulae) / sizeof(formulae[0]); i++) {
		CHECK(import_formula_fixture(formulae[i], &toml, &toml_len,
					     err, sizeof(err)) == 0);
		CHECK(rime_recipe_load_string(toml, &recipe, err,
					      sizeof(err)) == 0);
		recipe_loaded = true;
		CHECK(recipe.package.kind == RIME_RECIPE_CLI);
		rime_recipe_free(&recipe);
		recipe_loaded = false;
		free(toml);
		toml = NULL;
	}

out:
	if (recipe_loaded)
		rime_recipe_free(&recipe);
	free(toml);
	return ret;
}

static int test_invalid_tokens_and_paths(void)
{
	int ret = 0;
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256] = { 0 };
	char longtok[201];

	memset(longtok, 'a', sizeof(longtok) - 1);
	longtok[sizeof(longtok) - 1] = '\0';

	ret = rime_import_brew_cask("../not-a-token", &toml, &toml_len,
				    err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew cask token") != NULL);

	err[0] = '\0';
	ret = rime_import_brew_formula("../not-a-token", &toml, &toml_len,
				       err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew formula token") != NULL);

	err[0] = '\0';
	ret = rime_import_brew_formula(".", &toml, &toml_len,
				       err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew formula token") != NULL);

	err[0] = '\0';
	ret = rime_import_brew_formula(longtok, &toml, &toml_len,
				       err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew formula token") != NULL);

	err[0] = '\0';
	ret = rime_import_brew_cask(longtok, &toml, &toml_len,
				    err, sizeof(err));
	CHECK(ret == -EINVAL);
	CHECK(strstr(err, "invalid Homebrew cask token") != NULL);

	err[0] = '\0';
	ret = rime_import_brew_cask("/nonexistent-rime-dir/missing.json",
				    &toml, &toml_len, err, sizeof(err));
	CHECK(ret == -ENOENT);
	CHECK(strstr(err, "JSON file not found") != NULL);
	ret = 0;

out:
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

	if (test_visual_studio_code_cask() != 0)
		ret = 1;
	if (test_no_check_cask_placeholder() != 0)
		ret = 1;
	if (test_macvim_binary_dedupe() != 0)
		ret = 1;
	if (test_wezterm_nested_artifact() != 0)
		ret = 1;
	if (test_docker_desktop_targets() != 0)
		ret = 1;
	if (test_alacritty_terminfo_skip() != 0)
		ret = 1;
	if (test_zed_alias_skip() != 0)
		ret = 1;
	if (test_wireshark_app_preference() != 0)
		ret = 1;
	if (test_binary_basename_collision() != 0)
		ret = 1;
	if (test_pkg_binary_todo() != 0)
		ret = 1;
	if (test_firefox_at_name() != 0)
		ret = 1;
	if (test_formula_normalization() != 0)
		ret = 1;
	if (test_git_formula_checksum_todo() != 0)
		ret = 1;
	if (test_all_fixtures_round_trip() != 0)
		ret = 1;
	if (test_invalid_tokens_and_paths() != 0)
		ret = 1;
	if (test_import_help() != 0)
		ret = 1;
	return ret;
}
