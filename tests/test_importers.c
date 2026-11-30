#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "import/nix_ast.h"
#include "core/fs.h"
#include "core/proc.h"
#include "recipe/recipe.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL: %s (%s:%d)\n", \
			#cond, __FILE__, __LINE__); \
		exit(1); \
	} \
} while (0)

static void write_file_str(const char *path, const char *s)
{
	FILE *fp = fopen(path, "wb");

	CHECK(fp != NULL);
	CHECK(fwrite(s, 1, strlen(s), fp) == strlen(s));
	fclose(fp);
}

static void test_brew_cask_import(const char *tmp_dir)
{
	char json_path[512];
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256];
	struct rime_recipe recipe;
	const char *cask_json =
		"{\n"
		"  \"token\": \"firefox\",\n"
		"  \"version\": \"135.0.1\",\n"
		"  \"desc\": \"Web browser\",\n"
		"  \"homepage\": \"https://www.mozilla.org/firefox/\",\n"
		"  \"url\": \"https://download.example.org/Firefox-135.0.1.dmg\",\n"
		"  \"sha256\": \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\n"
		"  \"auto_updates\": true,\n"
		"  \"artifacts\": [\n"
		"    { \"app\": [\"Firefox.app\"] },\n"
		"    { \"zap\": [{ \"trash\": [\"~/Library/Application Support/Firefox\"] }] }\n"
		"  ]\n"
		"}\n";

	snprintf(json_path, sizeof(json_path), "%s/firefox.json", tmp_dir);
	write_file_str(json_path, cask_json);

	assert(rime_import_brew_cask(json_path, &toml, &toml_len,
				     err, sizeof(err)) == 0);
	assert(toml != NULL);
	assert(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	assert(recipe.package.kind == RIME_RECIPE_CASK);
	assert(strcmp(recipe.package.name, "firefox") == 0);
	assert(strcmp(recipe.package.upstream_version, "135.0.1") == 0);
	assert(recipe.u.cask.auto_updates == true);
	assert(recipe.u.cask.install_type == RIME_CASK_APP);
	assert(strcmp(recipe.u.cask.artifact, "Firefox.app") == 0);
	assert(recipe.u.cask.zap.count == 1);

	rime_recipe_free(&recipe);
	free(toml);
}

static void test_brew_formula_import(const char *tmp_dir)
{
	char json_path[512];
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256];
	struct rime_recipe recipe;
	const char *formula_json =
		"{\n"
		"  \"name\": \"jq\",\n"
		"  \"desc\": \"Lightweight JSON processor\",\n"
		"  \"homepage\": \"https://jqlang.github.io/jq/\",\n"
		"  \"license\": \"MIT\",\n"
		"  \"versions\": { \"stable\": \"1.7.1\" },\n"
		"  \"urls\": {\n"
		"    \"stable\": {\n"
		"      \"url\": \"https://github.com/jqlang/jq/releases/download/jq-1.7.1/jq-1.7.1.tar.gz\",\n"
		"      \"checksum\": \"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"\n"
		"    }\n"
		"  },\n"
		"  \"bottle\": { \"stable\": { \"files\": {} } },\n"
		"  \"build_dependencies\": [\"cmake\"],\n"
		"  \"dependencies\": [\"oniguruma\"]\n"
		"}\n";

	snprintf(json_path, sizeof(json_path), "%s/jq.json", tmp_dir);
	write_file_str(json_path, formula_json);

	assert(rime_import_brew_formula(json_path, &toml, &toml_len,
					err, sizeof(err)) == 0);
	assert(toml != NULL);
	assert(strstr(toml, "# TODO(rime-import):") != NULL);
	assert(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	assert(recipe.package.kind == RIME_RECIPE_CLI);
	assert(strcmp(recipe.package.name, "jq") == 0);
	assert(strcmp(recipe.package.upstream_version, "1.7.1") == 0);
	assert(recipe.u.cli.build.preset == RIME_BUILD_CMAKE);
	assert(recipe.u.cli.deps.build.count == 1);
	assert(recipe.u.cli.deps.dynamic.count == 1);
	assert(strcmp(recipe.u.cli.deps.dynamic.items[0], "oniguruma") == 0);

	rime_recipe_free(&recipe);
	free(toml);
}

static void test_nix_ast_import(const char *tmp_dir)
{
	char nix_path[512];
	char out_toml_path[512];
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256];
	struct rime_recipe recipe;
	const char *bat_nix =
		"{ lib, rustPlatform, fetchFromGitHub, cmake, pkg-config, zlib }:\n"
		"rustPlatform.buildRustPackage rec {\n"
		"  pname = \"bat\";\n"
		"  version = \"0.26.1\";\n"
		"  src = fetchFromGitHub {\n"
		"    owner = \"sharkdp\";\n"
		"    repo = \"bat\";\n"
		"    tag = \"v${version}\";\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"  cargoHash = \"sha256-BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB=\";\n"
		"  nativeBuildInputs = [ cmake pkg-config ];\n"
		"  buildInputs = [ zlib ];\n"
		"  postInstall = \"echo done\";\n"
		"  meta = {\n"
		"    description = \"A cat(1) clone with wings\";\n"
		"    homepage = \"https://github.com/sharkdp/bat\";\n"
		"  };\n"
		"}\n";

	snprintf(nix_path, sizeof(nix_path), "%s/package.nix", tmp_dir);
	snprintf(out_toml_path, sizeof(out_toml_path), "%s/bat.toml", tmp_dir);
	write_file_str(nix_path, bat_nix);

	CHECK(rime_import_nix(nix_path, &toml, &toml_len,
			       err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): Nix cargoHash") != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): Nix custom build/install hook") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(recipe.package.kind == RIME_RECIPE_CLI);
	CHECK(strcmp(recipe.package.name, "bat") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "0.26.1") == 0);
	CHECK(strcmp(recipe.source.url,
		      "https://github.com/sharkdp/bat/archive/v0.26.1.tar.gz") == 0);
	CHECK(recipe.u.cli.build.preset == RIME_BUILD_CARGO);
	CHECK(recipe.u.cli.deps.build.count == 2);
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(strcmp(recipe.u.cli.deps.dynamic.items[0], "zlib") == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* Also test CLI `rime import nix <path> -o <out.toml>` */
	{
		const char *argv[] = {
			RIME_BIN_PATH, "import", "nix", nix_path,
			"-o", out_toml_path, NULL
		};
		struct rime_proc_opts opts = {
			.argv = argv,
		};
		struct rime_proc_result res;

		CHECK(rime_proc_run(&opts, &res) == 0);
		CHECK(res.exit_code == 0);
		rime_proc_result_free(&res);
		CHECK(rime_recipe_load_file(out_toml_path, &recipe,
					     err, sizeof(err)) == 0);
		CHECK(strcmp(recipe.package.name, "bat") == 0);
		rime_recipe_free(&recipe);
	}
}

static void test_nix_fixtures(const char *tmp_dir)
{
	char path[512];
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256];
	struct rime_recipe recipe;

	/* 1. jq-package.nix: double ${finalAttrs.version}, outputs=[], lib.optionals, passthru */
	snprintf(path, sizeof(path), "%s/tests/fixtures/jq-package.nix",
		 RIME_SOURCE_DIR);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(strstr(toml, "flake.nix detected") == NULL);
	CHECK(strstr(toml, "# TODO(rime-import): conditional or dynamic dependency") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.package.name, "jq") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "1.7.1") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/jqlang/jq/releases/download/jq-1.7.1/jq-1.7.1.tar.gz") == 0);
	CHECK(recipe.u.cli.deps.dynamic.count >= 1);
	CHECK(strcmp(recipe.u.cli.deps.dynamic.items[0], "oniguruma") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 2. ripgrep-package.nix: buildRustPackage, ++ lib.optionals */
	snprintf(path, sizeof(path), "%s/tests/fixtures/ripgrep-package.nix",
		 RIME_SOURCE_DIR);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): conditional or dynamic dependency") != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): Nix cargoHash") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.package.name, "ripgrep") == 0);
	CHECK(recipe.u.cli.build.preset == RIME_BUILD_CARGO);
	CHECK(recipe.u.cli.deps.build.count >= 1);
	CHECK(strcmp(recipe.u.cli.deps.build.items[0], "installShellFiles") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 3. bat-package.nix */
	snprintf(path, sizeof(path), "%s/tests/fixtures/bat-package.nix",
		 RIME_SOURCE_DIR);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.package.name, "bat") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/sharkdp/bat/archive/v0.26.1.tar.gz") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 4. hello-flake.nix: flake detection + mirror:// TODO */
	snprintf(path, sizeof(path), "%s/tests/fixtures/hello-flake.nix",
		 RIME_SOURCE_DIR);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): flake.nix detected") != NULL);
	CHECK(strstr(toml, "# TODO(rime-import): Nix mirror:// URL") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.package.name, "hello") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "2.12.1") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 5. Truncated / syntax-error Nix must fail */
	snprintf(path, sizeof(path), "%s/broken.nix", tmp_dir);
	write_file_str(path, "{ pname = \"broken\"; version = ");
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) != 0);
	CHECK(toml == NULL);
}

int main(void)
{
	char tmpl[] = "/tmp/rime-test-importers-XXXXXX";
	char *tmp_dir = mkdtemp(tmpl);

	CHECK(tmp_dir != NULL);
	test_brew_cask_import(tmp_dir);
	test_brew_formula_import(tmp_dir);
	test_nix_ast_import(tmp_dir);
	test_nix_fixtures(tmp_dir);
	rime_fs_rm_rf(tmp_dir);
	return 0;
}
