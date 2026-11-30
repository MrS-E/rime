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

#define PLACEHOLDER_SHA \
	"0000000000000000000000000000000000000000000000000000000000000000"
#define PLACEHOLDER_URL \
	"https://example.invalid/rime-import-placeholder.tar.gz"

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
		      "https://github.com/sharkdp/bat/archive/refs/tags/v0.26.1.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(strstr(toml, "fetchFromGitHub hash is a NAR hash") != NULL);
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


#define HELLO_SHA \
	"8d99142afd92576f30b0cd7cb42a8dc6809998bc5d607d88761f512e26c7db20"

/* Import Nix text, check it parses back strictly, return the TOML text */
static char *import_nix_text(const char *tmp_dir, const char *name,
			     const char *text, struct rime_recipe *recipe)
{
	char path[512];
	char err[256];
	char *toml = NULL;
	size_t toml_len = 0;

	snprintf(path, sizeof(path), "%s/%s", tmp_dir, name);
	write_file_str(path, text);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL && strlen(toml) == toml_len);
	CHECK(rime_recipe_load_string(toml, recipe, err, sizeof(err)) == 0);
	return toml;
}

static char *import_nix_fixture(const char *name, struct rime_recipe *recipe)
{
	char path[512];
	char err[256];
	char *toml = NULL;
	size_t toml_len = 0;

	snprintf(path, sizeof(path), "%s/tests/fixtures/%s", RIME_SOURCE_DIR,
		 name);
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) == 0);
	CHECK(toml != NULL);
	CHECK(rime_recipe_load_string(toml, recipe, err, sizeof(err)) == 0);
	return toml;
}

/* A [source] TODO must sit between "[source]" and "url =" */
static int source_todo_has(const char *toml, const char *needle)
{
	const char *sec = strstr(toml, "[source]\n");
	const char *url = sec ? strstr(sec, "\nurl = ") : NULL;
	const char *hit = sec ? strstr(sec, needle) : NULL;

	return sec && url && hit && hit < url;
}

static int list_has(const struct rime_str_list *list, const char *val)
{
	size_t i;
	int found = 0;

	for (i = 0; i < list->count; i++) {
		if (strcmp(list->items[i], val) == 0)
			found = 1;
	}
	return found;
}

static void test_nix_fixtures(const char *tmp_dir)
{
	char path[512];
	char err[256];
	char *toml;
	size_t toml_len = 0;
	struct rime_recipe recipe;

	/* real nixpkgs jq: fetchurl + finalAttrs + SRI flat hash */
	toml = import_nix_fixture("jq-package.nix", &recipe);
	CHECK(strstr(toml, "flake.nix detected") == NULL);
	CHECK(strcmp(recipe.package.name, "jq") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "1.8.2") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/jqlang/jq/releases/download/jq-1.8.2/jq-1.8.2.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256,
		     "71b8d6e8f5fe81f6c6d0d110e3892251f6ce76ed095abd315e26e6e1193af3af") == 0);
	CHECK(strcmp(recipe.package.description,
		     "Lightweight and flexible command-line JSON processor") == 0);
	CHECK(recipe.u.cli.build.preset == RIME_BUILD_MAKE);
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "oniguruma"));
	CHECK(recipe.u.cli.deps.build.count == 1);
	CHECK(list_has(&recipe.u.cli.deps.build, "bison"));
	CHECK(recipe.u.cli.outputs.bins.count == 1);
	CHECK(strcmp(recipe.u.cli.outputs.bins.items[0], "bin/jq") == 0);
	CHECK(strstr(toml, "Nix patches list requires manual porting") != NULL);
	CHECK(strstr(toml, "phase/hook 'postPatch'") != NULL);
	CHECK(strstr(toml, "phase/hook 'preConfigure'") != NULL);
	CHECK(strstr(toml, "build flags 'configureFlags'") != NULL);
	CHECK(strstr(toml, "'lib.optionals onigurumaSupport [ oniguruma ]' imported unconditionally") != NULL);
	CHECK(strstr(toml, "setup hook 'autoreconfHook'") != NULL);
	CHECK(strstr(toml, "guessed outputs.bins") == NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* real nixpkgs ripgrep: fetchFromGitHub tag = finalAttrs.version */
	toml = import_nix_fixture("ripgrep-package.nix", &recipe);
	CHECK(strcmp(recipe.package.name, "ripgrep") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "16.0.0") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/BurntSushi/ripgrep/archive/refs/tags/16.0.0.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(source_todo_has(toml, "fetchFromGitHub hash is a NAR hash"));
	CHECK(recipe.u.cli.build.preset == RIME_BUILD_CARGO);
	CHECK(recipe.u.cli.deps.build.count == 1);
	CHECK(list_has(&recipe.u.cli.deps.build, "pkg-config"));
	CHECK(recipe.u.cli.deps.dynamic.count == 2);
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "pcre2"));
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "rust-jemalloc-sys"));
	CHECK(strcmp(recipe.u.cli.outputs.bins.items[0], "bin/rg") == 0);
	CHECK(strstr(toml, "Nix cargoHash") != NULL);
	CHECK(strstr(toml, "setup hook 'writableTmpDirAsHomeHook'") != NULL);
	CHECK(strstr(toml, "setup hook 'installShellFiles'") != NULL);
	CHECK(strstr(toml, "'lib.optional withPCRE2 pcre2' imported unconditionally") != NULL);
	CHECK(strstr(toml, "phase/hook 'postFixup'") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* real nixpkgs bat: tag = "v${finalAttrs.version}", wrapProgram */
	toml = import_nix_fixture("bat-package.nix", &recipe);
	CHECK(strcmp(recipe.package.name, "bat") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "0.27.0") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/sharkdp/bat/archive/refs/tags/v0.27.0.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(recipe.u.cli.deps.build.count == 1);
	CHECK(list_has(&recipe.u.cli.deps.build, "pkg-config"));
	CHECK(recipe.u.cli.deps.dynamic.count == 1);
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "oniguruma"));
	CHECK(strstr(toml, "setup hook 'makeWrapper'") != NULL);
	CHECK(strstr(toml, "phase/hook 'postInstall'") != NULL);
	CHECK(strstr(toml, "phase/hook 'postFixup'") != NULL);
	CHECK(strstr(toml, "build flags 'checkFlags'") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* minimal flake with mirror:// source */
	toml = import_nix_fixture("hello-flake.nix", &recipe);
	CHECK(strstr(toml, "flake.nix detected") != NULL);
	CHECK(source_todo_has(toml, "Nix mirror:// URL"));
	CHECK(strcmp(recipe.package.name, "hello") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "2.12.1") == 0);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* truncated Nix must fail instead of emitting a fake recipe */
	snprintf(path, sizeof(path), "%s/broken.nix", tmp_dir);
	write_file_str(path, "{ pname = \"broken\"; version = ");
	toml = NULL;
	CHECK(rime_import_nix(path, &toml, &toml_len, err, sizeof(err)) != 0);
	CHECK(toml == NULL);
}

static void test_nix_source_shapes(const char *tmp_dir)
{
	struct rime_recipe recipe;
	char *toml;

	/* inherit pname version from let bindings */
	toml = import_nix_text(tmp_dir, "inherit.nix",
		"{ stdenv, fetchurl }:\n"
		"let\n"
		"  pname = \"hello\";\n"
		"  version = \"2.12.1\";\n"
		"in\n"
		"stdenv.mkDerivation {\n"
		"  inherit pname version;\n"
		"  src = fetchurl {\n"
		"    url = \"https://ftp.gnu.org/gnu/hello/${pname}-${version}.tar.gz\";\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.package.name, "hello") == 0);
	CHECK(strcmp(recipe.package.upstream_version, "2.12.1") == 0);
	CHECK(strcmp(recipe.source.url,
		     "https://ftp.gnu.org/gnu/hello/hello-2.12.1.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256, HELLO_SHA) == 0);
	CHECK(strstr(toml, "[source]\n# TODO") == NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* unknown pname/version must never leak placeholders into the URL */
	toml = import_nix_text(tmp_dir, "noname.nix",
		"{ stdenv, fetchurl, pname, version }:\n"
		"stdenv.mkDerivation {\n"
		"  inherit pname version;\n"
		"  src = fetchurl {\n"
		"    url = \"https://ftp.gnu.org/gnu/hello/${pname}-${version}.tar.gz\";\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(strstr(toml, "unnamed-nix-pkg-0.0.0") == NULL);
	CHECK(source_todo_has(toml, "unresolved Nix string interpolation"));
	CHECK(source_todo_has(toml, "fetcher argument 'url' needs a concrete value"));
	CHECK(strstr(toml, "set [package].name") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* GitLab with a custom domain uses that host */
	toml = import_nix_text(tmp_dir, "gitlab.nix",
		"{ stdenv, fetchFromGitLab }:\n"
		"stdenv.mkDerivation (finalAttrs: {\n"
		"  pname = \"gnome-foo\"; version = \"1.0\";\n"
		"  src = fetchFromGitLab {\n"
		"    domain = \"gitlab.gnome.org\"; owner = \"GNOME\"; repo = \"foo\";\n"
		"    rev = finalAttrs.version; hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"})\n", &recipe);
	CHECK(strcmp(recipe.source.url,
		     "https://gitlab.gnome.org/GNOME/foo/-/archive/1.0/foo-1.0.tar.gz") == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(source_todo_has(toml, "fetchFromGitLab hash is a NAR hash"));
	rime_recipe_free(&recipe);
	free(toml);

	/* GitLab group: path layout not derivable -> placeholder */
	toml = import_nix_text(tmp_dir, "gitlab-group.nix",
		"{ stdenv, fetchFromGitLab }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"grp\"; version = \"1.0\";\n"
		"  src = fetchFromGitLab {\n"
		"    group = \"sub\"; owner = \"o\"; repo = \"r\"; rev = version;\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(source_todo_has(toml, "fetcher option 'group'"));
	rime_recipe_free(&recipe);
	free(toml);

	/* non-literal rev must not fall back to the version */
	toml = import_nix_text(tmp_dir, "ghrev.nix",
		"{ stdenv, fetchFromGitHub, commit }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"ghx\"; version = \"1.0\";\n"
		"  src = fetchFromGitHub {\n"
		"    owner = \"o\"; repo = \"r\"; rev = builtins.substring 0 7 commit;\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(source_todo_has(toml, "fetcher argument 'rev' needs a concrete value"));
	CHECK(strstr(toml, "archive/1.0") == NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* non-literal tag must not fall back to the derivation version */
	toml = import_nix_text(tmp_dir, "ghtag.nix",
		"{ stdenv, fetchFromGitHub }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"ght\"; version = \"1.0\";\n"
		"  src = fetchFromGitHub {\n"
		"    owner = \"o\"; repo = \"r\"; tag = builtins.getEnv \"TAG\";\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(source_todo_has(toml, "fetcher argument 'tag' needs a concrete value"));
	CHECK(strstr(toml, "archive/1.0") == NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* dynamic fetchurl URL must not be emitted as if it were usable */
	toml = import_nix_text(tmp_dir, "url-expr.nix",
		"{ stdenv, fetchurl }:\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"urlx\"; version = \"1.0\";\n"
		"  src = fetchurl {\n"
		"    url = builtins.getEnv \"URL\";\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(source_todo_has(toml, "fetcher argument 'url' needs a concrete value"));
	CHECK(strstr(toml, "https://example.org") == NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* rev taken from a let binding is resolved */
	toml = import_nix_text(tmp_dir, "ghlet.nix",
		"{ stdenv, fetchFromGitHub }:\n"
		"let commit = \"abc123\"; in\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"ghl\"; version = \"1.0\";\n"
		"  src = fetchFromGitHub {\n"
		"    owner = \"o\"; repo = \"r\"; rev = commit;\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url,
		     "https://github.com/o/r/archive/abc123.tar.gz") == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* tree-altering fetcher options -> placeholder */
	toml = import_nix_text(tmp_dir, "submodules.nix",
		"{ stdenv, fetchFromGitHub }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"sm\"; version = \"1.0\";\n"
		"  src = fetchFromGitHub {\n"
		"    owner = \"o\"; repo = \"r\"; tag = \"v${version}\"; fetchSubmodules = true;\n"
		"    hash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(source_todo_has(toml, "fetcher option 'fetchSubmodules'"));
	rime_recipe_free(&recipe);
	free(toml);

	/* fetchzip keeps URL but never trusts its NAR hash */
	toml = import_nix_text(tmp_dir, "zip.nix",
		"{ stdenv, fetchzip }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"z\"; version = \"2.0\";\n"
		"  src = fetchzip {\n"
		"    url = \"https://example.org/z-${version}.zip\";\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url, "https://example.org/z-2.0.zip") == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	CHECK(source_todo_has(toml, "fetchzip hash is a NAR hash"));
	rime_recipe_free(&recipe);
	free(toml);

	/* unsupported fetcher */
	toml = import_nix_text(tmp_dir, "fetchgit.nix",
		"{ stdenv, fetchgit }:\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"g\"; version = \"1.0\";\n"
		"  src = fetchgit { url = \"https://example.org/g.git\"; rev = \"abc\"; hash = \"\"; };\n"
		"}\n", &recipe);
	CHECK(source_todo_has(toml, "unsupported Nix fetcher 'fetchgit'"));
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* unresolved helper function in the URL */
	toml = import_nix_text(tmp_dir, "interp.nix",
		"{ stdenv, fetchurl, lib }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"i\"; version = \"1.2.3\";\n"
		"  src = fetchurl {\n"
		"    url = \"https://example.org/${lib.versions.majorMinor version}/i-${version}.tar.gz\";\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(source_todo_has(toml, "unresolved Nix string interpolation"));
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* indented strings resolve like regular strings */
	toml = import_nix_text(tmp_dir, "indented.nix",
		"{ stdenv, fetchurl }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"ind\"; version = \"3.0\";\n"
		"  src = fetchurl {\n"
		"    url = ''https://example.org/ind-${version}.tar.gz'';\n"
		"    sha256 = \"" HELLO_SHA "\";\n"
		"  };\n"
		"  installPhase = ''\n    make install\n  '';\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.source.url,
		     "https://example.org/ind-3.0.tar.gz") == 0);
	CHECK(strstr(toml, "phase/hook 'installPhase'") != NULL);
	rime_recipe_free(&recipe);
	free(toml);
}

static void test_nix_builder_shapes(const char *tmp_dir)
{
	struct rime_recipe recipe;
	char *toml;

	/* helper derivation in let must not win over the result */
	toml = import_nix_text(tmp_dir, "helper.nix",
		"{ stdenv, fetchurl }:\n"
		"let\n"
		"  helper = stdenv.mkDerivation {\n"
		"    pname = \"helper\"; version = \"9.9\";\n"
		"    src = fetchurl { url = \"https://example.org/helper.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"  };\n"
		"in\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"main\"; version = \"1.0\";\n"
		"  src = fetchurl { url = \"https://example.org/main-1.0.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"  buildInputs = [ helper ];\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.package.name, "main") == 0);
	CHECK(strcmp(recipe.source.url, "https://example.org/main-1.0.tar.gz") == 0);
	CHECK(strstr(toml, "multiple derivations in file") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* callPackage is not a derivation builder */
	toml = import_nix_text(tmp_dir, "notdrv.nix",
		"{ callPackage, fetchurl }:\n"
		"callPackage ./other.nix {\n"
		"  pname = \"x\"; version = \"1.0\";\n"
		"  src = fetchurl { url = \"https://example.org/x-1.0.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"}\n", &recipe);
	CHECK(source_todo_has(toml, "not a recognized derivation builder"));
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.package.name, "unnamed-nix-pkg") == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* Go builder: no preset, vendorHash flagged */
	toml = import_nix_text(tmp_dir, "gomod.nix",
		"{ buildGoModule, fetchurl }:\n"
		"buildGoModule rec {\n"
		"  pname = \"gotool\"; version = \"1.0\";\n"
		"  src = fetchurl { url = \"https://example.org/gotool-${version}.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"  vendorHash = \"sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\";\n"
		"}\n", &recipe);
	CHECK(strstr(toml, "Go builder 'buildGoModule' has no rime preset") != NULL);
	CHECK(strstr(toml, "Nix vendorHash") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* Python builder flagged */
	toml = import_nix_text(tmp_dir, "py.nix",
		"{ python3Packages, fetchurl }:\n"
		"python3Packages.buildPythonApplication rec {\n"
		"  pname = \"pytool\"; version = \"1.0\";\n"
		"  src = fetchurl { url = \"https://example.org/pytool-${version}.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"  propagatedBuildInputs = [ python3Packages.requests ];\n"
		"}\n", &recipe);
	CHECK(strstr(toml, "Python builder 'python3Packages.buildPythonApplication'") != NULL);
	CHECK(strstr(toml, "selector 'python3Packages.requests'") != NULL);
	CHECK(recipe.u.cli.deps.dynamic.count == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* multi-segment selectors are skipped with a TODO */
	toml = import_nix_text(tmp_dir, "selectors.nix",
		"{ stdenv, fetchurl, darwin, zlib, pkgs }:\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"sel\"; version = \"1.0\";\n"
		"  src = fetchurl { url = \"https://example.org/sel-${version}.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"  buildInputs = [ darwin.apple_sdk.frameworks.Security stdenv.cc.cc.lib zlib pkgs.openssl ];\n"
		"  meta.mainProgram = \"sel\";\n"
		"}\n", &recipe);
	CHECK(strstr(toml, "selector 'darwin.apple_sdk.frameworks.Security'") != NULL);
	CHECK(strstr(toml, "selector 'stdenv.cc.cc.lib'") != NULL);
	CHECK(recipe.u.cli.deps.dynamic.count == 2);
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "zlib"));
	CHECK(list_has(&recipe.u.cli.deps.dynamic, "openssl"));
	CHECK(!list_has(&recipe.u.cli.deps.dynamic, "Security"));
	CHECK(!list_has(&recipe.u.cli.deps.dynamic, "lib"));
	rime_recipe_free(&recipe);
	free(toml);

	/* Nested top-level lets resolve to the innermost binding. */
	toml = import_nix_text(tmp_dir, "nested-let-shadow.nix",
		"{ stdenv, fetchurl }:\n"
		"let version = \"1\"; in\n"
		"let version = \"2\"; in\n"
		"stdenv.mkDerivation {\n"
		"  pname = \"shadow\";\n"
		"  inherit version;\n"
		"  src = fetchurl { url = \"https://example.org/x-${version}.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.package.upstream_version, "2") == 0);
	CHECK(strcmp(recipe.source.url, "https://example.org/x-2.tar.gz") == 0);
	rime_recipe_free(&recipe);
	free(toml);

	/* let shadowing in source - should be blocked */
	toml = import_nix_text(tmp_dir, "let-shadow.nix",
		"{ stdenv, fetchurl }:\n"
		"let version = \"1\"; in\n"
		"stdenv.mkDerivation rec {\n"
		"  pname = \"shadow\";\n"
		"  version = \"2\";\n"
		"  src = let version = \"3\"; in fetchurl { url = \"https://example.org/shadow-${version}.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"}\n", &recipe);
	CHECK(strstr(toml, "Nix src expression contains 'let'") != NULL);
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	CHECK(strcmp(recipe.source.sha256, PLACEHOLDER_SHA) == 0);
	rime_recipe_free(&recipe);
	free(toml);
}

static void test_nix_flake_shapes(const char *tmp_dir)
{
	struct rime_recipe recipe;
	char *toml;

	/* devShell listed before packages must not be selected */
	toml = import_nix_text(tmp_dir, "devshell-flake.nix",
		"{\n"
		"  inputs.nixpkgs.url = \"github:NixOS/nixpkgs\";\n"
		"  outputs = { self, nixpkgs }: let pkgs = nixpkgs.legacyPackages.aarch64-darwin; in {\n"
		"    devShells.aarch64-darwin.default = pkgs.mkShell { buildInputs = [ pkgs.go ]; };\n"
		"    packages.aarch64-darwin.default = pkgs.stdenv.mkDerivation {\n"
		"      pname = \"real\"; version = \"1.0\";\n"
		"      src = pkgs.fetchurl { url = \"https://example.org/real-1.0.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"    };\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.package.name, "real") == 0);
	CHECK(strcmp(recipe.source.url, "https://example.org/real-1.0.tar.gz") == 0);
	CHECK(recipe.u.cli.deps.dynamic.count == 0);
	CHECK(strstr(toml, "devShells") == NULL);
	CHECK(strstr(toml, "flake.nix detected") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* several packages: prefer aarch64-darwin, then default */
	toml = import_nix_text(tmp_dir, "multi-flake.nix",
		"{\n"
		"  inputs = { nixpkgs.url = \"github:NixOS/nixpkgs\"; };\n"
		"  outputs = { self, nixpkgs }: {\n"
		"    packages.x86_64-linux.default = nixpkgs.legacyPackages.x86_64-linux.stdenv.mkDerivation {\n"
		"      pname = \"linux\"; version = \"1.0\";\n"
		"      src = nixpkgs.fetchurl { url = \"https://example.org/linux.tar.gz\"; sha256 = \"" HELLO_SHA "\"; };\n"
		"    };\n"
		"    packages.aarch64-darwin = {\n"
		"      extra = nixpkgs.stdenv.mkDerivation { pname = \"extra\"; version = \"1.0\";\n"
		"        src = nixpkgs.fetchurl { url = \"https://example.org/extra.tar.gz\"; sha256 = \"" HELLO_SHA "\"; }; };\n"
		"      default = nixpkgs.stdenv.mkDerivation { pname = \"mac\"; version = \"2.0\";\n"
		"        src = nixpkgs.fetchurl { url = \"https://example.org/mac-2.0.tar.gz\"; sha256 = \"" HELLO_SHA "\"; }; };\n"
		"    };\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strcmp(recipe.package.name, "mac") == 0);
	CHECK(strcmp(recipe.source.url, "https://example.org/mac-2.0.tar.gz") == 0);
	CHECK(strstr(toml, "multiple package outputs; imported 'packages.aarch64-darwin.default'") != NULL);
	rime_recipe_free(&recipe);
	free(toml);

	/* computed packages output cannot be traversed */
	toml = import_nix_text(tmp_dir, "forall-flake.nix",
		"{\n"
		"  inputs.nixpkgs.url = \"github:NixOS/nixpkgs\";\n"
		"  outputs = { self, nixpkgs }: {\n"
		"    packages = nixpkgs.lib.genAttrs [ \"aarch64-darwin\" ] (system: {\n"
		"      default = nixpkgs.legacyPackages.${system}.hello;\n"
		"    });\n"
		"  };\n"
		"}\n", &recipe);
	CHECK(strstr(toml, "flake output 'packages' is computed") != NULL);
	CHECK(source_todo_has(toml, "could not locate a top-level derivation call"));
	CHECK(strcmp(recipe.source.url, PLACEHOLDER_URL) == 0);
	rime_recipe_free(&recipe);
	free(toml);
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
	test_nix_source_shapes(tmp_dir);
	test_nix_builder_shapes(tmp_dir);
	test_nix_flake_shapes(tmp_dir);
	rime_fs_rm_rf(tmp_dir);
	return 0;
}
