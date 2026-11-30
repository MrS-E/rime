#include "core/fs.h"
#include "recipe/recipe.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

	n = snprintf(buf, cap, "/tmp/rime-test-recipe-XXXXXX");
	if (n < 0 || (size_t)n >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(buf);
out:
	return ret;
}

static int assert_invalid_toml(const char *toml, const char *label)
{
	int ret = 0;
	struct rime_recipe r;
	char err[256];

	memset(&r, 0, sizeof(r));
	memset(err, 0, sizeof(err));

	if (rime_recipe_load_string(toml, &r, err, sizeof(err)) >= 0) {
		fprintf(stderr, "FAIL: expected invalid recipe for '%s'\n",
			label);
		rime_recipe_free(&r);
		ret = -1;
		goto out;
	}
	if (err[0] == '\0') {
		fprintf(stderr, "FAIL: empty error message for '%s'\n", label);
		ret = -1;
	}
out:
	return ret;
}

static int test_cli_roundtrip(const char *tmp_root)
{
	int ret = 0;
	static const char CLI_TOML[] =
		"[package]\n"
		"name = \"bat\"\n"
		"kind = \"cli\"\n"
		"upstream_version = \"0.26.1\"\n"
		"revision = 2\n"
		"license = \"MIT OR Apache-2.0\"\n"
		"description = \"Cat\\u0001 clone with wings\"\n"
		"homepage = \"https://github.com/sharkdp/bat\"\n"
		"\n"
		"[source]\n"
		"url = \"https://github.com/sharkdp/bat/archive/v0.26.1.tar.gz\"\n"
		"sha256 = \"0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF\"\n"
		"importer = \"nixpkgs\"\n"
		"origin_ref = \"NixOS/nixpkgs@nixos-26.05:pkgs/by-name/ba/bat/package.nix\"\n"
		"\n"
		"[deps]\n"
		"build = [\"rust\"]\n"
		"static = [\"zlib\", \"oniguruma\"]\n"
		"dynamic = [\"libgit2\"]\n"
		"\n"
		"[build]\n"
		"preset = \"cargo\"\n"
		"flags = [\"--locked\", \"--offline\"]\n"
		"pre_build = \"export FOO=\\\"bar\\\\baz\\\"\\necho ok\\t1\"\n"
		"install = \"install -m 755 target/release/bat \\\"$RIME_PREFIX/bin/bat\\\"\"\n"
		"\n"
		"[outputs]\n"
		"bins = [\"bin/bat\"]\n";

	struct rime_recipe r1;
	struct rime_recipe r2;
	struct rime_recipe r3;
	char *ser1 = NULL;
	char *ser2 = NULL;
	size_t len1 = 0;
	size_t len2 = 0;
	char err[256];
	char file_path[PATH_MAX];

	memset(&r1, 0, sizeof(r1));
	memset(&r2, 0, sizeof(r2));
	memset(&r3, 0, sizeof(r3));

	CHECK(rime_recipe_load_string(CLI_TOML, &r1, err, sizeof(err)) == 0);
	CHECK(strcmp(r1.package.name, "bat") == 0);
	CHECK(r1.package.kind == RIME_RECIPE_CLI);
	CHECK(strcmp(r1.package.upstream_version, "0.26.1") == 0);
	CHECK(r1.package.revision == 2);
	CHECK(strcmp(r1.package.license, "MIT OR Apache-2.0") == 0);
	CHECK(r1.package.description[3] == '\001');
	CHECK(strcmp(r1.source.sha256,
		     "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") == 0);
	CHECK(r1.u.cli.deps.build.count == 1);
	CHECK(r1.u.cli.deps.static_deps.count == 2);
	CHECK(r1.u.cli.deps.dynamic.count == 1);
	CHECK(r1.u.cli.build.preset == RIME_BUILD_CARGO);
	CHECK(r1.u.cli.build.flags.count == 2);
	CHECK(strstr(r1.u.cli.build.pre_build, "\t1") != NULL);
	CHECK(r1.u.cli.outputs.bins.count == 1);

	CHECK(rime_recipe_serialize(&r1, &ser1, &len1, err, sizeof(err)) == 0);
	CHECK(strstr(ser1, "description = \"Cat\\u0001 clone with wings\"") != NULL);
	CHECK(len1 == strlen(ser1));
	CHECK(rime_recipe_load_string(ser1, &r2, err, sizeof(err)) == 0);
	CHECK(rime_recipe_serialize(&r2, &ser2, &len2, err, sizeof(err)) == 0);
	CHECK(len1 == len2 && strcmp(ser1, ser2) == 0);

	CHECK(strcmp(r2.u.cli.build.pre_build, r1.u.cli.build.pre_build) == 0);
	CHECK(strcmp(r2.u.cli.build.install, r1.u.cli.build.install) == 0);

	snprintf(file_path, sizeof(file_path), "%s/bat.toml", tmp_root);
	CHECK(rime_recipe_write_file(file_path, &r2, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_file(file_path, &r3, err, sizeof(err)) == 0);
	CHECK(strcmp(r3.package.name, "bat") == 0);
	CHECK(strcmp(r3.u.cli.deps.static_deps.items[1], "oniguruma") == 0);
out:
	free(ser1);
	free(ser2);
	rime_recipe_free(&r1);
	rime_recipe_free(&r2);
	rime_recipe_free(&r3);
	return ret;
}

static int test_cask_roundtrip(void)
{
	int ret = 0;
	static const char APP_TOML[] =
		"[package]\n"
		"name = \"firefox\"\n"
		"kind = \"cask\"\n"
		"upstream_version = \"135.0.1\"\n"
		"\n"
		"[source]\n"
		"url = \"https://download-installer.cdn.mozilla.net/firefox.dmg\"\n"
		"sha256 = \"abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789\"\n"
		"importer = \"brew-cask\"\n"
		"origin_ref = \"homebrew/cask:firefox\"\n"
		"\n"
		"[cask]\n"
		"install_type = \"app\"\n"
		"artifact = \"Firefox.app\"\n"
		"auto_updates = true\n"
		"binaries = [\"Contents/MacOS/firefox\"]\n"
		"zap = [\"~/Library/Application Support/Firefox\"]\n";

	static const char PKG_TOML[] =
		"[package]\n"
		"name = \"temurin\"\n"
		"kind = \"cask\"\n"
		"upstream_version = \"21.0.5\"\n"
		"\n"
		"[source]\n"
		"url = \"https://example.org/temurin.pkg\"\n"
		"sha256 = \"1111111111111111111111111111111111111111111111111111111111111111\"\n"
		"\n"
		"[cask]\n"
		"install_type = \"pkg\"\n"
		"artifact = \"OpenJDK21U.pkg\"\n"
		"\n"
		"[cask.uninstall]\n"
		"pkgutil = [\"net.temurin.21.jdk\"]\n"
		"delete = [\"/Library/Java/JavaVirtualMachines/temurin-21.jdk\"]\n";

	struct rime_recipe r1;
	struct rime_recipe r2;
	struct rime_recipe p1;
	struct rime_recipe p2;
	char *ser1 = NULL;
	char *ser2 = NULL;
	char *pser1 = NULL;
	char *pser2 = NULL;
	char err[256];

	memset(&r1, 0, sizeof(r1));
	memset(&r2, 0, sizeof(r2));
	memset(&p1, 0, sizeof(p1));
	memset(&p2, 0, sizeof(p2));

	CHECK(rime_recipe_load_string(APP_TOML, &r1, err, sizeof(err)) == 0);
	CHECK(r1.package.kind == RIME_RECIPE_CASK);
	CHECK(r1.package.revision == 1);
	CHECK(r1.u.cask.install_type == RIME_CASK_APP);
	CHECK(r1.u.cask.auto_updates == true);
	CHECK(r1.u.cask.binaries.count == 1);
	CHECK(r1.u.cask.zap.count == 1);

	CHECK(rime_recipe_serialize(&r1, &ser1, NULL, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(ser1, &r2, err, sizeof(err)) == 0);
	CHECK(rime_recipe_serialize(&r2, &ser2, NULL, err, sizeof(err)) == 0);
	CHECK(strcmp(ser1, ser2) == 0);

	CHECK(rime_recipe_load_string(PKG_TOML, &p1, err, sizeof(err)) == 0);
	CHECK(p1.u.cask.install_type == RIME_CASK_PKG);
	CHECK(p1.u.cask.pkgutil_ids.count == 1);
	CHECK(p1.u.cask.delete_paths.count == 1);

	CHECK(rime_recipe_serialize(&p1, &pser1, NULL, err, sizeof(err)) == 0);
	CHECK(rime_recipe_load_string(pser1, &p2, err, sizeof(err)) == 0);
	CHECK(rime_recipe_serialize(&p2, &pser2, NULL, err, sizeof(err)) == 0);
	CHECK(strcmp(pser1, pser2) == 0);
out:
	free(ser1);
	free(ser2);
	free(pser1);
	free(pser2);
	rime_recipe_free(&r1);
	rime_recipe_free(&r2);
	rime_recipe_free(&p1);
	rime_recipe_free(&p2);
	return ret;
}

static int test_invalid_recipes(const char *tmp_root)
{
	int ret = 0;
	char nul_path[PATH_MAX];
	char err[256];
	struct rime_recipe r;
	static const char NUL_DATA[] = "[package]\nname = \"a\"\0";

	memset(&r, 0, sizeof(r));

	/* Syntax error */
	CHECK(assert_invalid_toml("[package\nname = \"bad\"\n", "syntax") == 0);

	/* Missing required tables */
	CHECK(assert_invalid_toml("[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n", "missing source") == 0);
	CHECK(assert_invalid_toml("[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n", "missing build") == 0);

	/* Unknown top-level key and unknown nested key */
	CHECK(assert_invalid_toml("foo = 1\n", "top-level scalar") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\nextra=\"x\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n",
		"unknown key in package") == 0);

	/* Wrong field types */
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\nrevision=\"1\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n",
		"string revision") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\nflags=[1, 2]\n",
		"int array flags") == 0);

	/* Bad name, version, url, sha256 */
	CHECK(assert_invalid_toml(
		"[package]\nname=\"../evil\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n",
		"traversal name") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0/2\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n",
		"slash in version") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"ftp://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n",
		"ftp url") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"deadbeef\"\n"
		"[build]\npreset=\"make\"\n",
		"short sha256") == 0);

	/* Cross-kind rejection */
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n"
		"[cask]\ninstall_type=\"app\"\nartifact=\"A.app\"\n",
		"cli with cask") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cask\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.dmg\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[deps]\nstatic=[\"zlib\"]\n"
		"[cask]\ninstall_type=\"app\"\nartifact=\"A.app\"\n",
		"cask with deps") == 0);

	/* Custom preset requires build/install; path traversal in bins; duplicate dep */
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"custom\"\n",
		"empty custom build") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[build]\npreset=\"make\"\n"
		"[outputs]\nbins=[\"../bin/a\"]\n",
		"bin traversal") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cli\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.tgz\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[deps]\nstatic=[\"zlib\", \"zlib\"]\n"
		"[build]\npreset=\"make\"\n",
		"duplicate dep") == 0);

	/* Cask validation */
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cask\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.dmg\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[cask]\ninstall_type=\"app\"\nartifact=\"A.pkg\"\n",
		"app suffix mismatch") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cask\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.dmg\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[cask]\ninstall_type=\"app\"\nartifact=\"A.app\"\npkgutil_ids=[\"org.a.pkg\"]\n",
		"pkgutil on app") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cask\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.pkg\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[cask]\ninstall_type=\"pkg\"\nartifact=\"A.pkg\"\npkgutil_ids=[\"org.a.pkg\"]\n"
		"[cask.uninstall]\npkgutil=[\"org.a.pkg\"]\n",
		"duplicate cask uninstall pkgutil") == 0);
	CHECK(assert_invalid_toml(
		"[package]\nname=\"a\"\nkind=\"cask\"\nupstream_version=\"1.0\"\n"
		"[source]\nurl=\"https://e.com/a.pkg\"\nsha256=\"0000000000000000000000000000000000000000000000000000000000000000\"\n"
		"[cask]\ninstall_type=\"pkg\"\nartifact=\"A.pkg\"\ndelete=[\"/Library/A\"]\n"
		"[cask.uninstall]\ndelete=[\"/Library/A\"]\n",
		"duplicate cask uninstall delete") == 0);

	/* Embedded NUL byte in file */
	snprintf(nul_path, sizeof(nul_path), "%s/nul.toml", tmp_root);
	CHECK(rime_fs_write_file_atomic(nul_path, NUL_DATA,
					sizeof(NUL_DATA) - 1, 0644) == 0);
	CHECK(rime_recipe_load_file(nul_path, &r, err, sizeof(err)) < 0);
out:
	rime_recipe_free(&r);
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

	if (test_cli_roundtrip(tmp_root) < 0 ||
	    test_cask_roundtrip() < 0 ||
	    test_invalid_recipes(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_recipe: all checks passed\n");
out:
	return ret;
}
