#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "import/nix_ast.h"
#include "core/fs.h"
#include "core/proc.h"
#include "recipe/recipe.h"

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

	CHECK(rime_import_brew_cask(json_path, &toml, &toml_len,
				    err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(recipe.package.kind == RIME_RECIPE_CASK);
	CHECK(strcmp(recipe.package.name, "firefox") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "135.0.1") == 0);
	CHECK(recipe.u.cask.auto_updates == true);
	CHECK(recipe.u.cask.install_type == RIME_CASK_APP);
	CHECK(strcmp(recipe.u.cask.artifact, "Firefox.app") == 0);
	CHECK(recipe.u.cask.zap.count == 1);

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

	CHECK(rime_import_brew_formula(json_path, &toml, &toml_len,
				       err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(strstr(toml, "# TODO(rime-import):") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(recipe.package.kind == RIME_RECIPE_CLI);
	CHECK(strcmp(recipe.package.name, "jq") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "1.7.1") == 0);
	CHECK(recipe.u.cli.build.preset == RIME_BUILD_CMAKE);
	CHECK(recipe.u.cli.deps.build.count == 1);
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(strcmp(recipe.u.cli.deps.dynamic.items[0], "oniguruma") == 0);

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
	CHECK(strstr(toml, "# TODO(rime-import): Nix custom phase/hook 'postInstall'") != NULL);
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

static void test_nix_edge_cases(const char *tmp_dir)
{
	char path[512];
	char *toml = NULL;
	size_t toml_len = 0;
	char err[256];
	struct rime_recipe recipe;

	/* 1. Helper derivation in let must not hijack top-level derivation */
	snprintf(path, sizeof(path), "%s/helper.nix", tmp_dir);
	write_file_str(path,
		"{ stdenv, fetchurl }:\n"
		"let\n"
		"  helper = stdenv.mkDerivation {\n"
		"    pname = \"helper\";\n"
		"    version = \"9.9\";\n"
		"    src = fetchurl {\n"
		"      url = \"https://example.org/helper.tar.gz\";\n"
		"      sha256 = \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\";\n"
		"    };\n"
		"  };\n"
		"in\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"main\";\n"
		"  version = \"1.0.0\";\n"
		"  src = fetchurl {\n"
		"    url = \"https://example.org/main-1.0.0.tar.gz\";\n"
		"    sha256 = \"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\";\n"
		"  };\n"
		"  buildInputs = [ helper ];\n"
		"  installPhase = \"cp main $out/bin/\";\n"
		"  configureFlags = [ \"--enable-foo\" ];\n"
		"}\n");
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(strstr(toml, "multiple derivations in file") != NULL);
	CHECK(strstr(toml, "Nix custom phase/hook 'installPhase'") != NULL);
	CHECK(strstr(toml, "Nix build flags 'configureFlags'") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.package.name, "main") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "1.0.0") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://example.org/main-1.0.0.tar.gz") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 2. Unsupported fetcher (fetchgit) must emit TODO under [source] and non-installable URL */
	snprintf(path, sizeof(path), "%s/fetchgit.nix", tmp_dir);
	write_file_str(path,
		"{ stdenv, fetchgit }:\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"bar\";\n"
		"  version = \"0.1.0\";\n"
		"  src = fetchgit {\n"
		"    url = \"https://git.sr.ht/~x/bar\";\n"
		"    rev = \"v0.1.0\";\n"
		"    sha256 = \"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\";\n"
		"  };\n"
		"}\n");
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(strstr(toml, "# TODO(rime-import): unsupported Nix fetcher 'fetchgit'") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strstr(recipe.source.url, "example.invalid") != NULL);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 3. Unresolved interpolation must emit TODO under [source] and non-installable URL */
	snprintf(path, sizeof(path), "%s/interp.nix", tmp_dir);
	write_file_str(path,
		"{ stdenv, fetchurl, lib }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"qux\";\n"
		"  version = \"2.4.1\";\n"
		"  src = fetchurl {\n"
		"    url = \"https://x.org/qux-${lib.versions.majorMinor version}/qux-${version}.tar.xz\";\n"
		"    sha256 = \"dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd\";\n"
		"  };\n"
		"}\n");
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(strstr(toml, "# TODO(rime-import): unresolved Nix string interpolation") != NULL);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strstr(recipe.source.url, "example.invalid") != NULL);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;

	/* 4. Indented string expression ''...'' */
	snprintf(path, sizeof(path), "%s/indented.nix", tmp_dir);
	write_file_str(path,
		"{ stdenv, fetchurl }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"ind\";\n"
		"  version = \"3.0\";\n"
		"  src = fetchurl {\n"
		"    url = ''https://example.org/ind-${version}.tar.gz'';\n"
		"    sha256 = \"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\";\n"
		"  };\n"
		"}\n");
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(toml, &recipe, err, sizeof(err)) == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://example.org/ind-3.0.tar.gz") == 0);
	rime_recipe_free(&recipe);
	free(toml);
	toml = NULL;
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
	test_nix_edge_cases(tmp_dir);
	rime_fs_rm_rf(tmp_dir);
	return 0;
}
