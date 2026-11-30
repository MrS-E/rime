#include "core/fs.h"
#include "core/scope.h"
#include "db/db.h"

#include <errno.h>
#include <limits.h>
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

static int make_temp_root(char *buf, size_t cap)
{
	int ret = 0;
	int n;

	n = snprintf(buf, cap, "/tmp/rime-test-db-XXXXXX");
	if (n < 0 || (size_t)n >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(buf);
out:
	return ret;
}

static struct rime_db_package make_sample_pkg(const char *store_id,
					      const char *name,
					      bool on_req)
{
	struct rime_db_package pkg;

	memset(&pkg, 0, sizeof(pkg));
	pkg.store_id = (char *)store_id;
	pkg.name = (char *)name;
	pkg.upstream_version = "1.0.0";
	pkg.revision = 1;
	pkg.arch = "arm64";
	pkg.macos_sdk = "26.0";
	pkg.input_hash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
	pkg.store_path = (char *)store_id;
	pkg.importer = "manual";
	pkg.origin_ref = "local/test";
	pkg.src_url = "https://example.org/src.tar.gz";
	pkg.src_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
	pkg.installed_on_request = on_req;
	pkg.exposed_bins_json = "[\"bin/hello\"]";
	pkg.installed_at = 1700000000;

	return pkg;
}

static int test_schema_migration(const char *tmp_root)
{
	int ret = 0;
	char db_path[PATH_MAX];
	char future_path[PATH_MAX];
	char legacy_path[PATH_MAX];
	struct rime_db *db = NULL;
	sqlite3 *raw = NULL;
	int ver = -1;

	snprintf(db_path, sizeof(db_path), "%s/mig/var/rime.sqlite", tmp_root);
	CHECK(rime_db_open(&db, db_path, false) == 0);
	CHECK(rime_db_schema_version(db, &ver) == 0);
	CHECK(ver == RIME_DB_SCHEMA_VERSION);
	rime_db_close(db);
	db = NULL;

	/* Re-open is idempotent */
	CHECK(rime_db_open(&db, db_path, false) == 0);
	CHECK(rime_db_schema_version(db, &ver) == 0);
	CHECK(ver == RIME_DB_SCHEMA_VERSION);
	rime_db_close(db);
	db = NULL;

	/* Future user_version must fail with -ENOTSUP */
	snprintf(future_path, sizeof(future_path), "%s/future.sqlite", tmp_root);
	CHECK(sqlite3_open(future_path, &raw) == SQLITE_OK);
	CHECK(sqlite3_exec(raw, "PRAGMA user_version = 999;", NULL, NULL, NULL) == SQLITE_OK);
	sqlite3_close(raw);
	raw = NULL;
	CHECK(rime_db_open(&db, future_path, false) == -ENOTSUP);

	/* Legacy v0 empty DB migrates to v1 */
	snprintf(legacy_path, sizeof(legacy_path), "%s/legacy.sqlite", tmp_root);
	CHECK(sqlite3_open(legacy_path, &raw) == SQLITE_OK);
	CHECK(sqlite3_exec(raw, "PRAGMA user_version = 0;", NULL, NULL, NULL) == SQLITE_OK);
	sqlite3_close(raw);
	raw = NULL;
	CHECK(rime_db_open(&db, legacy_path, false) == 0);
	CHECK(rime_db_schema_version(db, &ver) == 0);
	CHECK(ver == RIME_DB_SCHEMA_VERSION);
out:
	if (raw)
		sqlite3_close(raw);
	rime_db_close(db);
	return ret;
}

static int test_transactions_and_rollback(const char *tmp_root)
{
	int ret = 0;
	char db_path[PATH_MAX];
	struct rime_db *db = NULL;
	struct rime_db *ro = NULL;
	struct rime_db_package pkg;
	struct rime_db_package *list = NULL;
	size_t count = 0;
	struct rime_db_dep bad_dep = {
		.dep_store_id = "dep-1.0-aaaa-arm64",
		.dep_name = "dep",
		.dep_hash = "aaaa",
		.dep_kind = "invalid_kind",
	};

	snprintf(db_path, sizeof(db_path), "%s/tx/rime.sqlite", tmp_root);
	CHECK(rime_db_open(&db, db_path, false) == 0);

	/* Explicit rollback drops inserted package */
	pkg = make_sample_pkg("foo-1.0.0-11111111-arm64", "foo", true);
	CHECK(rime_db_begin(db) == 0);
	CHECK(rime_db_insert_package(db, &pkg, NULL, 0, NULL, 0) == 0);
	CHECK(rime_db_rollback(db) == 0);
	CHECK(rime_db_list_packages(db, &list, &count) == 0);
	CHECK(count == 0);
	rime_db_package_list_free(list, count);
	list = NULL;

	/* Failed dep constraint rolls back the package row atomically */
	CHECK(rime_db_insert_package(db, &pkg, &bad_dep, 1, NULL, 0) == -EINVAL);
	CHECK(rime_db_list_packages(db, &list, &count) == 0);
	CHECK(count == 0);
	rime_db_package_list_free(list, count);
	list = NULL;

	/* Read-only connection blocks mutations */
	CHECK(rime_db_open(&ro, db_path, true) == 0);
	CHECK(rime_db_begin(ro) == -EROFS);
	CHECK(rime_db_insert_package(ro, &pkg, NULL, 0, NULL, 0) == -EROFS);
	CHECK(rime_db_delete_package(ro, pkg.store_id) == -EROFS);
out:
	rime_db_package_list_free(list, count);
	rime_db_close(ro);
	rime_db_close(db);
	return ret;
}

static int test_packages_and_cascade(const char *tmp_root)
{
	int ret = 0;
	char db_path[PATH_MAX];
	struct rime_db *db = NULL;
	struct rime_db_package libfoo;
	struct rime_db_package hello;
	struct rime_db_package got = { 0 };
	struct rime_db_dep *deps = NULL;
	char **sys_deps = NULL;
	size_t n_deps = 0;
	size_t n_sys = 0;
	bool found = false;

	struct rime_db_dep hello_deps[2] = {
		{
			.dep_store_id = "libfoo-1.0.0-11111111-arm64",
			.dep_name = "libfoo",
			.dep_hash = "11111111",
			.dep_kind = "dynamic",
		},
		{
			.dep_store_id = "libbar-1.0.0-22222222-arm64",
			.dep_name = "libbar",
			.dep_hash = "22222222",
			.dep_kind = "static",
		},
	};
	const char *hello_sys[2] = {
		"/usr/lib/libSystem.B.dylib",
		"/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation",
	};

	snprintf(db_path, sizeof(db_path), "%s/pkg/rime.sqlite", tmp_root);
	CHECK(rime_db_open(&db, db_path, false) == 0);

	libfoo = make_sample_pkg("libfoo-1.0.0-11111111-arm64", "libfoo", false);
	libfoo.store_path = "/tmp/store/libfoo-1.0.0-11111111-arm64";
	hello = make_sample_pkg("hello-1.0.0-33333333-arm64", "hello", true);
	hello.store_path = "/tmp/store/hello-1.0.0-33333333-arm64";

	CHECK(rime_db_insert_package(db, &libfoo, NULL, 0, NULL, 0) == 0);
	CHECK(rime_db_insert_package(db, &hello, hello_deps, 2,
				     hello_sys, 2) == 0);

	CHECK(rime_db_get_package(db, hello.store_id, &got, &found) == 0);
	CHECK(found && strcmp(got.name, "hello") == 0);
	CHECK(got.installed_on_request == true);
	rime_db_package_free(&got);

	CHECK(rime_db_get_package_deps(db, hello.store_id, &deps, &n_deps) == 0);
	CHECK(n_deps == 2);
	rime_db_dep_list_free(deps, n_deps);
	deps = NULL;

	CHECK(rime_db_get_package_system_deps(db, hello.store_id,
					      &sys_deps, &n_sys) == 0);
	CHECK(n_sys == 2);
	rime_db_string_list_free(sys_deps, n_sys);
	sys_deps = NULL;

	/* Removing libfoo from packages keeps hello's package_deps edge intact */
	CHECK(rime_db_delete_package(db, libfoo.store_id) == 0);
	CHECK(rime_db_delete_package(db, libfoo.store_id) == -ENOENT);
	CHECK(rime_db_get_package_deps(db, hello.store_id, &deps, &n_deps) == 0);
	CHECK(n_deps == 2);
	rime_db_dep_list_free(deps, n_deps);
	deps = NULL;

	/* Deleting hello cascades its deps and system_deps */
	CHECK(rime_db_delete_package(db, hello.store_id) == 0);
	CHECK(rime_db_get_package_deps(db, hello.store_id, &deps, &n_deps) == 0);
	CHECK(n_deps == 0);
	CHECK(rime_db_get_package_system_deps(db, hello.store_id,
					      &sys_deps, &n_sys) == 0);
	CHECK(n_sys == 0);
out:
	rime_db_package_free(&got);
	rime_db_dep_list_free(deps, n_deps);
	rime_db_string_list_free(sys_deps, n_sys);
	rime_db_close(db);
	return ret;
}

static int test_opposite_scope_and_apps(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	struct rime_paths user_paths;
	struct rime_paths global_paths;
	struct rime_db *user_db = NULL;
	struct rime_db *global_db = NULL;
	struct rime_db *opp = NULL;
	struct rime_db_app conflict = { 0 };
	struct rime_db_app fetched = { 0 };
	struct rime_db_app *apps = NULL;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_apps = 0;
	size_t n_rules = 0;
	bool found = false;

	struct rime_db_app global_app = {
		.token = "firefox",
		.install_type = "app",
		.target_path = "/Applications/Firefox.app",
		.bundle_id = "org.mozilla.firefox",
		.upstream_version = "135.0.1",
		.recorded_bundle_short_version = "135.0.1",
		.recorded_bundle_version = "13525.1",
		.importer = "brew-cask",
		.origin_ref = "homebrew/cask:firefox",
		.src_url = "https://example.org/firefox.dmg",
		.src_sha256 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		.auto_updates = true,
		.installed_at = 1700000100,
	};
	struct rime_db_uninstall_rule ff_rules[2] = {
		{ .rule_kind = "delete", .value = "/Applications/Firefox.app" },
		{ .rule_kind = "zap", .value = "~/Library/Application Support/Firefox" },
	};

	snprintf(user_root, sizeof(user_root), "%s/scoped_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/scoped_global", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);

	CHECK(rime_paths_init(&user_paths, RIME_SCOPE_USER) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);

	/* Missing opposite DB must be treated as empty */
	CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) == 0);
	CHECK(opp == NULL);
	CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
					       "org.mozilla.firefox",
					       &conflict, &found) == 0);
	CHECK(!found);

	/* Direct read_only open on nonexistent path returns -ENOENT */
	CHECK(rime_db_open(&opp, global_paths.db_path, true) == -ENOENT);

	/* Insert Firefox in global DB, then detect from user scope */
	CHECK(rime_db_open(&global_db, global_paths.db_path, false) == 0);
	CHECK(rime_db_insert_app(global_db, &global_app, ff_rules, 2) == 0);

	CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
					       "org.mozilla.firefox",
					       &conflict, &found) == 0);
	CHECK(found);
	CHECK(strcmp(conflict.token, "firefox") == 0);
	CHECK(strcmp(conflict.target_path, "/Applications/Firefox.app") == 0);
	rime_db_app_free(&conflict);

	/* User scope DB stays completely independent */
	CHECK(rime_db_open(&user_db, user_paths.db_path, false) == 0);
	CHECK(rime_db_list_apps(user_db, &apps, &n_apps) == 0);
	CHECK(n_apps == 0);
	rime_db_app_list_free(apps, n_apps);
	apps = NULL;

	/* Query rules & cascade delete on global DB */
	CHECK(rime_db_get_app(global_db, "firefox", &fetched, &found) == 0);
	CHECK(found && fetched.auto_updates);
	rime_db_app_free(&fetched);

	CHECK(rime_db_get_app_uninstall_rules(global_db, "firefox",
					      &rules, &n_rules) == 0);
	CHECK(n_rules == 2);
	rime_db_uninstall_rule_list_free(rules, n_rules);
	rules = NULL;

	CHECK(rime_db_delete_app(global_db, "firefox") == 0);
	CHECK(rime_db_get_app_uninstall_rules(global_db, "firefox",
					      &rules, &n_rules) == 0);
	CHECK(n_rules == 0);
out:
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	rime_db_app_free(&conflict);
	rime_db_app_free(&fetched);
	rime_db_app_list_free(apps, n_apps);
	rime_db_uninstall_rule_list_free(rules, n_rules);
	rime_db_close(opp);
	rime_db_close(user_db);
	rime_db_close(global_db);
	return ret;
}

static int test_opposite_scope_unreadable(const char *tmp_root)
{
	int ret = 0;
	char user_root[PATH_MAX];
	char global_root[PATH_MAX];
	char corrupt_global[PATH_MAX];
	char dir_global[PATH_MAX];
	struct rime_paths global_paths;
	struct rime_db *global_db = NULL;
	struct rime_db *opp = NULL;
	struct rime_db_app conflict = { 0 };
	bool found = false;
	bool chmod_applied = false;
	bool dir_chmod_applied = false;
	char wal_path[PATH_MAX];
	char shm_path[PATH_MAX];
	struct stat st;
	struct rime_db_app global_app = {
		.token = "firefox",
		.install_type = "app",
		.target_path = "/Applications/Firefox.app",
		.bundle_id = "org.mozilla.firefox",
		.upstream_version = "135.0.1",
		.src_url = "https://example.org/firefox.dmg",
		.src_sha256 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
		.installed_at = 1700000100,
	};

	snprintf(user_root, sizeof(user_root), "%s/unreadable_user", tmp_root);
	snprintf(global_root, sizeof(global_root), "%s/unreadable_global", tmp_root);
	CHECK(setenv("RIME_USER_ROOT", user_root, 1) == 0);
	CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);

	CHECK(rime_db_open(&global_db, global_paths.db_path, false) == 0);
	CHECK(rime_db_insert_app(global_db, &global_app, NULL, 0) == 0);
	rime_db_close(global_db);
	global_db = NULL;

	/* Unreadable chmod 000 DB must fail closed for non-root callers */
	if (geteuid() != 0) {
		sqlite3 *wal_raw = NULL;
		char wal_global[PATH_MAX];
		struct rime_paths wal_paths;

		/*
		 * Normal rime DB (DELETE journal mode) leaves no -wal/-shm
		 * sidefiles and must remain readable read-only when var/ is
		 * unwritable (simulating root-owned /opt/rime/var).
		 */
		snprintf(wal_path, sizeof(wal_path), "%s-wal",
			 global_paths.db_path);
		snprintf(shm_path, sizeof(shm_path), "%s-shm",
			 global_paths.db_path);
		CHECK(lstat(wal_path, &st) < 0 && errno == ENOENT);
		CHECK(lstat(shm_path, &st) < 0 && errno == ENOENT);

		CHECK(chmod(global_paths.db_path, 0444) == 0);
		chmod_applied = true;
		CHECK(chmod(global_paths.var_dir, 0555) == 0);
		dir_chmod_applied = true;
		CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) == 0);
		CHECK(opp != NULL);
		rime_db_close(opp);
		opp = NULL;
		CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
						       "org.mozilla.firefox",
						       &conflict, &found) == 0);
		CHECK(found);
		rime_db_app_free(&conflict);
		found = false;
		CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
						       "org.example.Other",
						       &conflict, &found) == 0);
		CHECK(!found);
		CHECK(chmod(global_paths.var_dir, 0755) == 0);
		dir_chmod_applied = false;
		CHECK(chmod(global_paths.db_path, 0644) == 0);
		chmod_applied = false;

		CHECK(chmod(global_paths.db_path, 0000) == 0);
		chmod_applied = true;
		CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) < 0);
		CHECK(opp == NULL);
		CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
						       "org.mozilla.firefox",
						       &conflict, &found) < 0);
		CHECK(!found);
		CHECK(chmod(global_paths.db_path, 0644) == 0);
		chmod_applied = false;

		/*
		 * Legacy WAL DB with absent -wal/-shm sidefiles inside an
		 * unwritable var/ directory must still fail closed with -EACCES.
		 */
		snprintf(wal_global, sizeof(wal_global), "%s/wal_global",
			 tmp_root);
		CHECK(setenv("RIME_GLOBAL_ROOT", wal_global, 1) == 0);
		CHECK(rime_paths_init(&wal_paths, RIME_SCOPE_GLOBAL) == 0);
		CHECK(rime_fs_mkdir_p(wal_paths.var_dir, 0755) == 0);
		CHECK(sqlite3_open(wal_paths.db_path, &wal_raw) == SQLITE_OK);
		CHECK(sqlite3_exec(wal_raw,
				   "PRAGMA journal_mode=WAL;"
				   "CREATE TABLE t(x INT);"
				   "INSERT INTO t VALUES(1);",
				   NULL, NULL, NULL) == SQLITE_OK);
		sqlite3_close(wal_raw);
		wal_raw = NULL;

		snprintf(wal_path, sizeof(wal_path), "%s-wal",
			 wal_paths.db_path);
		snprintf(shm_path, sizeof(shm_path), "%s-shm",
			 wal_paths.db_path);
		(void)unlink(wal_path);
		(void)unlink(shm_path);
		CHECK(lstat(wal_path, &st) < 0 && errno == ENOENT);
		CHECK(lstat(shm_path, &st) < 0 && errno == ENOENT);

		CHECK(chmod(wal_paths.db_path, 0444) == 0);
		CHECK(chmod(wal_paths.var_dir, 0555) == 0);
		CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) == -EACCES);
		CHECK(opp == NULL);
		CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
						       "org.mozilla.firefox",
						       &conflict,
						       &found) == -EACCES);
		CHECK(!found);
		(void)chmod(wal_paths.var_dir, 0755);
		(void)chmod(wal_paths.db_path, 0644);
		CHECK(setenv("RIME_GLOBAL_ROOT", global_root, 1) == 0);
		CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	}

	/* Corrupt non-SQLite DB file must fail closed even as root */
	snprintf(corrupt_global, sizeof(corrupt_global),
		 "%s/corrupt_global", tmp_root);
	CHECK(setenv("RIME_GLOBAL_ROOT", corrupt_global, 1) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(rime_fs_write_file_atomic(global_paths.db_path,
					"not-a-sqlite-db", 15, 0644) == 0);
	CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) < 0);
	CHECK(opp == NULL);
	CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
					       "org.mozilla.firefox",
					       &conflict, &found) < 0);
	CHECK(!found);

	/* Directory at db_path must fail closed with -EISDIR */
	snprintf(dir_global, sizeof(dir_global), "%s/dir_global", tmp_root);
	CHECK(setenv("RIME_GLOBAL_ROOT", dir_global, 1) == 0);
	CHECK(rime_paths_init(&global_paths, RIME_SCOPE_GLOBAL) == 0);
	CHECK(rime_fs_mkdir_p(global_paths.db_path, 0755) == 0);
	CHECK(rime_db_open_opposite(&opp, RIME_SCOPE_USER) == -EISDIR);
	CHECK(opp == NULL);
	CHECK(rime_db_check_opposite_bundle_id(RIME_SCOPE_USER,
					       "org.mozilla.firefox",
					       &conflict, &found) == -EISDIR);
	CHECK(!found);
out:
	if (dir_chmod_applied)
		(void)chmod(global_paths.var_dir, 0755);
	if (chmod_applied)
		(void)chmod(global_paths.db_path, 0644);
	(void)unsetenv("RIME_USER_ROOT");
	(void)unsetenv("RIME_GLOBAL_ROOT");
	rime_db_app_free(&conflict);
	rime_db_close(opp);
	rime_db_close(global_db);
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

	if (test_schema_migration(tmp_root) < 0 ||
	    test_transactions_and_rollback(tmp_root) < 0 ||
	    test_packages_and_cascade(tmp_root) < 0 ||
	    test_opposite_scope_and_apps(tmp_root) < 0 ||
	    test_opposite_scope_unreadable(tmp_root) < 0) {
		ret = 1;
	}

	(void)rime_fs_rm_rf(tmp_root);
	if (ret == 0)
		printf("test_db: all checks passed\n");
out:
	return ret;
}
