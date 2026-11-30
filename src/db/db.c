#include "db/db.h"
#include "core/fs.h"

#include <errno.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct rime_db {
	sqlite3 *conn;
	bool read_only;
};

static const char SCHEMA_V1_SQL[] =
	"CREATE TABLE IF NOT EXISTS packages ("
	"  store_id             TEXT PRIMARY KEY,"
	"  name                 TEXT NOT NULL,"
	"  upstream_version     TEXT NOT NULL,"
	"  revision             INTEGER NOT NULL DEFAULT 1,"
	"  arch                 TEXT NOT NULL,"
	"  macos_sdk            TEXT NOT NULL,"
	"  input_hash           TEXT NOT NULL,"
	"  store_path           TEXT NOT NULL UNIQUE,"
	"  importer             TEXT,"
	"  origin_ref           TEXT,"
	"  src_url              TEXT NOT NULL,"
	"  src_sha256           TEXT NOT NULL,"
	"  installed_on_request INTEGER NOT NULL,"
	"  exposed_bins_json    TEXT NOT NULL,"
	"  installed_at         INTEGER NOT NULL"
	");"
	"CREATE TABLE IF NOT EXISTS package_deps ("
	"  store_id      TEXT NOT NULL REFERENCES packages(store_id) ON DELETE CASCADE,"
	"  dep_store_id  TEXT NOT NULL,"
	"  dep_name      TEXT NOT NULL,"
	"  dep_hash      TEXT NOT NULL,"
	"  dep_kind      TEXT NOT NULL CHECK (dep_kind IN ('dynamic', 'static', 'build')),"
	"  PRIMARY KEY (store_id, dep_store_id, dep_kind)"
	");"
	"CREATE TABLE IF NOT EXISTS package_system_deps ("
	"  store_id  TEXT NOT NULL REFERENCES packages(store_id) ON DELETE CASCADE,"
	"  lib_path  TEXT NOT NULL,"
	"  PRIMARY KEY (store_id, lib_path)"
	");"
	"CREATE TABLE IF NOT EXISTS apps ("
	"  token                         TEXT PRIMARY KEY,"
	"  install_type                  TEXT NOT NULL CHECK (install_type IN ('app', 'pkg')),"
	"  target_path                   TEXT NOT NULL,"
	"  bundle_id                     TEXT,"
	"  upstream_version              TEXT NOT NULL,"
	"  recorded_bundle_short_version TEXT,"
	"  recorded_bundle_version       TEXT,"
	"  importer                      TEXT,"
	"  origin_ref                    TEXT,"
	"  src_url                       TEXT NOT NULL,"
	"  src_sha256                    TEXT NOT NULL,"
	"  auto_updates                  INTEGER NOT NULL DEFAULT 0,"
	"  installed_at                  INTEGER NOT NULL"
	");"
	"CREATE TABLE IF NOT EXISTS app_uninstall_rules ("
	"  id        INTEGER PRIMARY KEY AUTOINCREMENT,"
	"  token     TEXT NOT NULL REFERENCES apps(token) ON DELETE CASCADE,"
	"  rule_kind TEXT NOT NULL CHECK (rule_kind IN ('pkgutil', 'delete', 'zap', 'binary')),"
	"  value     TEXT NOT NULL"
	");"
	"CREATE INDEX IF NOT EXISTS idx_packages_name ON packages(name);"
	"CREATE INDEX IF NOT EXISTS idx_package_deps_dep_id ON package_deps(dep_store_id);"
	"CREATE INDEX IF NOT EXISTS idx_apps_bundle_id ON apps(bundle_id);"
	"CREATE INDEX IF NOT EXISTS idx_app_rules_token ON app_uninstall_rules(token);";

static int map_sqlite_err(sqlite3 *conn, int rc)
{
	int ext = conn ? sqlite3_extended_errcode(conn) : rc;
	int ret = -EIO;

	switch (rc) {
	case SQLITE_OK:
	case SQLITE_ROW:
	case SQLITE_DONE:
		ret = 0;
		break;
	case SQLITE_NOMEM:
		ret = -ENOMEM;
		break;
	case SQLITE_BUSY:
	case SQLITE_LOCKED:
		ret = -EBUSY;
		break;
	case SQLITE_READONLY:
		ret = -EROFS;
		break;
	case SQLITE_CONSTRAINT:
		if (ext == SQLITE_CONSTRAINT_UNIQUE ||
		    ext == SQLITE_CONSTRAINT_PRIMARYKEY)
			ret = -EEXIST;
		else
			ret = -EINVAL;
		break;
	case SQLITE_PERM:
		ret = -EACCES;
		break;
	case SQLITE_CANTOPEN:
		if (ext == SQLITE_CANTOPEN_ISDIR) {
			ret = -EISDIR;
		} else {
			int syserr = conn ? sqlite3_system_errno(conn) : 0;

			if (syserr == EACCES || syserr == EPERM)
				ret = -EACCES;
			else if (syserr == EROFS)
				ret = -EROFS;
			else
				ret = -EIO;
		}
		break;
	default:
		ret = -EIO;
		break;
	}

	return ret;
}

static int exec_sql_do(struct rime_db *db, const char *sql)
{
	int ret = 0;
	char *errmsg = NULL;
	int rc;

	rc = sqlite3_exec(db->conn, sql, NULL, NULL, &errmsg);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		sqlite3_free(errmsg);
	}

	return ret;
}

static int bind_opt_text(sqlite3_stmt *stmt, int idx, const char *val)
{
	int rc;

	if (val)
		rc = sqlite3_bind_text(stmt, idx, val, -1, SQLITE_TRANSIENT);
	else
		rc = sqlite3_bind_null(stmt, idx);

	return rc == SQLITE_OK ? 0 : -EINVAL;
}

static int dup_col_text(sqlite3_stmt *stmt, int col, char **out)
{
	int ret = 0;
	const unsigned char *txt;

	if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
		*out = NULL;
		goto out;
	}

	txt = sqlite3_column_text(stmt, col);
	*out = strdup(txt ? (const char *)txt : "");
	if (!*out)
		ret = -ENOMEM;
out:
	return ret;
}

static int read_package_row_do(sqlite3_stmt *stmt, struct rime_db_package *pkg)
{
	int ret = 0;

	memset(pkg, 0, sizeof(*pkg));

	ret = dup_col_text(stmt, 0, &pkg->store_id);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 1, &pkg->name);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 2, &pkg->upstream_version);
	if (ret < 0)
		goto out_err;
	pkg->revision = sqlite3_column_int(stmt, 3);
	ret = dup_col_text(stmt, 4, &pkg->arch);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 5, &pkg->macos_sdk);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 6, &pkg->input_hash);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 7, &pkg->store_path);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 8, &pkg->importer);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 9, &pkg->origin_ref);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 10, &pkg->src_url);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 11, &pkg->src_sha256);
	if (ret < 0)
		goto out_err;
	pkg->installed_on_request = sqlite3_column_int(stmt, 12) != 0;
	ret = dup_col_text(stmt, 13, &pkg->exposed_bins_json);
	if (ret < 0)
		goto out_err;
	pkg->installed_at = sqlite3_column_int64(stmt, 14);
	goto out;

out_err:
	rime_db_package_free(pkg);
out:
	return ret;
}

static int read_app_row_do(sqlite3_stmt *stmt, struct rime_db_app *app)
{
	int ret = 0;

	memset(app, 0, sizeof(*app));

	ret = dup_col_text(stmt, 0, &app->token);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 1, &app->install_type);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 2, &app->target_path);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 3, &app->bundle_id);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 4, &app->upstream_version);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 5, &app->recorded_bundle_short_version);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 6, &app->recorded_bundle_version);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 7, &app->importer);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 8, &app->origin_ref);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 9, &app->src_url);
	if (ret < 0)
		goto out_err;
	ret = dup_col_text(stmt, 10, &app->src_sha256);
	if (ret < 0)
		goto out_err;
	app->auto_updates = sqlite3_column_int(stmt, 11) != 0;
	app->installed_at = sqlite3_column_int64(stmt, 12);
	goto out;

out_err:
	rime_db_app_free(app);
out:
	return ret;
}

static int db_migrate_do(struct rime_db *db)
{
	int ret = 0;
	int ver = 0;
	bool in_tx = false;

	ret = rime_db_schema_version(db, &ver);
	if (ret < 0)
		goto out;

	if (ver > RIME_DB_SCHEMA_VERSION) {
		ret = -ENOTSUP;
		goto out;
	}

	if (ver == RIME_DB_SCHEMA_VERSION)
		goto out;

	ret = rime_db_begin(db);
	if (ret < 0)
		goto out;
	in_tx = true;

	if (ver < 1) {
		ret = exec_sql_do(db, SCHEMA_V1_SQL);
		if (ret < 0)
			goto out_rb;

		ret = exec_sql_do(db, "PRAGMA user_version = 1;");
		if (ret < 0)
			goto out_rb;
	}

	ret = rime_db_commit(db);
	in_tx = false;
	goto out;

out_rb:
	if (in_tx)
		(void)rime_db_rollback(db);
out:
	return ret;
}

int rime_db_open(struct rime_db **out, const char *db_path, bool read_only)
{
	int ret = 0;
	struct rime_db *db = NULL;
	int flags;
	int rc;

	if (!out || !db_path || db_path[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	*out = NULL;

	if (read_only) {
		struct stat st;

		if (lstat(db_path, &st) < 0) {
			ret = -errno;
			goto out;
		}
		if (stat(db_path, &st) < 0) {
			ret = -errno;
			goto out;
		}
		if (S_ISDIR(st.st_mode)) {
			ret = -EISDIR;
			goto out;
		}
		if (access(db_path, R_OK) != 0) {
			ret = -errno;
			goto out;
		}
		flags = SQLITE_OPEN_READONLY;
	} else {
		ret = rime_fs_mkdir_parent(db_path, 0755);
		if (ret < 0)
			goto out;
		flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
	}

	db = calloc(1, sizeof(*db));
	if (!db) {
		ret = -ENOMEM;
		goto out;
	}
	db->read_only = read_only;

	rc = sqlite3_open_v2(db_path, &db->conn, flags, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out_close;
	}

	(void)sqlite3_busy_timeout(db->conn, 5000);

	ret = exec_sql_do(db, "PRAGMA foreign_keys = ON;");
	if (ret < 0)
		goto out_close;

	if (read_only) {
		ret = exec_sql_do(db, "SELECT 1 FROM sqlite_master LIMIT 1;");
		if (ret < 0) {
			if (ret == -EIO) {
				char parent[PATH_MAX];
				const char *slash = strrchr(db_path, '/');

				if (slash && slash > db_path &&
				    (size_t)(slash - db_path) < sizeof(parent)) {
					memcpy(parent, db_path,
					       (size_t)(slash - db_path));
					parent[slash - db_path] = '\0';
					if ((access(parent, W_OK) != 0 ||
					     access(db_path, W_OK) != 0) &&
					    (errno == EACCES || errno == EPERM))
						ret = -EACCES;
				}
			}
			goto out_close;
		}
	} else {
		ret = exec_sql_do(db, "PRAGMA journal_mode = DELETE;");
		if (ret < 0)
			goto out_close;

		ret = db_migrate_do(db);
		if (ret < 0)
			goto out_close;
	}

	*out = db;
	db = NULL;

out_close:
	if (db)
		rime_db_close(db);
out:
	return ret;
}

int rime_db_open_opposite(struct rime_db **out, enum rime_scope active_scope)
{
	int ret = 0;
	struct rime_paths opp_paths;
	enum rime_scope opp_scope;
	struct stat st;

	if (!out) {
		ret = -EINVAL;
		goto out;
	}

	*out = NULL;
	opp_scope = rime_scope_opposite(active_scope);

	ret = rime_paths_init(&opp_paths, opp_scope);
	if (ret < 0)
		goto out;

	if (lstat(opp_paths.db_path, &st) < 0) {
		if (errno == ENOENT) {
			*out = NULL;
			ret = 0;
		} else {
			ret = -errno;
		}
		goto out;
	}

	ret = rime_db_open(out, opp_paths.db_path, true);
out:
	return ret;
}

void rime_db_close(struct rime_db *db)
{
	if (!db)
		goto out;

	if (db->conn)
		(void)sqlite3_close_v2(db->conn);

	free(db);
out:
	return;
}

int rime_db_schema_version(struct rime_db *db, int *out_version)
{
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !out_version) {
		ret = -EINVAL;
		goto out;
	}

	*out_version = 0;
	rc = sqlite3_prepare_v2(db->conn, "PRAGMA user_version;", -1,
				&stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW)
		*out_version = sqlite3_column_int(stmt, 0);
	else
		ret = map_sqlite_err(db->conn, rc);

	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_begin(struct rime_db *db)
{
	int ret = 0;

	if (!db) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	ret = exec_sql_do(db, "BEGIN IMMEDIATE;");
out:
	return ret;
}

int rime_db_commit(struct rime_db *db)
{
	int ret = 0;

	if (!db) {
		ret = -EINVAL;
		goto out;
	}

	ret = exec_sql_do(db, "COMMIT;");
out:
	return ret;
}

int rime_db_rollback(struct rime_db *db)
{
	int ret = 0;

	if (!db) {
		ret = -EINVAL;
		goto out;
	}

	ret = exec_sql_do(db, "ROLLBACK;");
out:
	return ret;
}

static int insert_pkg_row_do(struct rime_db *db,
			     const struct rime_db_package *pkg)
{
	static const char SQL[] =
		"INSERT INTO packages ("
		"  store_id, name, upstream_version, revision, arch, macos_sdk,"
		"  input_hash, store_path, importer, origin_ref, src_url, src_sha256,"
		"  installed_on_request, exposed_bins_json, installed_at"
		") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, pkg->store_id);
	if (ret == 0)
		ret = bind_opt_text(stmt, 2, pkg->name);
	if (ret == 0)
		ret = bind_opt_text(stmt, 3, pkg->upstream_version);
	if (ret == 0 && sqlite3_bind_int(stmt, 4, pkg->revision) != SQLITE_OK)
		ret = -EINVAL;
	if (ret == 0)
		ret = bind_opt_text(stmt, 5, pkg->arch);
	if (ret == 0)
		ret = bind_opt_text(stmt, 6, pkg->macos_sdk);
	if (ret == 0)
		ret = bind_opt_text(stmt, 7, pkg->input_hash);
	if (ret == 0)
		ret = bind_opt_text(stmt, 8, pkg->store_path);
	if (ret == 0)
		ret = bind_opt_text(stmt, 9, pkg->importer);
	if (ret == 0)
		ret = bind_opt_text(stmt, 10, pkg->origin_ref);
	if (ret == 0)
		ret = bind_opt_text(stmt, 11, pkg->src_url);
	if (ret == 0)
		ret = bind_opt_text(stmt, 12, pkg->src_sha256);
	if (ret == 0 && sqlite3_bind_int(stmt, 13, pkg->installed_on_request ? 1 : 0) != SQLITE_OK)
		ret = -EINVAL;
	if (ret == 0)
		ret = bind_opt_text(stmt, 14, pkg->exposed_bins_json);
	if (ret == 0 && sqlite3_bind_int64(stmt, 15, pkg->installed_at) != SQLITE_OK)
		ret = -EINVAL;
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE)
		ret = map_sqlite_err(db->conn, rc);

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

static int insert_pkg_deps_do(struct rime_db *db, const char *store_id,
			      const struct rime_db_dep *deps, size_t n_deps)
{
	static const char SQL[] =
		"INSERT INTO package_deps (store_id, dep_store_id, dep_name, dep_hash, dep_kind)"
		" VALUES (?, ?, ?, ?, ?);";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	size_t i;
	int rc;

	if (n_deps == 0)
		goto out;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	for (i = 0; i < n_deps; i++) {
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);

		ret = bind_opt_text(stmt, 1, store_id);
		if (ret == 0)
			ret = bind_opt_text(stmt, 2, deps[i].dep_store_id);
		if (ret == 0)
			ret = bind_opt_text(stmt, 3, deps[i].dep_name);
		if (ret == 0)
			ret = bind_opt_text(stmt, 4, deps[i].dep_hash);
		if (ret == 0)
			ret = bind_opt_text(stmt, 5, deps[i].dep_kind);
		if (ret < 0)
			goto out_fin;

		rc = sqlite3_step(stmt);
		if (rc != SQLITE_DONE) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_fin;
		}
	}

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

static int insert_pkg_sys_deps_do(struct rime_db *db, const char *store_id,
				  const char *const *sys_deps, size_t n_sys_deps)
{
	static const char SQL[] =
		"INSERT INTO package_system_deps (store_id, lib_path) VALUES (?, ?);";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	size_t i;
	int rc;

	if (n_sys_deps == 0)
		goto out;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	for (i = 0; i < n_sys_deps; i++) {
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);

		ret = bind_opt_text(stmt, 1, store_id);
		if (ret == 0)
			ret = bind_opt_text(stmt, 2, sys_deps[i]);
		if (ret < 0)
			goto out_fin;

		rc = sqlite3_step(stmt);
		if (rc != SQLITE_DONE) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_fin;
		}
	}

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_insert_package(struct rime_db *db,
			   const struct rime_db_package *pkg,
			   const struct rime_db_dep *deps, size_t n_deps,
			   const char *const *sys_deps, size_t n_sys_deps)
{
	int ret = 0;
	bool own_tx = false;

	if (!db || !pkg || !pkg->store_id || !pkg->name ||
	    !pkg->upstream_version || !pkg->arch || !pkg->macos_sdk ||
	    !pkg->input_hash || !pkg->store_path || !pkg->src_url ||
	    !pkg->src_sha256 || !pkg->exposed_bins_json ||
	    (n_deps > 0 && !deps) || (n_sys_deps > 0 && !sys_deps)) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	if (sqlite3_get_autocommit(db->conn)) {
		ret = rime_db_begin(db);
		if (ret < 0)
			goto out;
		own_tx = true;
	}

	ret = insert_pkg_row_do(db, pkg);
	if (ret < 0)
		goto out_rb;

	ret = insert_pkg_deps_do(db, pkg->store_id, deps, n_deps);
	if (ret < 0)
		goto out_rb;

	ret = insert_pkg_sys_deps_do(db, pkg->store_id, sys_deps, n_sys_deps);
	if (ret < 0)
		goto out_rb;

	if (own_tx) {
		ret = rime_db_commit(db);
		own_tx = false;
	}
	goto out;

out_rb:
	if (own_tx)
		(void)rime_db_rollback(db);
out:
	return ret;
}

int rime_db_get_package(struct rime_db *db, const char *store_id,
			struct rime_db_package *out, bool *out_found)
{
	static const char SQL[] =
		"SELECT store_id, name, upstream_version, revision, arch, macos_sdk,"
		"       input_hash, store_path, importer, origin_ref, src_url, src_sha256,"
		"       installed_on_request, exposed_bins_json, installed_at"
		"  FROM packages WHERE store_id = ?;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !store_id || !out || !out_found) {
		ret = -EINVAL;
		goto out;
	}

	memset(out, 0, sizeof(*out));
	*out_found = false;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, store_id);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) {
		ret = read_package_row_do(stmt, out);
		if (ret == 0)
			*out_found = true;
	} else if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
	}

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_get_package_deps(struct rime_db *db, const char *store_id,
			     struct rime_db_dep **out_deps, size_t *out_count)
{
	static const char SQL[] =
		"SELECT dep_store_id, dep_name, dep_hash, dep_kind"
		"  FROM package_deps WHERE store_id = ?"
		" ORDER BY dep_kind, dep_name, dep_store_id;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	struct rime_db_dep *items = NULL;
	size_t count = 0;
	size_t cap = 0;
	int rc;

	if (!db || !store_id || !out_deps || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_deps = NULL;
	*out_count = 0;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, store_id);
	if (ret < 0)
		goto out_fin;

	for (;;) {
		rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_free;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 8 : cap * 2;
			struct rime_db_dep *next = realloc(items,
							   next_cap * sizeof(*next));
			if (!next) {
				ret = -ENOMEM;
				goto out_free;
			}
			items = next;
			cap = next_cap;
		}

		memset(&items[count], 0, sizeof(items[count]));
		ret = dup_col_text(stmt, 0, &items[count].dep_store_id);
		if (ret == 0)
			ret = dup_col_text(stmt, 1, &items[count].dep_name);
		if (ret == 0)
			ret = dup_col_text(stmt, 2, &items[count].dep_hash);
		if (ret == 0)
			ret = dup_col_text(stmt, 3, &items[count].dep_kind);
		count++;
		if (ret < 0)
			goto out_free;
	}

	*out_deps = items;
	*out_count = count;
	items = NULL;
	count = 0;

out_free:
	rime_db_dep_list_free(items, count);
out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_get_package_system_deps(struct rime_db *db, const char *store_id,
				    char ***out_libs, size_t *out_count)
{
	static const char SQL[] =
		"SELECT lib_path FROM package_system_deps"
		" WHERE store_id = ? ORDER BY lib_path;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	char **items = NULL;
	size_t count = 0;
	size_t cap = 0;
	int rc;

	if (!db || !store_id || !out_libs || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_libs = NULL;
	*out_count = 0;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, store_id);
	if (ret < 0)
		goto out_fin;

	for (;;) {
		rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_free;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 8 : cap * 2;
			char **next = realloc(items, next_cap * sizeof(char *));
			if (!next) {
				ret = -ENOMEM;
				goto out_free;
			}
			items = next;
			cap = next_cap;
		}

		items[count] = NULL;
		ret = dup_col_text(stmt, 0, &items[count]);
		count++;
		if (ret < 0)
			goto out_free;
	}

	*out_libs = items;
	*out_count = count;
	items = NULL;
	count = 0;

out_free:
	rime_db_string_list_free(items, count);
out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_list_packages(struct rime_db *db,
			  struct rime_db_package **out_pkgs, size_t *out_count)
{
	static const char SQL[] =
		"SELECT store_id, name, upstream_version, revision, arch, macos_sdk,"
		"       input_hash, store_path, importer, origin_ref, src_url, src_sha256,"
		"       installed_on_request, exposed_bins_json, installed_at"
		"  FROM packages ORDER BY name, store_id;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	struct rime_db_package *items = NULL;
	size_t count = 0;
	size_t cap = 0;
	int rc;

	if (!db || !out_pkgs || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_pkgs = NULL;
	*out_count = 0;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	for (;;) {
		rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_free;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 8 : cap * 2;
			struct rime_db_package *next = realloc(items,
							       next_cap * sizeof(*next));
			if (!next) {
				ret = -ENOMEM;
				goto out_free;
			}
			items = next;
			cap = next_cap;
		}

		ret = read_package_row_do(stmt, &items[count]);
		if (ret < 0)
			goto out_free;
		count++;
	}

	*out_pkgs = items;
	*out_count = count;
	items = NULL;
	count = 0;

out_free:
	rime_db_package_list_free(items, count);
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_set_installed_on_request(struct rime_db *db, const char *store_id,
				     bool installed_on_request)
{
	static const char SQL[] =
		"UPDATE packages SET installed_on_request = ? WHERE store_id = ?;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !store_id) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	if (sqlite3_bind_int(stmt, 1, installed_on_request ? 1 : 0) != SQLITE_OK) {
		ret = -EINVAL;
		goto out_fin;
	}
	ret = bind_opt_text(stmt, 2, store_id);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
		goto out_fin;
	}

	if (sqlite3_changes(db->conn) == 0)
		ret = -ENOENT;

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_update_package_bins(struct rime_db *db, const char *store_id,
				const char *exposed_bins_json)
{
	static const char SQL[] =
		"UPDATE packages SET exposed_bins_json = ? WHERE store_id = ?;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !store_id || !exposed_bins_json) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, exposed_bins_json);
	if (ret == 0)
		ret = bind_opt_text(stmt, 2, store_id);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
		goto out_fin;
	}

	if (sqlite3_changes(db->conn) == 0)
		ret = -ENOENT;

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_delete_package(struct rime_db *db, const char *store_id)
{
	static const char SQL[] = "DELETE FROM packages WHERE store_id = ?;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !store_id) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, store_id);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
		goto out_fin;
	}

	if (sqlite3_changes(db->conn) == 0)
		ret = -ENOENT;

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

static int insert_app_row_do(struct rime_db *db, const struct rime_db_app *app)
{
	static const char SQL[] =
		"INSERT INTO apps ("
		"  token, install_type, target_path, bundle_id, upstream_version,"
		"  recorded_bundle_short_version, recorded_bundle_version,"
		"  importer, origin_ref, src_url, src_sha256, auto_updates, installed_at"
		") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, app->token);
	if (ret == 0)
		ret = bind_opt_text(stmt, 2, app->install_type);
	if (ret == 0)
		ret = bind_opt_text(stmt, 3, app->target_path);
	if (ret == 0)
		ret = bind_opt_text(stmt, 4, app->bundle_id);
	if (ret == 0)
		ret = bind_opt_text(stmt, 5, app->upstream_version);
	if (ret == 0)
		ret = bind_opt_text(stmt, 6, app->recorded_bundle_short_version);
	if (ret == 0)
		ret = bind_opt_text(stmt, 7, app->recorded_bundle_version);
	if (ret == 0)
		ret = bind_opt_text(stmt, 8, app->importer);
	if (ret == 0)
		ret = bind_opt_text(stmt, 9, app->origin_ref);
	if (ret == 0)
		ret = bind_opt_text(stmt, 10, app->src_url);
	if (ret == 0)
		ret = bind_opt_text(stmt, 11, app->src_sha256);
	if (ret == 0 && sqlite3_bind_int(stmt, 12, app->auto_updates ? 1 : 0) != SQLITE_OK)
		ret = -EINVAL;
	if (ret == 0 && sqlite3_bind_int64(stmt, 13, app->installed_at) != SQLITE_OK)
		ret = -EINVAL;
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE)
		ret = map_sqlite_err(db->conn, rc);

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

static int insert_app_rules_do(struct rime_db *db, const char *token,
			       const struct rime_db_uninstall_rule *rules,
			       size_t n_rules)
{
	static const char SQL[] =
		"INSERT INTO app_uninstall_rules (token, rule_kind, value)"
		" VALUES (?, ?, ?);";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	size_t i;
	int rc;

	if (n_rules == 0)
		goto out;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	for (i = 0; i < n_rules; i++) {
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);

		ret = bind_opt_text(stmt, 1, token);
		if (ret == 0)
			ret = bind_opt_text(stmt, 2, rules[i].rule_kind);
		if (ret == 0)
			ret = bind_opt_text(stmt, 3, rules[i].value);
		if (ret < 0)
			goto out_fin;

		rc = sqlite3_step(stmt);
		if (rc != SQLITE_DONE) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_fin;
		}
	}

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_insert_app(struct rime_db *db, const struct rime_db_app *app,
		       const struct rime_db_uninstall_rule *rules,
		       size_t n_rules)
{
	int ret = 0;
	bool own_tx = false;

	if (!db || !app || !app->token || !app->install_type ||
	    !app->target_path || !app->upstream_version ||
	    !app->src_url || !app->src_sha256 ||
	    (n_rules > 0 && !rules)) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	if (sqlite3_get_autocommit(db->conn)) {
		ret = rime_db_begin(db);
		if (ret < 0)
			goto out;
		own_tx = true;
	}

	ret = insert_app_row_do(db, app);
	if (ret < 0)
		goto out_rb;

	ret = insert_app_rules_do(db, app->token, rules, n_rules);
	if (ret < 0)
		goto out_rb;

	if (own_tx) {
		ret = rime_db_commit(db);
		own_tx = false;
	}
	goto out;

out_rb:
	if (own_tx)
		(void)rime_db_rollback(db);
out:
	return ret;
}

static int query_single_app_do(struct rime_db *db, const char *sql,
			       const char *key, struct rime_db_app *out,
			       bool *out_found)
{
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	memset(out, 0, sizeof(*out));
	*out_found = false;

	rc = sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, key);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) {
		ret = read_app_row_do(stmt, out);
		if (ret == 0)
			*out_found = true;
	} else if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
	}

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_get_app(struct rime_db *db, const char *token,
		    struct rime_db_app *out, bool *out_found)
{
	static const char SQL[] =
		"SELECT token, install_type, target_path, bundle_id, upstream_version,"
		"       recorded_bundle_short_version, recorded_bundle_version,"
		"       importer, origin_ref, src_url, src_sha256, auto_updates, installed_at"
		"  FROM apps WHERE token = ?;";
	int ret = 0;

	if (!db || !token || !out || !out_found) {
		ret = -EINVAL;
		goto out;
	}

	ret = query_single_app_do(db, SQL, token, out, out_found);
out:
	return ret;
}

int rime_db_find_app_by_bundle_id(struct rime_db *db, const char *bundle_id,
				  struct rime_db_app *out, bool *out_found)
{
	static const char SQL[] =
		"SELECT token, install_type, target_path, bundle_id, upstream_version,"
		"       recorded_bundle_short_version, recorded_bundle_version,"
		"       importer, origin_ref, src_url, src_sha256, auto_updates, installed_at"
		"  FROM apps WHERE bundle_id = ? LIMIT 1;";
	int ret = 0;

	if (!db || !bundle_id || !out || !out_found) {
		ret = -EINVAL;
		goto out;
	}

	ret = query_single_app_do(db, SQL, bundle_id, out, out_found);
out:
	return ret;
}

int rime_db_get_app_uninstall_rules(struct rime_db *db, const char *token,
				    struct rime_db_uninstall_rule **out_rules,
				    size_t *out_count)
{
	static const char SQL[] =
		"SELECT rule_kind, value FROM app_uninstall_rules"
		" WHERE token = ? ORDER BY id;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	struct rime_db_uninstall_rule *items = NULL;
	size_t count = 0;
	size_t cap = 0;
	int rc;

	if (!db || !token || !out_rules || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_rules = NULL;
	*out_count = 0;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, token);
	if (ret < 0)
		goto out_fin;

	for (;;) {
		rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_free;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 8 : cap * 2;
			struct rime_db_uninstall_rule *next = realloc(items,
								      next_cap * sizeof(*next));
			if (!next) {
				ret = -ENOMEM;
				goto out_free;
			}
			items = next;
			cap = next_cap;
		}

		memset(&items[count], 0, sizeof(items[count]));
		ret = dup_col_text(stmt, 0, &items[count].rule_kind);
		if (ret == 0)
			ret = dup_col_text(stmt, 1, &items[count].value);
		count++;
		if (ret < 0)
			goto out_free;
	}

	*out_rules = items;
	*out_count = count;
	items = NULL;
	count = 0;

out_free:
	rime_db_uninstall_rule_list_free(items, count);
out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_list_apps(struct rime_db *db, struct rime_db_app **out_apps,
		      size_t *out_count)
{
	static const char SQL[] =
		"SELECT token, install_type, target_path, bundle_id, upstream_version,"
		"       recorded_bundle_short_version, recorded_bundle_version,"
		"       importer, origin_ref, src_url, src_sha256, auto_updates, installed_at"
		"  FROM apps ORDER BY token;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	struct rime_db_app *items = NULL;
	size_t count = 0;
	size_t cap = 0;
	int rc;

	if (!db || !out_apps || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_apps = NULL;
	*out_count = 0;

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	for (;;) {
		rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW) {
			ret = map_sqlite_err(db->conn, rc);
			goto out_free;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 8 : cap * 2;
			struct rime_db_app *next = realloc(items,
							   next_cap * sizeof(*next));
			if (!next) {
				ret = -ENOMEM;
				goto out_free;
			}
			items = next;
			cap = next_cap;
		}

		ret = read_app_row_do(stmt, &items[count]);
		if (ret < 0)
			goto out_free;
		count++;
	}

	*out_apps = items;
	*out_count = count;
	items = NULL;
	count = 0;

out_free:
	rime_db_app_list_free(items, count);
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_delete_app(struct rime_db *db, const char *token)
{
	static const char SQL[] = "DELETE FROM apps WHERE token = ?;";
	int ret = 0;
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (!db || !token) {
		ret = -EINVAL;
		goto out;
	}
	if (db->read_only) {
		ret = -EROFS;
		goto out;
	}

	rc = sqlite3_prepare_v2(db->conn, SQL, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		ret = map_sqlite_err(db->conn, rc);
		goto out;
	}

	ret = bind_opt_text(stmt, 1, token);
	if (ret < 0)
		goto out_fin;

	rc = sqlite3_step(stmt);
	if (rc != SQLITE_DONE) {
		ret = map_sqlite_err(db->conn, rc);
		goto out_fin;
	}

	if (sqlite3_changes(db->conn) == 0)
		ret = -ENOENT;

out_fin:
	sqlite3_finalize(stmt);
out:
	return ret;
}

int rime_db_check_opposite_bundle_id(enum rime_scope active_scope,
				      const char *bundle_id,
				      struct rime_db_app *out_conflict,
				      bool *out_found)
{
	int ret = 0;
	struct rime_db *opp_db = NULL;

	if (!bundle_id || !out_conflict || !out_found) {
		ret = -EINVAL;
		goto out;
	}

	memset(out_conflict, 0, sizeof(*out_conflict));
	*out_found = false;

	ret = rime_db_open_opposite(&opp_db, active_scope);
	if (ret < 0)
		goto out;

	if (!opp_db)
		goto out;

	ret = rime_db_find_app_by_bundle_id(opp_db, bundle_id,
					    out_conflict, out_found);
	rime_db_close(opp_db);
out:
	return ret;
}

void rime_db_package_free(struct rime_db_package *pkg)
{
	if (!pkg)
		goto out;

	free(pkg->store_id);
	free(pkg->name);
	free(pkg->upstream_version);
	free(pkg->arch);
	free(pkg->macos_sdk);
	free(pkg->input_hash);
	free(pkg->store_path);
	free(pkg->importer);
	free(pkg->origin_ref);
	free(pkg->src_url);
	free(pkg->src_sha256);
	free(pkg->exposed_bins_json);
	memset(pkg, 0, sizeof(*pkg));
out:
	return;
}

void rime_db_package_list_free(struct rime_db_package *pkgs, size_t count)
{
	size_t i;

	if (!pkgs)
		goto out;

	for (i = 0; i < count; i++)
		rime_db_package_free(&pkgs[i]);

	free(pkgs);
out:
	return;
}

void rime_db_dep_list_free(struct rime_db_dep *deps, size_t count)
{
	size_t i;

	if (!deps)
		goto out;

	for (i = 0; i < count; i++) {
		free(deps[i].dep_store_id);
		free(deps[i].dep_name);
		free(deps[i].dep_hash);
		free(deps[i].dep_kind);
	}

	free(deps);
out:
	return;
}

void rime_db_string_list_free(char **strs, size_t count)
{
	size_t i;

	if (!strs)
		goto out;

	for (i = 0; i < count; i++)
		free(strs[i]);

	free(strs);
out:
	return;
}

void rime_db_app_free(struct rime_db_app *app)
{
	if (!app)
		goto out;

	free(app->token);
	free(app->install_type);
	free(app->target_path);
	free(app->bundle_id);
	free(app->upstream_version);
	free(app->recorded_bundle_short_version);
	free(app->recorded_bundle_version);
	free(app->importer);
	free(app->origin_ref);
	free(app->src_url);
	free(app->src_sha256);
	memset(app, 0, sizeof(*app));
out:
	return;
}

void rime_db_app_list_free(struct rime_db_app *apps, size_t count)
{
	size_t i;

	if (!apps)
		goto out;

	for (i = 0; i < count; i++)
		rime_db_app_free(&apps[i]);

	free(apps);
out:
	return;
}

void rime_db_uninstall_rule_list_free(struct rime_db_uninstall_rule *rules,
				      size_t count)
{
	size_t i;

	if (!rules)
		goto out;

	for (i = 0; i < count; i++) {
		free(rules[i].rule_kind);
		free(rules[i].value);
	}

	free(rules);
out:
	return;
}
