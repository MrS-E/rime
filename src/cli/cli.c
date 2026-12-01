#include "cask/cask.h"
#include "import/brew_cask.h"
#include "import/brew_formula.h"
#include "import/nix_ast.h"
#include "cli/cli.h"
#include "core/fs.h"
#include "core/scope.h"
#include "db/db.h"
#include "recipe/recipe.h"
#include "registry/registry.h"
#include "store/store.h"
#include "yyjson/yyjson.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct cli_opts {
	enum rime_scope scope;
	const char *type_str;
	bool json;
	bool force;
	bool yes;
	bool zap;
	bool no_quarantine;
	bool help;
	bool version;
};

static void print_usage(FILE *out)
{
	fprintf(out,
		"Usage: rime <command> [options]\n"
		"\n"
		"Commands:\n"
		"  install <pkg|recipe.toml> [--scope=user|global] [--force] [--no-quarantine] [-y|--yes]\n"
		"  remove <pkg> [--scope=user|global] [--force] [--zap]\n"
		"  list [--scope=user|global] [--json]\n"
		"  info <pkg> [--scope=user|global] [--json]\n"
		"  outdated [<recipe.toml>...] [--scope=user|global] [--json]\n"
		"  update [--scope=user|global] [--json]\n"
		"  registry <add|remove|list> ... [--scope=user|global] [--json]\n"
		"  gc [--scope=user|global] [--json]\n"
		"  verify [--scope=user|global] [--json]\n"
		"  import <brew-cask|brew-formula|nix> <target> [-o out.toml] [--scope=user|global]\n"
		"\n"
		"Options:\n"
		"  --scope=user|global   Target scope (default: user)\n"
		"  --force               Force overwrite, cross-scope override, or removal\n"
		"  -y, --yes             Assume yes to installation prompts\n"
		"  --zap                 Remove cask data/preferences paths on remove\n"
		"  --no-quarantine       Skip setting com.apple.quarantine on installed .app\n"
		"  --json                Emit machine-readable JSON output\n"
		"  -h, --help            Show this help message\n"
		"  -V, --version         Show rime version\n");
}

static void print_import_usage(FILE *out)
{
	fprintf(out,
		"Usage: rime import <brew-cask|brew-formula|nix> <target> [-o out.toml] [--scope=user|global]\n"
		"\n"
		"Import Homebrew Cask or Formula metadata, or a local Nix expression,\n"
		"as a draft canonical TOML recipe. Review all TODO comments before use.\n"
		"When -o is omitted, the recipe is saved to the local registry.\n");
}

static int parse_scope_value(const char *val, enum rime_scope *out_scope)
{
	int ret = 0;

	if (!val) {
		ret = -EINVAL;
	} else if (strcmp(val, "user") == 0) {
		*out_scope = RIME_SCOPE_USER;
	} else if (strcmp(val, "global") == 0) {
		*out_scope = RIME_SCOPE_GLOBAL;
	} else {
		ret = -EINVAL;
	}

	return ret;
}

static int parse_common_flags(int argc, char **argv, int start_idx,
			      struct cli_opts *opts,
			      const char **pos_args, size_t max_pos,
			      size_t *out_pos_count, FILE *err)
{
	int ret = 0;
	int i;
	size_t n_pos = 0;

	for (i = start_idx; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "--json") == 0) {
			opts->json = true;
		} else if (strcmp(arg, "--force") == 0) {
			opts->force = true;
		} else if (strcmp(arg, "-y") == 0 ||
			   strcmp(arg, "--yes") == 0) {
			opts->yes = true;
		} else if (strcmp(arg, "--zap") == 0) {
			opts->zap = true;
		} else if (strcmp(arg, "--no-quarantine") == 0) {
			opts->no_quarantine = true;
		} else if (strcmp(arg, "-h") == 0 ||
			   strcmp(arg, "--help") == 0) {
			opts->help = true;
		} else if (strcmp(arg, "-V") == 0 ||
			   strcmp(arg, "--version") == 0) {
			opts->version = true;
		} else if (strncmp(arg, "--scope=", 8) == 0) {
			if (parse_scope_value(arg + 8, &opts->scope) < 0) {
				fprintf(err,
					"rime: invalid scope '%s' (expected user or global)\n",
					arg + 8);
				ret = -EINVAL;
				goto out;
			}
		} else if (strcmp(arg, "--scope") == 0) {
			if (i + 1 >= argc ||
			    parse_scope_value(argv[i + 1], &opts->scope) < 0) {
				fprintf(err,
					"rime: --scope requires 'user' or 'global'\n");
				ret = -EINVAL;
				goto out;
			}
			i++;
		} else if (strncmp(arg, "--type=", 7) == 0) {
			opts->type_str = arg + 7;
		} else if (strcmp(arg, "--type") == 0) {
			if (i + 1 >= argc) {
				fprintf(err,
					"rime: --type requires 'http', 'brew', or 'nixpkgs'\n");
				ret = -EINVAL;
				goto out;
			}
			opts->type_str = argv[++i];
		} else if (arg[0] == '-') {
			fprintf(err, "rime: unknown option '%s'\n", arg);
			ret = -EINVAL;
			goto out;
		} else {
			if (n_pos >= max_pos) {
				fprintf(err,
					"rime: unexpected argument '%s'\n",
					arg);
				ret = -EINVAL;
				goto out;
			}
			pos_args[n_pos++] = arg;
		}
	}

	if (out_pos_count)
		*out_pos_count = n_pos;
out:
	return ret;
}

static int validate_cmd_flags(const struct cli_opts *opts,
			      bool allow_zap, bool allow_no_quarantine,
			      FILE *err)
{
	int ret = 0;

	if (opts->zap && !allow_zap) {
		fprintf(err, "rime: --zap is only supported with 'remove'\n");
		ret = -EINVAL;
	} else if (opts->no_quarantine && !allow_no_quarantine) {
		fprintf(err,
			"rime: --no-quarantine is only supported with 'install'\n");
		ret = -EINVAL;
	} else if (opts->type_str) {
		fprintf(err,
			"rime: --type is only supported with 'registry add'\n");
		ret = -EINVAL;
	}

	return ret;
}

static yyjson_mut_val *json_add_parsed_bins(yyjson_mut_doc *doc,
					    const char *bins_json)
{
	yyjson_mut_val *arr = NULL;
	yyjson_doc *parsed = NULL;

	if (bins_json && bins_json[0] != '\0') {
		parsed = yyjson_read(bins_json, strlen(bins_json), 0);
		if (parsed) {
			yyjson_val *root = yyjson_doc_get_root(parsed);

			if (yyjson_is_arr(root))
				arr = yyjson_val_mut_copy(doc, root);
			yyjson_doc_free(parsed);
		}
	}

	if (!arr)
		arr = yyjson_mut_arr(doc);

	return arr;
}

static bool json_add_str_or_null(yyjson_mut_doc *doc, yyjson_mut_val *obj,
				 const char *key, const char *val)
{
	bool ok;

	if (val)
		ok = yyjson_mut_obj_add_strcpy(doc, obj, key, val);
	else
		ok = yyjson_mut_obj_add_null(doc, obj, key);

	return ok;
}

static int build_pkg_json_obj(yyjson_mut_doc *doc, struct rime_db *db,
			      enum rime_scope scope,
			      const struct rime_db_package *pkg,
			      yyjson_mut_val **out_obj)
{
	int ret = 0;
	struct rime_db_dep *deps = NULL;
	size_t n_deps = 0;
	char **sys_deps = NULL;
	size_t n_sys = 0;
	yyjson_mut_val *obj;
	yyjson_mut_val *origin;
	yyjson_mut_val *dyn_arr;
	yyjson_mut_val *stat_arr;
	yyjson_mut_val *bld_arr;
	yyjson_mut_val *sys_arr;
	yyjson_mut_val *bins_arr;
	bool ok = true;
	size_t i;

	*out_obj = NULL;

	ret = rime_db_get_package_deps(db, pkg->store_id, &deps, &n_deps);
	if (ret < 0)
		goto out;

	ret = rime_db_get_package_system_deps(db, pkg->store_id,
					      &sys_deps, &n_sys);
	if (ret < 0)
		goto out_free;

	obj = yyjson_mut_obj(doc);
	origin = yyjson_mut_obj(doc);
	dyn_arr = yyjson_mut_arr(doc);
	stat_arr = yyjson_mut_arr(doc);
	bld_arr = yyjson_mut_arr(doc);
	sys_arr = yyjson_mut_arr(doc);
	bins_arr = json_add_parsed_bins(doc, pkg->exposed_bins_json);

	if (!obj || !origin || !dyn_arr || !stat_arr ||
	    !bld_arr || !sys_arr || !bins_arr) {
		ret = -ENOMEM;
		goto out_free;
	}

	ok = ok && yyjson_mut_obj_add_str(doc, obj, "kind", "cli");
	ok = ok && yyjson_mut_obj_add_str(doc, obj, "scope",
					  rime_scope_name(scope));
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "store_id",
					     pkg->store_id);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "name", pkg->name);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "upstream_version",
					     pkg->upstream_version);
	ok = ok && yyjson_mut_obj_add_sint(doc, obj, "revision", pkg->revision);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "arch", pkg->arch);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "macos_sdk",
					     pkg->macos_sdk);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "input_hash",
					     pkg->input_hash);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "store_path",
					     pkg->store_path);
	ok = ok && yyjson_mut_obj_add_bool(doc, obj, "installed_on_request",
					   pkg->installed_on_request);
	ok = ok && yyjson_mut_obj_add_val(doc, obj, "exposed_bins", bins_arr);
	ok = ok && yyjson_mut_obj_add_sint(doc, obj, "installed_at",
					   pkg->installed_at);

	ok = ok && json_add_str_or_null(doc, origin, "importer", pkg->importer);
	ok = ok && json_add_str_or_null(doc, origin, "origin_ref",
					pkg->origin_ref);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, origin, "src_url",
					     pkg->src_url);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, origin, "src_sha256",
					     pkg->src_sha256);
	ok = ok && yyjson_mut_obj_add_val(doc, obj, "origin", origin);

	for (i = 0; i < n_deps && ok; i++) {
		yyjson_mut_val *dobj = yyjson_mut_obj(doc);

		if (!dobj) {
			ok = false;
			break;
		}
		ok = ok && yyjson_mut_obj_add_strcpy(doc, dobj, "store_id",
						     deps[i].dep_store_id);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, dobj, "name",
						     deps[i].dep_name);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, dobj, "hash",
						     deps[i].dep_hash);

		if (strcmp(deps[i].dep_kind, "dynamic") == 0)
			ok = ok && yyjson_mut_arr_add_val(dyn_arr, dobj);
		else if (strcmp(deps[i].dep_kind, "static") == 0)
			ok = ok && yyjson_mut_arr_add_val(stat_arr, dobj);
		else
			ok = ok && yyjson_mut_arr_add_val(bld_arr, dobj);
	}

	ok = ok && yyjson_mut_obj_add_val(doc, obj, "dynamic_store_deps",
					  dyn_arr);
	ok = ok && yyjson_mut_obj_add_val(doc, obj, "static_deps", stat_arr);
	ok = ok && yyjson_mut_obj_add_val(doc, obj, "build_deps", bld_arr);

	for (i = 0; i < n_sys && ok; i++)
		ok = ok && yyjson_mut_arr_add_strcpy(doc, sys_arr, sys_deps[i]);

	ok = ok && yyjson_mut_obj_add_val(doc, obj, "system_deps", sys_arr);
	if (!ok) {
		ret = -ENOMEM;
		goto out_free;
	}

	*out_obj = obj;

out_free:
	rime_db_string_list_free(sys_deps, n_sys);
	rime_db_dep_list_free(deps, n_deps);
out:
	return ret;
}

static int build_app_json_obj(yyjson_mut_doc *doc, struct rime_db *db,
			      enum rime_scope scope,
			      const struct rime_db_app *app,
			      yyjson_mut_val **out_obj)
{
	int ret = 0;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_rules = 0;
	yyjson_mut_val *obj;
	yyjson_mut_val *origin;
	yyjson_mut_val *rules_arr;
	bool ok = true;
	size_t i;

	*out_obj = NULL;

	ret = rime_db_get_app_uninstall_rules(db, app->token, &rules, &n_rules);
	if (ret < 0)
		goto out;

	obj = yyjson_mut_obj(doc);
	origin = yyjson_mut_obj(doc);
	rules_arr = yyjson_mut_arr(doc);
	if (!obj || !origin || !rules_arr) {
		ret = -ENOMEM;
		goto out_free;
	}

	ok = ok && yyjson_mut_obj_add_str(doc, obj, "kind", "cask");
	ok = ok && yyjson_mut_obj_add_str(doc, obj, "scope",
					  rime_scope_name(scope));
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "token", app->token);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "install_type",
					     app->install_type);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "target_path",
					     app->target_path);
	ok = ok && json_add_str_or_null(doc, obj, "bundle_id", app->bundle_id);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "upstream_version",
					     app->upstream_version);
	ok = ok && json_add_str_or_null(doc, obj,
					"recorded_bundle_short_version",
					app->recorded_bundle_short_version);
	ok = ok && json_add_str_or_null(doc, obj, "recorded_bundle_version",
					app->recorded_bundle_version);
	ok = ok && yyjson_mut_obj_add_bool(doc, obj, "auto_updates",
					   app->auto_updates);
	ok = ok && yyjson_mut_obj_add_sint(doc, obj, "installed_at",
					   app->installed_at);

	ok = ok && json_add_str_or_null(doc, origin, "importer", app->importer);
	ok = ok && json_add_str_or_null(doc, origin, "origin_ref",
					app->origin_ref);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, origin, "src_url",
					     app->src_url);
	ok = ok && yyjson_mut_obj_add_strcpy(doc, origin, "src_sha256",
					     app->src_sha256);
	ok = ok && yyjson_mut_obj_add_val(doc, obj, "origin", origin);

	for (i = 0; i < n_rules && ok; i++) {
		yyjson_mut_val *robj = yyjson_mut_obj(doc);

		if (!robj) {
			ok = false;
			break;
		}
		ok = ok && yyjson_mut_obj_add_strcpy(doc, robj, "kind",
						     rules[i].rule_kind);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, robj, "value",
						     rules[i].value);
		ok = ok && yyjson_mut_arr_add_val(rules_arr, robj);
	}

	ok = ok && yyjson_mut_obj_add_val(doc, obj, "uninstall_rules",
					  rules_arr);
	if (!ok) {
		ret = -ENOMEM;
		goto out_free;
	}

	*out_obj = obj;

out_free:
	rime_db_uninstall_rule_list_free(rules, n_rules);
out:
	return ret;
}

static int print_pkg_human(FILE *out, struct rime_db *db, enum rime_scope scope,
			   const struct rime_db_package *pkg)
{
	int ret = 0;
	struct rime_db_dep *deps = NULL;
	size_t n_deps = 0;
	char **sys_deps = NULL;
	size_t n_sys = 0;
	size_t i;

	ret = rime_db_get_package_deps(db, pkg->store_id, &deps, &n_deps);
	if (ret < 0)
		goto out;

	ret = rime_db_get_package_system_deps(db, pkg->store_id,
					      &sys_deps, &n_sys);
	if (ret < 0)
		goto out_free;

	fprintf(out, "name: %s\n", pkg->name);
	fprintf(out, "kind: cli (%s)\n", rime_scope_name(scope));
	fprintf(out, "store_id: %s\n", pkg->store_id);
	fprintf(out, "upstream_version: %s (revision %d)\n",
		pkg->upstream_version, pkg->revision);
	fprintf(out, "arch: %s\n", pkg->arch);
	fprintf(out, "macos_sdk: %s\n", pkg->macos_sdk);
	fprintf(out, "input_hash: %s\n", pkg->input_hash);
	fprintf(out, "store_path: %s\n", pkg->store_path);
	fprintf(out, "installed_on_request: %s\n",
		pkg->installed_on_request ? "true" : "false");
	fprintf(out, "exposed_bins: %s\n", pkg->exposed_bins_json);
	fprintf(out, "origin: importer=%s ref=%s\n",
		pkg->importer ? pkg->importer : "-",
		pkg->origin_ref ? pkg->origin_ref : "-");
	fprintf(out, "source: %s (sha256 %s)\n", pkg->src_url, pkg->src_sha256);

	fprintf(out, "dynamic_store_deps:\n");
	for (i = 0; i < n_deps; i++) {
		if (strcmp(deps[i].dep_kind, "dynamic") == 0)
			fprintf(out, "  - %s (%s)\n",
				deps[i].dep_store_id, deps[i].dep_hash);
	}

	fprintf(out, "static_deps:\n");
	for (i = 0; i < n_deps; i++) {
		if (strcmp(deps[i].dep_kind, "static") == 0)
			fprintf(out, "  - %s (%s)\n",
				deps[i].dep_store_id, deps[i].dep_hash);
	}

	fprintf(out, "build_deps:\n");
	for (i = 0; i < n_deps; i++) {
		if (strcmp(deps[i].dep_kind, "build") == 0)
			fprintf(out, "  - %s (%s)\n",
				deps[i].dep_store_id, deps[i].dep_hash);
	}

	fprintf(out, "system_deps:\n");
	for (i = 0; i < n_sys; i++)
		fprintf(out, "  - %s\n", sys_deps[i]);

out_free:
	rime_db_string_list_free(sys_deps, n_sys);
	rime_db_dep_list_free(deps, n_deps);
out:
	return ret;
}

static int print_app_human(FILE *out, struct rime_db *db, enum rime_scope scope,
			   const struct rime_db_app *app)
{
	int ret = 0;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_rules = 0;
	size_t i;

	ret = rime_db_get_app_uninstall_rules(db, app->token, &rules, &n_rules);
	if (ret < 0)
		goto out;

	fprintf(out, "token: %s\n", app->token);
	fprintf(out, "kind: cask/%s (%s)\n",
		app->install_type, rime_scope_name(scope));
	fprintf(out, "target_path: %s\n", app->target_path);
	fprintf(out, "bundle_id: %s\n", app->bundle_id ? app->bundle_id : "-");
	fprintf(out, "upstream_version: %s\n", app->upstream_version);
	fprintf(out, "recorded_bundle_short_version: %s\n",
		app->recorded_bundle_short_version ?
		app->recorded_bundle_short_version : "-");
	fprintf(out, "recorded_bundle_version: %s\n",
		app->recorded_bundle_version ?
		app->recorded_bundle_version : "-");
	fprintf(out, "auto_updates: %s\n", app->auto_updates ? "true" : "false");
	fprintf(out, "origin: importer=%s ref=%s\n",
		app->importer ? app->importer : "-",
		app->origin_ref ? app->origin_ref : "-");
	fprintf(out, "source: %s (sha256 %s)\n", app->src_url, app->src_sha256);

	if (n_rules > 0) {
		fprintf(out, "uninstall_rules:\n");
		for (i = 0; i < n_rules; i++)
			fprintf(out, "  - [%s] %s\n",
				rules[i].rule_kind, rules[i].value);
	}

	rime_db_uninstall_rule_list_free(rules, n_rules);
out:
	return ret;
}

static int build_list_json(enum rime_scope scope,
			   const struct rime_db_package *pkgs, size_t n_pkgs,
			   const struct rime_db_app *apps, size_t n_apps,
			   char **out_json)
{
	int ret = 0;
	yyjson_mut_doc *doc = NULL;
	yyjson_mut_val *root;
	yyjson_mut_val *pkg_arr;
	yyjson_mut_val *app_arr;
	char *json_str = NULL;
	size_t i;
	bool ok;

	if (!out_json) {
		ret = -EINVAL;
		goto out;
	}
	*out_json = NULL;

	doc = yyjson_mut_doc_new(NULL);
	if (!doc) {
		ret = -ENOMEM;
		goto out;
	}
	root = yyjson_mut_obj(doc);
	pkg_arr = yyjson_mut_arr(doc);
	app_arr = yyjson_mut_arr(doc);
	if (!root || !pkg_arr || !app_arr) {
		ret = -ENOMEM;
		goto out;
	}

	yyjson_mut_doc_set_root(doc, root);
	ok = yyjson_mut_obj_add_strcpy(doc, root, "scope",
				      rime_scope_name(scope));
	if (!ok) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < n_pkgs; i++) {
		yyjson_mut_val *pobj = yyjson_mut_obj(doc);

		if (!pobj) {
			ret = -ENOMEM;
			goto out;
		}
		ok = yyjson_mut_obj_add_strcpy(doc, pobj, "store_id",
					       pkgs[i].store_id);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, pobj, "name",
						     pkgs[i].name);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, pobj,
						     "upstream_version",
						     pkgs[i].upstream_version);
		ok = ok && yyjson_mut_obj_add_sint(doc, pobj, "revision",
						    pkgs[i].revision);
		ok = ok && yyjson_mut_obj_add_bool(doc, pobj,
						   "installed_on_request",
						   pkgs[i].installed_on_request);
		ok = ok && yyjson_mut_arr_add_val(pkg_arr, pobj);
		if (!ok) {
			ret = -ENOMEM;
			goto out;
		}
	}

	for (i = 0; i < n_apps; i++) {
		yyjson_mut_val *aobj = yyjson_mut_obj(doc);

		if (!aobj) {
			ret = -ENOMEM;
			goto out;
		}
		ok = yyjson_mut_obj_add_strcpy(doc, aobj, "token",
					       apps[i].token);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, aobj, "install_type",
						     apps[i].install_type);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, aobj,
						     "upstream_version",
						     apps[i].upstream_version);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, aobj, "target_path",
						     apps[i].target_path);
		ok = ok && json_add_str_or_null(doc, aobj, "bundle_id",
						 apps[i].bundle_id);
		ok = ok && yyjson_mut_arr_add_val(app_arr, aobj);
		if (!ok) {
			ret = -ENOMEM;
			goto out;
		}
	}

	ok = yyjson_mut_obj_add_val(doc, root, "packages", pkg_arr);
	ok = ok && yyjson_mut_obj_add_val(doc, root, "apps", app_arr);
	if (!ok) {
		ret = -ENOMEM;
		goto out;
	}

	json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
	if (!json_str) {
		ret = -ENOMEM;
		goto out;
	}
	*out_json = json_str;
	json_str = NULL;
out:
	free(json_str);
	yyjson_mut_doc_free(doc);
	return ret;
}

static int cmd_list(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	struct rime_paths paths;
	struct rime_db *db = NULL;
	struct rime_db_package *pkgs = NULL;
	size_t n_pkgs = 0;
	struct rime_db_app *apps = NULL;
	size_t n_apps = 0;
	size_t i;
	char *json_str = NULL;
	bool report_error = false;

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 0, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, false, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	ret = rime_db_open(&db, paths.db_path, true);
	if (ret == -ENOENT) {
		ret = 0;
	} else if (ret < 0) {
		fprintf(err, "rime: failed to open database '%s': %s\n",
			paths.db_path, strerror(-ret));
		goto out;
	} else {
		ret = rime_db_list_packages(db, &pkgs, &n_pkgs);
		if (ret < 0) {
			report_error = true;
			goto out_free;
		}
		ret = rime_db_list_apps(db, &apps, &n_apps);
		if (ret < 0) {
			report_error = true;
			goto out_free;
		}
	}

	if (opts.json) {
		ret = build_list_json(opts.scope, pkgs, n_pkgs, apps, n_apps,
				      &json_str);
		if (ret < 0) {
			report_error = true;
			goto out_free;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
		json_str = NULL;
	} else {
		fprintf(out, "Scope: %s\n", rime_scope_name(opts.scope));
		fprintf(out, "Packages (%zu):\n", n_pkgs);
		for (i = 0; i < n_pkgs; i++) {
			fprintf(out, "  %-18s %-12s %s [%s]\n",
				pkgs[i].name,
				pkgs[i].upstream_version,
				pkgs[i].store_id,
				pkgs[i].installed_on_request ? "requested" : "dep");
		}
		fprintf(out, "Casks (%zu):\n", n_apps);
		for (i = 0; i < n_apps; i++) {
			fprintf(out, "  %-18s %-12s (%s) %s\n",
				apps[i].token,
				apps[i].upstream_version,
				apps[i].install_type,
				apps[i].target_path);
		}
	}

out_free:
	if (report_error)
		fprintf(err, "rime: list failed: %s\n", strerror(-ret));
	free(json_str);
	rime_db_app_list_free(apps, n_apps);
	rime_db_package_list_free(pkgs, n_pkgs);
	rime_db_close(db);
out:
	return ret;
}

static int cmd_info(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	const char *target;
	struct rime_paths paths;
	struct rime_db *db = NULL;
	struct rime_db_package exact_pkg = { 0 };
	bool exact_found = false;
	struct rime_db_package *all_pkgs = NULL;
	size_t n_all_pkgs = 0;
	size_t *match_idxs = NULL;
	size_t n_matches = 0;
	struct rime_db_app app = { 0 };
	bool app_found = false;
	bool err_logged = false;
	size_t i;

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 1, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, false, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	if (n_pos != 1) {
		fprintf(err, "rime: info requires <pkg>\n");
		ret = -EINVAL;
		goto out;
	}
	target = pos[0];

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	ret = rime_db_open(&db, paths.db_path, true);
	if (ret < 0) {
		if (ret == -ENOENT) {
			fprintf(err, "rime: '%s' is not installed in %s scope\n",
				target, rime_scope_name(opts.scope));
		} else {
			fprintf(err, "rime: failed to open database '%s': %s\n",
				paths.db_path, strerror(-ret));
		}
		goto out;
	}

	ret = rime_db_get_package(db, target, &exact_pkg, &exact_found);
	if (ret < 0)
		goto out_free;

	if (!exact_found) {
		ret = rime_db_list_packages(db, &all_pkgs, &n_all_pkgs);
		if (ret < 0)
			goto out_free;

		if (n_all_pkgs > 0) {
			match_idxs = calloc(n_all_pkgs, sizeof(*match_idxs));
			if (!match_idxs) {
				ret = -ENOMEM;
				goto out_free;
			}
			for (i = 0; i < n_all_pkgs; i++) {
				if (strcmp(all_pkgs[i].name, target) == 0)
					match_idxs[n_matches++] = i;
			}
		}

		if (n_matches == 0) {
			ret = rime_db_get_app(db, target, &app, &app_found);
			if (ret < 0)
				goto out_free;
		}
	}

	if (!exact_found && n_matches == 0 && !app_found) {
		fprintf(err, "rime: '%s' is not installed in %s scope\n",
			target, rime_scope_name(opts.scope));
		err_logged = true;
		ret = -ENOENT;
		goto out_free;
	}

	if (opts.json) {
		yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *root = NULL;
		char *json_str = NULL;

		if (!doc) {
			ret = -ENOMEM;
			goto out_free;
		}

		if (exact_found) {
			ret = build_pkg_json_obj(doc, db, opts.scope,
						 &exact_pkg, &root);
		} else if (n_matches == 1) {
			ret = build_pkg_json_obj(doc, db, opts.scope,
						 &all_pkgs[match_idxs[0]],
						 &root);
		} else if (n_matches > 1) {
			root = yyjson_mut_arr(doc);
			if (!root)
				ret = -ENOMEM;
			for (i = 0; i < n_matches && ret == 0; i++) {
				yyjson_mut_val *item = NULL;

				ret = build_pkg_json_obj(
					doc, db, opts.scope,
					&all_pkgs[match_idxs[i]], &item);
				if (ret == 0)
					yyjson_mut_arr_add_val(root, item);
			}
		} else {
			ret = build_app_json_obj(doc, db, opts.scope,
						 &app, &root);
		}

		if (ret < 0) {
			yyjson_mut_doc_free(doc);
			goto out_free;
		}

		yyjson_mut_doc_set_root(doc, root);
		json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
		yyjson_mut_doc_free(doc);
		if (!json_str) {
			ret = -ENOMEM;
			goto out_free;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
	} else {
		if (exact_found) {
			ret = print_pkg_human(out, db, opts.scope, &exact_pkg);
		} else if (n_matches > 0) {
			for (i = 0; i < n_matches && ret == 0; i++) {
				if (i > 0)
					fprintf(out, "\n");
				ret = print_pkg_human(out, db, opts.scope,
						      &all_pkgs[match_idxs[i]]);
			}
		} else {
			ret = print_app_human(out, db, opts.scope, &app);
		}
	}

out_free:
	if (ret < 0 && !err_logged)
		fprintf(err, "rime: info failed: %s\n", strerror(-ret));
	free(match_idxs);
	rime_db_app_free(&app);
	rime_db_package_list_free(all_pkgs, n_all_pkgs);
	rime_db_package_free(&exact_pkg);
	rime_db_close(db);
out:
	return ret;
}

struct install_plan_item {
	char *name;
	char *version;
	char *recipe_path;
	bool is_root;
};

struct install_plan {
	struct install_plan_item *items;
	size_t count;
	size_t cap;
	char **visiting;
	size_t n_visiting;
};

static void install_plan_free(struct install_plan *plan)
{
	size_t i;

	if (!plan)
		return;
	for (i = 0; i < plan->count; i++) {
		free(plan->items[i].name);
		free(plan->items[i].version);
		free(plan->items[i].recipe_path);
	}
	free(plan->items);
	for (i = 0; i < plan->n_visiting; i++)
		free(plan->visiting[i]);
	free(plan->visiting);
	memset(plan, 0, sizeof(*plan));
}

static bool install_plan_has(const struct install_plan *plan, const char *name)
{
	size_t i;

	for (i = 0; i < plan->count; i++) {
		if (strcmp(plan->items[i].name, name) == 0)
			return true;
	}
	return false;
}

static bool install_plan_is_visiting(const struct install_plan *plan,
				     const char *name)
{
	size_t i;

	for (i = 0; i < plan->n_visiting; i++) {
		if (strcmp(plan->visiting[i], name) == 0)
			return true;
	}
	return false;
}

static int install_plan_add(struct install_plan *plan, const char *name,
			    const char *version, const char *recipe_path,
			    bool is_root)
{
	struct install_plan_item *tmp;
	size_t new_cap;

	if (plan->count == plan->cap) {
		new_cap = plan->cap ? plan->cap * 2 : 8;
		tmp = realloc(plan->items, new_cap * sizeof(*tmp));
		if (!tmp)
			return -ENOMEM;
		plan->items = tmp;
		plan->cap = new_cap;
	}

	plan->items[plan->count].name = strdup(name);
	plan->items[plan->count].version = strdup(version ? version : "");
	plan->items[plan->count].recipe_path = strdup(recipe_path);
	plan->items[plan->count].is_root = is_root;
	if (!plan->items[plan->count].name ||
	    !plan->items[plan->count].version ||
	    !plan->items[plan->count].recipe_path) {
		free(plan->items[plan->count].name);
		free(plan->items[plan->count].version);
		free(plan->items[plan->count].recipe_path);
		return -ENOMEM;
	}
	plan->count++;
	return 0;
}

static bool pkg_is_installed(const struct rime_db_package *installed,
			     size_t n_installed, const char *name)
{
	size_t i;

	for (i = 0; i < n_installed; i++) {
		if (installed[i].name && strcmp(installed[i].name, name) == 0)
			return true;
	}
	return false;
}

static int resolve_recipe_deps_dfs(const struct rime_paths *paths,
				   const struct rime_recipe *rec,
				   const char *recipe_path,
				   bool is_root,
				   const struct rime_db_package *installed,
				   size_t n_installed,
				   struct install_plan *plan,
				   char *err_buf, size_t err_cap)
{
	int ret = 0;
	const struct rime_str_list *lists[3];
	size_t li;
	size_t i;
	char **tmp_vis;
	char *vis_copy;

	if (install_plan_has(plan, rec->package.name))
		return 0;
	if (install_plan_is_visiting(plan, rec->package.name)) {
		snprintf(err_buf, err_cap,
			 "dependency cycle detected involving '%s'",
			 rec->package.name);
		return -ELOOP;
	}

	vis_copy = strdup(rec->package.name);
	if (!vis_copy)
		return -ENOMEM;
	tmp_vis = realloc(plan->visiting,
			  (plan->n_visiting + 1) * sizeof(*tmp_vis));
	if (!tmp_vis) {
		free(vis_copy);
		return -ENOMEM;
	}
	plan->visiting = tmp_vis;
	plan->visiting[plan->n_visiting++] = vis_copy;

	if (rec->package.kind == RIME_RECIPE_CLI) {
		lists[0] = &rec->u.cli.deps.build;
		lists[1] = &rec->u.cli.deps.static_deps;
		lists[2] = &rec->u.cli.deps.dynamic;

		for (li = 0; li < 3; li++) {
			for (i = 0; i < lists[li]->count; i++) {
				const char *dep_name = lists[li]->items[i];
				char dep_path[PATH_MAX];
				struct rime_recipe dep_rec;
				const char *slash = strrchr(recipe_path, '/');
				bool found_sibling = false;

				if (!dep_name || !dep_name[0])
					continue;
				if (pkg_is_installed(installed, n_installed,
						     dep_name))
					continue;
				if (install_plan_has(plan, dep_name))
					continue;

				if (slash) {
					size_t dir_len =
						(size_t)(slash - recipe_path);
					struct stat st;

					if (dir_len + 1 + strlen(dep_name) + 6 <=
					    sizeof(dep_path)) {
						snprintf(dep_path,
							 sizeof(dep_path),
							 "%.*s/%s.toml",
							 (int)dir_len,
							 recipe_path, dep_name);
						if (stat(dep_path, &st) == 0 &&
						    S_ISREG(st.st_mode))
							found_sibling = true;
					}
				}

				if (!found_sibling) {
					ret = rime_registry_resolve(
						paths, dep_name, dep_path,
						sizeof(dep_path), err_buf,
						err_cap);
					if (ret < 0)
						goto out_pop;
				}

				rime_recipe_init(&dep_rec, RIME_RECIPE_CLI);
				ret = rime_recipe_load_file(dep_path, &dep_rec,
							    err_buf, err_cap);
				if (ret < 0) {
					rime_recipe_free(&dep_rec);
					goto out_pop;
				}

				ret = resolve_recipe_deps_dfs(paths, &dep_rec,
							      dep_path, false,
							      installed,
							      n_installed,
							      plan, err_buf,
							      err_cap);
				rime_recipe_free(&dep_rec);
				if (ret < 0)
					goto out_pop;
			}
		}
	}

	ret = install_plan_add(plan, rec->package.name,
			       rec->package.upstream_version,
			       recipe_path, is_root);

out_pop:
	free(plan->visiting[--plan->n_visiting]);
	return ret;
}

static int cmd_install(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	struct rime_paths paths;
	struct rime_recipe rec;
	char resolved_path[PATH_MAX];
	const char *recipe_path = pos[0];
	struct stat st;
	char err_buf[512] = { 0 };

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 1, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, true, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	if (n_pos != 1) {
		fprintf(err, "rime: install requires <recipe.toml>\n");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	recipe_path = pos[0];
	{
		size_t arg_len = strlen(pos[0]);
		bool is_reg = (stat(pos[0], &st) == 0 && S_ISREG(st.st_mode));
		bool looks_like_path = (strchr(pos[0], '/') != NULL ||
					(arg_len >= 5 &&
					 strcmp(pos[0] + arg_len - 5, ".toml") == 0));

		if (!is_reg && !looks_like_path) {
			ret = rime_registry_resolve(&paths, pos[0],
						    resolved_path,
						    sizeof(resolved_path),
						    err_buf, sizeof(err_buf));
			if (ret < 0) {
				fprintf(err, "rime: install failed: %s\n",
					err_buf[0] ? err_buf : strerror(-ret));
				goto out;
			}
			recipe_path = resolved_path;
		}
	}

	rime_recipe_init(&rec, RIME_RECIPE_CLI);
	ret = rime_recipe_load_file(recipe_path, &rec, err_buf, sizeof(err_buf));
	if (ret < 0) {
		rime_recipe_free(&rec);
		fprintf(err, "rime: install failed: %s\n",
			err_buf[0] ? err_buf : strerror(-ret));
		goto out;
	}

	if (rec.package.kind == RIME_RECIPE_CASK) {
		rime_recipe_free(&rec);
		ret = rime_cask_install_recipe_file(&paths, recipe_path,
						    opts.force,
						    opts.no_quarantine,
						    err_buf, sizeof(err_buf));
		if (ret < 0) {
			fprintf(err, "rime: install failed: %s\n",
				err_buf[0] ? err_buf : strerror(-ret));
			goto out;
		}
	} else {
		struct rime_db *db = NULL;
		struct rime_db_package *installed = NULL;
		size_t n_installed = 0;
		struct install_plan plan = { 0 };
		size_t i;

		if (opts.no_quarantine) {
			rime_recipe_free(&rec);
			fprintf(err,
				"rime: --no-quarantine is only valid for cask recipes\n");
			ret = -EINVAL;
			goto out;
		}

		if (rime_db_open(&db, paths.db_path, true) == 0) {
			(void)rime_db_list_packages(db, &installed,
						    &n_installed);
			rime_db_close(db);
			db = NULL;
		}

		ret = resolve_recipe_deps_dfs(&paths, &rec, recipe_path, true,
					      installed, n_installed, &plan,
					      err_buf, sizeof(err_buf));
		rime_recipe_free(&rec);
		rime_db_package_list_free(installed, n_installed);

		if (ret < 0) {
			install_plan_free(&plan);
			fprintf(err, "rime: install failed: %s\n",
				err_buf[0] ? err_buf : strerror(-ret));
			goto out;
		}

		if (plan.count > 1) {
			fprintf(out, "Packages to install (%zu):\n",
				plan.count);
			for (i = 0; i < plan.count; i++) {
				fprintf(out, "  %s %s%s\n",
					plan.items[i].name,
					plan.items[i].version[0] ?
						plan.items[i].version : "",
					plan.items[i].is_root ? "" :
						" (dependency)");
			}
			if (!opts.yes) {
				char answer[32] = { 0 };
				char *p;

				fprintf(out,
					"Proceed with installation? [y/N] ");
				fflush(out);
				if (!fgets(answer, sizeof(answer), stdin)) {
					fprintf(out, "Installation aborted.\n");
					install_plan_free(&plan);
					ret = 0;
					goto out;
				}
				p = answer;
				while (*p == ' ' || *p == '\t')
					p++;
				if (*p != 'y' && *p != 'Y') {
					fprintf(out, "Installation aborted.\n");
					install_plan_free(&plan);
					ret = 0;
					goto out;
				}
			}
		}

		for (i = 0; i < plan.count; i++) {
			ret = rime_store_install_recipe_file(
				&paths, plan.items[i].recipe_path, opts.force,
				err_buf, sizeof(err_buf));
			if (ret < 0) {
				fprintf(err, "rime: install failed: %s\n",
					err_buf[0] ? err_buf : strerror(-ret));
				install_plan_free(&plan);
				goto out;
			}
			if (!plan.items[i].is_root) {
				struct rime_db *dep_db = NULL;
				struct rime_db_package *pkgs = NULL;
				size_t n_pkgs = 0;
				size_t j;

				if (rime_db_open(&dep_db, paths.db_path,
						 false) == 0) {
					if (rime_db_list_packages(dep_db, &pkgs,
								  &n_pkgs) ==
					    0) {
						for (j = 0; j < n_pkgs; j++) {
							if (pkgs[j].name &&
							    strcmp(pkgs[j].name,
								   plan.items[i]
									   .name) ==
								    0) {
								(void)rime_db_set_installed_on_request(
									dep_db,
									pkgs[j].store_id,
									false);
								break;
							}
						}
						rime_db_package_list_free(
							pkgs, n_pkgs);
					}
					rime_db_close(dep_db);
				}
			}
		}
		install_plan_free(&plan);
	}

	fprintf(out, "Installed '%s' in %s scope\n",
		pos[0], rime_scope_name(opts.scope));
out:
	return ret;
}

static int target_is_installed_cask(const struct rime_paths *paths,
				    const char *target, bool *out_is_cask)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_app app = { 0 };
	bool found = false;
	struct stat st;

	*out_is_cask = false;
	if (lstat(paths->db_path, &st) < 0) {
		if (errno != ENOENT)
			ret = -errno;
		goto out;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0)
		goto out;

	ret = rime_db_get_app(db, target, &app, &found);
	if (ret == 0 && found)
		*out_is_cask = true;

	rime_db_app_free(&app);
	rime_db_close(db);
out:
	return ret;
}

static int cmd_remove(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	struct rime_paths paths;
	bool is_cask = false;
	char err_buf[512] = { 0 };

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 1, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, true, false, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	if (n_pos != 1) {
		fprintf(err, "rime: remove requires <pkg>\n");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	ret = target_is_installed_cask(&paths, pos[0], &is_cask);
	if (ret < 0) {
		fprintf(err, "rime: remove failed: failed to open database '%s': %s\n",
			paths.db_path, strerror(-ret));
		goto out;
	}

	if (is_cask) {
		ret = rime_cask_remove(&paths, pos[0], opts.force, opts.zap,
				       err_buf, sizeof(err_buf));
	} else if (opts.zap) {
		fprintf(err,
			"rime: remove failed: --zap is only supported for installed casks\n");
		ret = -EINVAL;
		goto out;
	} else {
		ret = rime_store_remove_pkg(&paths, pos[0], opts.force,
					    err_buf, sizeof(err_buf));
	}

	if (ret < 0) {
		fprintf(err, "rime: remove failed: %s\n",
			err_buf[0] ? err_buf : strerror(-ret));
		goto out;
	}

	fprintf(out, "Removed '%s' from %s scope\n",
		pos[0], rime_scope_name(opts.scope));
out:
	return ret;
}

static int build_gc_json(enum rime_scope scope, const struct rime_gc_result *res,
			 char **out_json)
{
	int ret = 0;
	yyjson_mut_doc *doc = NULL;
	yyjson_mut_val *root;
	yyjson_mut_val *arr;
	char *str = NULL;
	size_t i;
	bool ok = true;

	*out_json = NULL;
	doc = yyjson_mut_doc_new(NULL);
	if (!doc) {
		ret = -ENOMEM;
		goto out;
	}
	root = yyjson_mut_obj(doc);
	arr = yyjson_mut_arr(doc);
	if (!root || !arr) {
		ret = -ENOMEM;
		goto out_free;
	}
	yyjson_mut_doc_set_root(doc, root);

	ok = ok && yyjson_mut_obj_add_strcpy(doc, root, "scope",
					     rime_scope_name(scope));
	ok = ok && yyjson_mut_obj_add_uint(doc, root, "removed_count",
					   res->removed_count);
	ok = ok && yyjson_mut_obj_add_uint(doc, root, "kept_count",
					   res->kept_count);
	for (i = 0; i < res->removed_count && ok; i++)
		ok = ok && yyjson_mut_arr_add_strcpy(doc, arr,
						     res->removed_ids[i]);
	ok = ok && yyjson_mut_obj_add_val(doc, root, "removed_store_ids", arr);
	if (!ok) {
		ret = -ENOMEM;
		goto out_free;
	}

	str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
	if (!str) {
		ret = -ENOMEM;
		goto out_free;
	}
	*out_json = str;
out_free:
	yyjson_mut_doc_free(doc);
out:
	return ret;
}

static int cmd_gc(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	struct rime_paths paths;
	struct rime_gc_result res = { 0 };
	char err_buf[512] = { 0 };
	size_t i;

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 0, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, false, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	ret = rime_store_gc(&paths, &res, err_buf, sizeof(err_buf));
	if (ret < 0) {
		fprintf(err, "rime: gc failed: %s\n",
			err_buf[0] ? err_buf : strerror(-ret));
		goto out_free;
	}

	if (opts.json) {
		char *json_str = NULL;

		ret = build_gc_json(opts.scope, &res, &json_str);
		if (ret < 0) {
			fprintf(err, "rime: gc json failed: %s\n",
				strerror(-ret));
			goto out_free;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
	} else {
		fprintf(out, "GC (%s): removed %zu, kept %zu\n",
			rime_scope_name(opts.scope),
			res.removed_count, res.kept_count);
		for (i = 0; i < res.removed_count; i++)
			fprintf(out, "  removed %s\n", res.removed_ids[i]);
	}

out_free:
	rime_gc_result_free(&res);
out:
	return ret;
}

static int cmd_verify(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char *pos[1] = { NULL };
	size_t n_pos = 0;
	struct rime_paths paths;
	struct rime_verify_result store_res = { 0 };
	struct rime_cask_verify_result cask_res = { 0 };
	char store_err[512] = { 0 };
	char cask_err[512] = { 0 };
	char combined_err[512] = { 0 };
	int sret;
	int cret;
	int vret;
	size_t total_failures;

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 0, &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, false, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out;
	}

	sret = rime_store_verify(&paths, &store_res,
				 store_err, sizeof(store_err));
	cret = rime_cask_verify(&paths, &cask_res, cask_err, sizeof(cask_err));
	vret = (sret < 0) ? sret : cret;
	total_failures = store_res.failures + cask_res.failures;

	if (store_err[0])
		snprintf(combined_err, sizeof(combined_err), "%s", store_err);
	else if (cask_err[0])
		snprintf(combined_err, sizeof(combined_err), "%s", cask_err);

	if (opts.json) {
		yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
		char *json_str = NULL;
		bool ok = doc && root;

		if (ok) {
			yyjson_mut_doc_set_root(doc, root);
			ok = ok && yyjson_mut_obj_add_strcpy(
				doc, root, "scope",
				rime_scope_name(opts.scope));
			ok = ok && yyjson_mut_obj_add_uint(
				doc, root, "packages_checked",
				store_res.packages_checked);
			ok = ok && yyjson_mut_obj_add_uint(
				doc, root, "apps_checked",
				cask_res.apps_checked);
			ok = ok && yyjson_mut_obj_add_uint(
				doc, root, "apps_drifted",
				cask_res.apps_drifted);
			ok = ok && yyjson_mut_obj_add_uint(
				doc, root, "failures", total_failures);
			if (combined_err[0])
				ok = ok && yyjson_mut_obj_add_strcpy(
					doc, root, "error", combined_err);
		}
		if (!ok) {
			yyjson_mut_doc_free(doc);
			fprintf(err, "rime: verify json failed: %s\n",
				strerror(ENOMEM));
			ret = -ENOMEM;
			goto out;
		}
		json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
		yyjson_mut_doc_free(doc);
		if (!json_str) {
			fprintf(err, "rime: verify json failed: %s\n",
				strerror(ENOMEM));
			ret = -ENOMEM;
			goto out;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
	} else if (vret == 0) {
		fprintf(out,
			"Verified %zu package(s) and %zu cask(s) in %s scope: OK",
			store_res.packages_checked, cask_res.apps_checked,
			rime_scope_name(opts.scope));
		if (cask_res.apps_drifted > 0)
			fprintf(out, " (%zu drifted on disk)",
				cask_res.apps_drifted);
		fprintf(out, "\n");
	}

	if (vret < 0) {
		fprintf(err, "rime: verify failed: %s\n",
			combined_err[0] ? combined_err : strerror(-vret));
		ret = vret;
	}
out:
	return ret;
}

static int build_outdated_json(enum rime_scope scope,
			       const struct rime_outdated_entry *entries,
			       size_t n_entries, char **out_json)
{
	int ret = 0;
	yyjson_mut_doc *doc = NULL;
	yyjson_mut_val *root;
	yyjson_mut_val *arr;
	char *str = NULL;
	size_t i;
	bool ok = true;

	*out_json = NULL;
	doc = yyjson_mut_doc_new(NULL);
	if (!doc) {
		ret = -ENOMEM;
		goto out;
	}
	root = yyjson_mut_obj(doc);
	arr = yyjson_mut_arr(doc);
	if (!root || !arr) {
		ret = -ENOMEM;
		goto out_free;
	}
	yyjson_mut_doc_set_root(doc, root);

	ok = ok && yyjson_mut_obj_add_strcpy(doc, root, "scope",
					     rime_scope_name(scope));
	for (i = 0; i < n_entries && ok; i++) {
		const struct rime_outdated_entry *e = &entries[i];
		yyjson_mut_val *obj = yyjson_mut_obj(doc);

		if (!obj) {
			ok = false;
			break;
		}
		ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "token",
						     e->token);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "install_type",
						     e->install_type);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "target_path",
						     e->target_path);
		ok = ok && json_add_str_or_null(doc, obj, "bundle_id",
						e->bundle_id);
		ok = ok && yyjson_mut_obj_add_strcpy(
			doc, obj, "installed_upstream_version",
			e->installed_upstream_version);
		ok = ok && json_add_str_or_null(
			doc, obj, "recipe_upstream_version",
			e->recipe_upstream_version);
		ok = ok && json_add_str_or_null(
			doc, obj, "recorded_bundle_short_version",
			e->recorded_short_version);
		ok = ok && json_add_str_or_null(
			doc, obj, "recorded_bundle_version",
			e->recorded_bundle_version);
		ok = ok && json_add_str_or_null(
			doc, obj, "live_bundle_short_version",
			e->live_short_version);
		ok = ok && json_add_str_or_null(
			doc, obj, "live_bundle_version",
			e->live_bundle_version);
		ok = ok && yyjson_mut_obj_add_bool(doc, obj, "auto_updates",
						   e->auto_updates);
		ok = ok && yyjson_mut_obj_add_bool(doc, obj, "self_updated",
						   e->self_updated);
		ok = ok && yyjson_mut_obj_add_bool(doc, obj, "outdated",
						   e->outdated);
		ok = ok && yyjson_mut_obj_add_bool(
			doc, obj, "downgrade_blocked", e->downgrade_blocked);
		ok = ok && yyjson_mut_obj_add_bool(doc, obj, "missing",
						   e->missing);
		ok = ok && yyjson_mut_obj_add_strcpy(doc, obj, "status",
						     e->status);
		ok = ok && yyjson_mut_arr_add_val(arr, obj);
	}
	ok = ok && yyjson_mut_obj_add_val(doc, root, "apps", arr);
	if (!ok) {
		ret = -ENOMEM;
		goto out_free;
	}

	str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
	if (!str) {
		ret = -ENOMEM;
		goto out_free;
	}
	*out_json = str;
out_free:
	yyjson_mut_doc_free(doc);
out:
	return ret;
}

static int cmd_outdated(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts = { .scope = RIME_SCOPE_USER };
	const char **pos = NULL;
	size_t n_pos = 0;
	struct rime_paths paths;
	struct rime_outdated_entry *entries = NULL;
	size_t n_entries = 0;
	char err_buf[512] = { 0 };
	size_t i;

	if (argc > 2) {
		pos = calloc((size_t)(argc - 2), sizeof(*pos));
		if (!pos) {
			ret = -ENOMEM;
			goto out;
		}
	}

	ret = parse_common_flags(argc, argv, 2, &opts, pos,
				 argc > 2 ? (size_t)(argc - 2) : 0,
				 &n_pos, err);
	if (ret == 0)
		ret = validate_cmd_flags(&opts, false, false, err);
	if (ret < 0)
		goto out_free_pos;

	if (opts.help) {
		print_usage(out);
		goto out_free_pos;
	}

	if (opts.version) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
		goto out_free_pos;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime: failed to resolve %s scope paths\n",
			rime_scope_name(opts.scope));
		goto out_free_pos;
	}

	ret = rime_cask_outdated(&paths, pos, n_pos, &entries, &n_entries,
				 err_buf, sizeof(err_buf));
	if (ret < 0) {
		fprintf(err, "rime: outdated failed: %s\n",
			err_buf[0] ? err_buf : strerror(-ret));
		goto out_free_pos;
	}

	if (opts.json) {
		char *json_str = NULL;

		ret = build_outdated_json(opts.scope, entries, n_entries,
					  &json_str);
		if (ret < 0) {
			fprintf(err, "rime: outdated json failed: %s\n",
				strerror(-ret));
			goto out_free;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
	} else {
		fprintf(out, "Outdated check (%s, %zu cask(s)):\n",
			rime_scope_name(opts.scope), n_entries);
		for (i = 0; i < n_entries; i++) {
			const struct rime_outdated_entry *e = &entries[i];

			fprintf(out,
				"  %-18s installed=%s recipe=%s live=%s (%s) [%s]\n",
				e->token,
				e->installed_upstream_version,
				e->recipe_upstream_version ?
				e->recipe_upstream_version : "-",
				e->live_short_version ?
				e->live_short_version : "-",
				e->live_bundle_version ?
				e->live_bundle_version : "-",
				e->status);
		}
	}

out_free:
	rime_outdated_entry_list_free(entries, n_entries);
out_free_pos:
	free(pos);
out:
	return ret;
}

static int cmd_import(int argc, char *const *argv, FILE *out, FILE *err)
{
	int ret = 0;
	enum rime_scope scope = RIME_SCOPE_USER;
	const char *kind = NULL;
	const char *target = NULL;
	const char *out_path = NULL;
	char *toml_buf = NULL;
	size_t toml_len = 0;
	char errbuf[256];
	int i;

	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 ||
		    strcmp(argv[i], "--help") == 0) {
			print_import_usage(out);
			goto out;
		} else if (strcmp(argv[i], "-o") == 0) {
			if (i + 1 >= argc) {
				fprintf(err, "rime import: -o requires a path\n");
				ret = -EINVAL;
				goto out;
			}
			out_path = argv[++i];
		} else if (strncmp(argv[i], "-o=", 3) == 0) {
			out_path = argv[i] + 3;
		} else if (strncmp(argv[i], "--scope=", 8) == 0) {
			if (parse_scope_value(argv[i] + 8, &scope) < 0) {
				fprintf(err,
					"rime import: invalid scope '%s' (expected user or global)\n",
					argv[i] + 8);
				ret = -EINVAL;
				goto out;
			}
		} else if (strcmp(argv[i], "--scope") == 0) {
			if (i + 1 >= argc ||
			    parse_scope_value(argv[i + 1], &scope) < 0) {
				fprintf(err,
					"rime import: --scope requires 'user' or 'global'\n");
				ret = -EINVAL;
				goto out;
			}
			i++;
		} else if (argv[i][0] == '-') {
			fprintf(err, "rime import: unknown option '%s'\n",
				argv[i]);
			ret = -EINVAL;
			goto out;
		} else if (!kind) {
			kind = argv[i];
		} else if (!target) {
			target = argv[i];
		} else {
			fprintf(err, "rime import: unexpected argument '%s'\n",
				argv[i]);
			ret = -EINVAL;
			goto out;
		}
	}

	if (!kind || !target) {
		print_import_usage(err);
		ret = -EINVAL;
		goto out;
	}

	errbuf[0] = '\0';
	if (strcmp(kind, "brew-cask") == 0) {
		ret = rime_import_brew_cask(target, &toml_buf, &toml_len,
					    errbuf, sizeof(errbuf));
	} else if (strcmp(kind, "brew-formula") == 0) {
		ret = rime_import_brew_formula(target, &toml_buf, &toml_len,
					       errbuf, sizeof(errbuf));
	} else if (strcmp(kind, "nix") == 0) {
		char resolved_target[PATH_MAX];
		const char *nix_target = target;

		if (!out_path && realpath(target, resolved_target) != NULL)
			nix_target = resolved_target;

		ret = rime_import_nix(nix_target, &toml_buf, &toml_len,
				      errbuf, sizeof(errbuf));
	} else {
		fprintf(err, "rime import: unknown importer '%s'\n", kind);
		ret = -EINVAL;
		goto out;
	}

	if (ret != 0) {
		fprintf(err, "rime import: %s\n",
			errbuf[0] ? errbuf : strerror(-ret));
		goto out;
	}

	if (out_path) {
		char tmp_path[PATH_MAX];
		mode_t um;
		int n;
		int fd;
		FILE *fp;

		n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX",
			     out_path);
		if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
			ret = -ENAMETOOLONG;
			fprintf(err, "rime import: output path too long\n");
			goto out_free;
		}

		fd = mkstemp(tmp_path);
		if (fd < 0) {
			ret = -errno;
			fprintf(err, "rime import: failed to create temp file for %s: %s\n",
				out_path, strerror(-ret));
			goto out_free;
		}

		um = umask(0);
		umask(um);
		if (fchmod(fd, 0666 & ~um) != 0) {
			ret = -errno;
			close(fd);
			unlink(tmp_path);
			fprintf(err, "rime import: failed to set mode on %s: %s\n",
				out_path, strerror(-ret));
			goto out_free;
		}

		fp = fdopen(fd, "wb");
		if (!fp) {
			ret = -errno;
			close(fd);
			unlink(tmp_path);
			fprintf(err, "rime import: failed to open %s: %s\n",
				out_path, strerror(-ret));
			goto out_free;
		}

		if (toml_len > 0 && fwrite(toml_buf, 1, toml_len, fp) != toml_len) {
			ret = -EIO;
			fclose(fp);
			unlink(tmp_path);
			fprintf(err, "rime import: failed to write %s\n", out_path);
			goto out_free;
		}

		if (fclose(fp) != 0) {
			ret = -errno;
			unlink(tmp_path);
			fprintf(err, "rime import: failed to close %s: %s\n",
				out_path, strerror(-ret));
			goto out_free;
		}

		if (rename(tmp_path, out_path) != 0) {
			ret = -errno;
			unlink(tmp_path);
			fprintf(err, "rime import: failed to rename %s: %s\n",
				out_path, strerror(-ret));
			goto out_free;
		}
	} else {
		struct rime_paths paths;
		char reg_path[PATH_MAX];

		ret = rime_paths_init(&paths, scope);
		if (ret < 0) {
			fprintf(err, "rime import: failed to init paths: %s\n",
				strerror(-ret));
			goto out_free;
		}

		ret = rime_paths_ensure_dirs(&paths);
		if (ret < 0) {
			fprintf(err,
				"rime import: failed to create registry dirs: %s\n",
				strerror(-ret));
			goto out_free;
		}

		errbuf[0] = '\0';
		ret = rime_registry_local_add(&paths, toml_buf, reg_path,
					      sizeof(reg_path),
					      errbuf, sizeof(errbuf));
		if (ret < 0) {
			fprintf(err, "rime import: %s\n",
				errbuf[0] ? errbuf : strerror(-ret));
			goto out_free;
		}

		fprintf(out, "Registered recipe: %s\n", reg_path);
	}

out_free:
	free(toml_buf);
out:
	return ret;
}

static void print_registry_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  rime registry add <name> <url> [--type=http|brew|nixpkgs] [--scope=user|global]\n"
		"  rime registry remove <name> [--scope=user|global]\n"
		"  rime registry list [--scope=user|global] [--json]\n");
}

static int cmd_registry(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts;
	const char *pos[4];
	size_t n_pos = 0;
	struct rime_paths paths;
	char errbuf[256] = { 0 };

	memset(&opts, 0, sizeof(opts));
	opts.scope = RIME_SCOPE_USER;

	ret = parse_common_flags(argc, argv, 2, &opts, pos, 4, &n_pos, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_registry_usage(out);
		goto out;
	}

	if (n_pos == 0) {
		print_registry_usage(err);
		ret = -EINVAL;
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime registry: failed to init paths: %s\n",
			strerror(-ret));
		goto out;
	}

	ret = rime_paths_ensure_dirs(&paths);
	if (ret < 0) {
		fprintf(err, "rime registry: failed to create dirs: %s\n",
			strerror(-ret));
		goto out;
	}

	if (strcmp(pos[0], "add") == 0) {
		if (opts.json) {
			fprintf(err,
				"rime registry add: --json is only supported for 'list'\n");
			ret = -EINVAL;
			goto out;
		}
		if (n_pos != 3) {
			fprintf(err,
				"rime registry add: expected <name> <url>\n");
			ret = -EINVAL;
			goto out;
		}
		if (opts.type_str) {
			enum rime_registry_type reg_type;

			if (rime_registry_type_from_str(opts.type_str,
						       &reg_type) < 0) {
				fprintf(err,
					"rime registry add: invalid type '%s' (expected http, brew, or nixpkgs)\n",
					opts.type_str);
				ret = -EINVAL;
				goto out;
			}
			ret = rime_registry_add_typed(&paths, pos[1], pos[2],
						      reg_type,
						      errbuf, sizeof(errbuf));
		} else {
			ret = rime_registry_add(&paths, pos[1], pos[2],
						errbuf, sizeof(errbuf));
		}
		if (ret < 0) {
			fprintf(err, "rime registry add: %s\n",
				errbuf[0] ? errbuf : strerror(-ret));
			goto out;
		}
		fprintf(out, "Added registry '%s' (%s)\n", pos[1], pos[2]);
	} else if (strcmp(pos[0], "remove") == 0) {
		if (opts.type_str) {
			fprintf(err,
				"rime registry remove: --type is only supported for 'add'\n");
			ret = -EINVAL;
			goto out;
		}
		if (opts.json) {
			fprintf(err,
				"rime registry remove: --json is only supported for 'list'\n");
			ret = -EINVAL;
			goto out;
		}
		if (n_pos != 2) {
			fprintf(err,
				"rime registry remove: expected <name>\n");
			ret = -EINVAL;
			goto out;
		}
		ret = rime_registry_remove(&paths, pos[1],
					   errbuf, sizeof(errbuf));
		if (ret < 0) {
			fprintf(err, "rime registry remove: %s\n",
				errbuf[0] ? errbuf : strerror(-ret));
			goto out;
		}
		fprintf(out, "Removed registry '%s'\n", pos[1]);
	} else if (strcmp(pos[0], "list") == 0) {
		struct rime_registry_entry *entries = NULL;
		size_t count = 0;
		size_t i;

		if (opts.type_str) {
			fprintf(err,
				"rime registry list: --type is only supported for 'add'\n");
			ret = -EINVAL;
			goto out;
		}

		if (n_pos != 1) {
			fprintf(err,
				"rime registry list: unexpected arguments\n");
			ret = -EINVAL;
			goto out;
		}
		ret = rime_registry_list(&paths, &entries, &count,
					 errbuf, sizeof(errbuf));
		if (ret < 0) {
			fprintf(err, "rime registry list: %s\n",
				errbuf[0] ? errbuf : strerror(-ret));
			goto out;
		}

		if (opts.json) {
			yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
			yyjson_mut_val *arr = doc ? yyjson_mut_arr(doc) : NULL;
			char *json_str = NULL;

			if (!doc || !arr) {
				yyjson_mut_doc_free(doc);
				rime_registry_entries_free(entries, count);
				ret = -ENOMEM;
				goto out;
			}
			yyjson_mut_doc_set_root(doc, arr);
			for (i = 0; i < count; i++) {
				yyjson_mut_val *obj = yyjson_mut_obj(doc);

				if (!obj ||
				    !yyjson_mut_obj_add_strcpy(doc, obj, "name",
							       entries[i].name) ||
				    !yyjson_mut_obj_add_strcpy(doc, obj, "url",
							       entries[i].url) ||
				    !yyjson_mut_obj_add_strcpy(doc, obj, "type",
							       rime_registry_type_str(entries[i].type)) ||
				    !yyjson_mut_obj_add_bool(doc, obj, "enabled",
							     entries[i].enabled) ||
				    !yyjson_mut_arr_append(arr, obj)) {
					yyjson_mut_doc_free(doc);
					rime_registry_entries_free(entries, count);
					ret = -ENOMEM;
					goto out;
				}
			}
			json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
			yyjson_mut_doc_free(doc);
			if (!json_str) {
				rime_registry_entries_free(entries, count);
				ret = -ENOMEM;
				goto out;
			}
			fprintf(out, "%s\n", json_str);
			free(json_str);
		} else {
			if (count == 0) {
				fprintf(out, "No remote registries configured.\n");
			} else {
				for (i = 0; i < count; i++) {
					fprintf(out, "%s\t%s\t%s\t%s\n",
						entries[i].name,
						rime_registry_type_str(entries[i].type),
						entries[i].enabled ? "enabled" : "disabled",
						entries[i].url);
				}
			}
		}
		rime_registry_entries_free(entries, count);
	} else {
		fprintf(err, "rime registry: unknown subcommand '%s'\n",
			pos[0]);
		print_registry_usage(err);
		ret = -EINVAL;
	}

out:
	return ret;
}

static const char *update_status_str(enum rime_update_status st)
{
	switch (st) {
	case RIME_UPDATE_UP_TO_DATE:
		return "up_to_date";
	case RIME_UPDATE_UPDATED:
		return "updated";
	case RIME_UPDATE_SKIPPED:
		return "skipped";
	case RIME_UPDATE_ERROR:
		return "error";
	default:
		return "unknown";
	}
}

static int cmd_update(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	struct cli_opts opts;
	struct rime_paths paths;
	struct rime_update_result *results = NULL;
	size_t count = 0;
	size_t i;
	bool has_error = false;
	char errbuf[256] = { 0 };

	memset(&opts, 0, sizeof(opts));
	opts.scope = RIME_SCOPE_USER;

	ret = parse_common_flags(argc, argv, 2, &opts, NULL, 0, NULL, err);
	if (ret < 0)
		goto out;

	if (opts.help) {
		print_usage(out);
		goto out;
	}

	ret = rime_paths_init(&paths, opts.scope);
	if (ret < 0) {
		fprintf(err, "rime update: failed to init paths: %s\n",
			strerror(-ret));
		goto out;
	}

	ret = rime_paths_ensure_dirs(&paths);
	if (ret < 0) {
		fprintf(err, "rime update: failed to create dirs: %s\n",
			strerror(-ret));
		goto out;
	}

	ret = rime_registry_update_all(&paths, &results, &count,
				       errbuf, sizeof(errbuf));
	if (ret < 0) {
		fprintf(err, "rime update: %s\n",
			errbuf[0] ? errbuf : strerror(-ret));
		goto out;
	}

	for (i = 0; i < count; i++) {
		if (results[i].status == RIME_UPDATE_ERROR)
			has_error = true;
	}

	if (opts.json) {
		yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *arr = doc ? yyjson_mut_arr(doc) : NULL;
		char *json_str = NULL;

		if (!doc || !arr) {
			yyjson_mut_doc_free(doc);
			ret = -ENOMEM;
			goto out_free;
		}
		yyjson_mut_doc_set_root(doc, arr);

		for (i = 0; i < count; i++) {
			yyjson_mut_val *obj = yyjson_mut_obj(doc);
			const char *kind_s = results[i].kind == RIME_UPDATE_LOCAL ?
					     "local" : "remote";

			if (!obj ||
			    !yyjson_mut_obj_add_strcpy(doc, obj, "kind", kind_s) ||
			    !yyjson_mut_obj_add_strcpy(doc, obj, "name",
						       results[i].name ? results[i].name : "") ||
			    !yyjson_mut_obj_add_strcpy(doc, obj, "status",
						       update_status_str(results[i].status)) ||
			    !json_add_str_or_null(doc, obj, "old_version",
						  results[i].old_version) ||
			    !json_add_str_or_null(doc, obj, "new_version",
						  results[i].new_version) ||
			    !json_add_str_or_null(doc, obj, "message",
						  results[i].message) ||
			    !yyjson_mut_arr_append(arr, obj)) {
				yyjson_mut_doc_free(doc);
				ret = -ENOMEM;
				goto out_free;
			}
		}

		json_str = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
		yyjson_mut_doc_free(doc);
		if (!json_str) {
			ret = -ENOMEM;
			goto out_free;
		}
		fprintf(out, "%s\n", json_str);
		free(json_str);
	} else {
		if (count == 0) {
			fprintf(out, "Nothing to update.\n");
		} else {
			for (i = 0; i < count; i++) {
				const char *kind_s = results[i].kind == RIME_UPDATE_LOCAL ?
						     "local" : "remote";

				fprintf(out, "[%s] %s: %s",
					kind_s,
					results[i].name ? results[i].name : "",
					update_status_str(results[i].status));
				if (results[i].old_version && results[i].new_version &&
				    results[i].status == RIME_UPDATE_UPDATED) {
					fprintf(out, " (%s -> %s)",
						results[i].old_version,
						results[i].new_version);
				} else if (results[i].message) {
					fprintf(out, " (%s)", results[i].message);
				}
				fprintf(out, "\n");
			}
		}
	}

	if (has_error)
		ret = -EIO;

out_free:
	rime_update_results_free(results, count);
out:
	return ret;
}

int rime_cli_run(int argc, char **argv, FILE *out, FILE *err)
{
	int ret = 0;
	const char *cmd;

	if (!out)
		out = stdout;
	if (!err)
		err = stderr;

	if (argc < 2) {
		print_usage(out);
		goto out;
	}

	cmd = argv[1];
	if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 ||
	    strcmp(cmd, "help") == 0) {
		print_usage(out);
	} else if (strcmp(cmd, "-V") == 0 || strcmp(cmd, "--version") == 0 ||
		   strcmp(cmd, "version") == 0) {
		fprintf(out, "rime %s\n", RIME_VERSION_STR);
	} else if (strcmp(cmd, "install") == 0) {
		ret = cmd_install(argc, argv, out, err);
	} else if (strcmp(cmd, "remove") == 0) {
		ret = cmd_remove(argc, argv, out, err);
	} else if (strcmp(cmd, "list") == 0) {
		ret = cmd_list(argc, argv, out, err);
	} else if (strcmp(cmd, "info") == 0) {
		ret = cmd_info(argc, argv, out, err);
	} else if (strcmp(cmd, "gc") == 0) {
		ret = cmd_gc(argc, argv, out, err);
	} else if (strcmp(cmd, "verify") == 0) {
		ret = cmd_verify(argc, argv, out, err);
	} else if (strcmp(cmd, "outdated") == 0) {
		ret = cmd_outdated(argc, argv, out, err);
	} else if (strcmp(cmd, "update") == 0) {
		ret = cmd_update(argc, argv, out, err);
	} else if (strcmp(cmd, "registry") == 0) {
		ret = cmd_registry(argc, argv, out, err);
	} else if (strcmp(cmd, "import") == 0) {
		ret = cmd_import(argc, argv, out, err);
	} else {
		fprintf(err, "rime: unknown command '%s'\n", cmd);
		print_usage(err);
		ret = -EINVAL;
	}
out:
	return ret < 0 ? 1 : 0;
}

int rime_cli_main(int argc, char **argv)
{
	return rime_cli_run(argc, argv, stdout, stderr);
}
