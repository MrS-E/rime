#include "import/nix_ast.h"
#include "core/fs.h"
#include "recipe/recipe.h"
#include "tree_sitter/api.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const TSLanguage *tree_sitter_nix(void);

#define PLACEHOLDER_SHA256 \
	"0000000000000000000000000000000000000000000000000000000000000000"

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static bool is_valid_sha256_hex(const char *s)
{
	size_t i;

	if (!s || strlen(s) != 64)
		return false;
	for (i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return false;
	}
	return true;
}

static int append_todo(char **buf, size_t *len, size_t *cap, const char *line)
{
	int ret = 0;
	size_t add_len = strlen(line);
	char *nb;
	size_t ncap;

	if (*buf && strstr(*buf, line))
		goto out;

	if (*len + add_len + 2 > *cap) {
		ncap = *cap == 0 ? 512 : *cap * 2;
		while (ncap < *len + add_len + 2)
			ncap *= 2;
		nb = realloc(*buf, ncap);
		if (!nb) {
			ret = -ENOMEM;
			goto out;
		}
		*buf = nb;
		*cap = ncap;
	}

	memcpy(*buf + *len, line, add_len);
	*len += add_len;
	(*buf)[(*len)++] = '\n';
	(*buf)[*len] = '\0';
out:
	return ret;
}

static char *node_text(TSNode node, const char *src)
{
	uint32_t start = ts_node_start_byte(node);
	uint32_t end = ts_node_end_byte(node);
	char *out;

	if (end < start)
		return strdup("");
	out = malloc((size_t)(end - start) + 1);
	if (!out)
		return NULL;
	memcpy(out, src + start, end - start);
	out[end - start] = '\0';
	return out;
}

static char *interpolate_nix_vars(const char *raw, const char *pname,
				    const char *version)
{
	const char *pats[4] = {
		"${version}", "${finalAttrs.version}",
		"${pname}", "${finalAttrs.pname}"
	};
	const char *vals[4];
	char *cur = NULL;
	int pass;

	if (!raw)
		return NULL;
	cur = strdup(raw);
	if (!cur)
		return NULL;

	vals[0] = version;
	vals[1] = version;
	vals[2] = pname;
	vals[3] = pname;

	for (pass = 0; pass < 4; pass++) {
		const char *pat = pats[pass];
		const char *val = vals[pass];
		size_t pat_len;
		size_t val_len;
		char *pos;

		if (!val || !*val)
			continue;
		pat_len = strlen(pat);
		val_len = strlen(val);

		while ((pos = strstr(cur, pat)) != NULL) {
			size_t prefix_len = (size_t)(pos - cur);
			size_t suffix_len = strlen(pos + pat_len);
			char *nb = malloc(prefix_len + val_len + suffix_len + 1);

			if (!nb) {
				free(cur);
				return NULL;
			}
			memcpy(nb, cur, prefix_len);
			memcpy(nb + prefix_len, val, val_len);
			memcpy(nb + prefix_len + val_len,
			       pos + pat_len, suffix_len + 1);
			free(cur);
			cur = nb;
		}
	}

	return cur;
}

static char *extract_string_literal(TSNode node, const char *src,
				    const char *version_hint)
{
	const char *type = ts_node_type(node);
	char *raw = NULL;
	char *res = NULL;
	size_t len;

	if (strcmp(type, "string_expression") != 0)
		return NULL;

	raw = node_text(node, src);
	if (!raw)
		return NULL;

	len = strlen(raw);
	if (len >= 2 && raw[0] == '"' && raw[len - 1] == '"') {
		raw[len - 1] = '\0';
		memmove(raw, raw + 1, len - 1);
	}

	if (version_hint && *version_hint) {
		res = interpolate_nix_vars(raw, NULL, version_hint);
		free(raw);
		return res;
	}

	return raw;
}

struct nix_extract_ctx {
	const char *src;
	struct rime_recipe *recipe;
	char *gh_owner;
	char *gh_repo;
	char *gh_rev;
	char *fetch_url;
	char *nix_hash;
	bool has_cargo_builder;
	bool has_cmake_dep;
	bool has_meson_dep;
	bool is_flake;
	bool in_src;
	bool in_meta;
	bool in_ignored;
	char *todos;
	size_t todo_len;
	size_t todo_cap;
};

static void extract_deps_expr(TSNode expr, struct nix_extract_ctx *ctx,
			      struct rime_str_list *out)
{
	const char *type = ts_node_type(expr);
	uint32_t i;
	uint32_t n;

	if (strcmp(type, "list_expression") == 0) {
		n = ts_node_named_child_count(expr);
		for (i = 0; i < n; i++) {
			TSNode child = ts_node_named_child(expr, i);
			const char *ctype = ts_node_type(child);

			if (strcmp(ctype, "variable_expression") == 0) {
				char *name = node_text(child, ctx->src);

				if (name) {
					if (strcmp(name, "cmake") == 0)
						ctx->has_cmake_dep = true;
					else if (strcmp(name, "meson") == 0)
						ctx->has_meson_dep = true;
					rime_str_list_push(out, name);
					free(name);
				}
			} else if (strcmp(ctype, "select_expression") == 0) {
				char *sel = node_text(child, ctx->src);

				if (sel) {
					const char *dot = strrchr(sel, '.');
					const char *name = dot ? dot + 1 : sel;

					rime_str_list_push(out, name);
					free(sel);
				}
			} else {
				append_todo(&ctx->todos, &ctx->todo_len,
					    &ctx->todo_cap,
					    "# TODO(rime-import): conditional or dynamic dependency expression in Nix list; review [deps]");
			}
		}
	} else if (strcmp(type, "binary_expression") == 0) {
		n = ts_node_named_child_count(expr);
		for (i = 0; i < n; i++)
			extract_deps_expr(ts_node_named_child(expr, i),
					  ctx, out);
	} else if (strcmp(type, "with_expression") == 0 ||
		   strcmp(type, "parenthesized_expression") == 0) {
		n = ts_node_named_child_count(expr);
		for (i = 0; i < n; i++) {
			TSNode child = ts_node_named_child(expr, i);

			if (strcmp(type, "with_expression") == 0 && i == 0)
				continue;
			extract_deps_expr(child, ctx, out);
		}
	} else {
		append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
			    "# TODO(rime-import): conditional or dynamic dependency expression in Nix list; review [deps]");
	}
}

static void walk_ast(TSNode node, struct nix_extract_ctx *ctx)
{
	const char *type = ts_node_type(node);
	uint32_t i;
	uint32_t n;

	if (strcmp(type, "binding") == 0) {
		TSNode attr_node = ts_node_child_by_field_name(node, "attrpath", 8);
		TSNode expr_node = ts_node_child_by_field_name(node, "expression", 10);

		if (!ts_node_is_null(attr_node) && !ts_node_is_null(expr_node)) {
			char *key = node_text(attr_node, ctx->src);
			bool prev_src = ctx->in_src;
			bool prev_meta = ctx->in_meta;
			bool prev_ignored = ctx->in_ignored;

			if (key) {
				if (strcmp(key, "inputs") == 0 &&
				    strcmp(ts_node_type(expr_node), "attrset_expression") == 0) {
					ctx->is_flake = true;
					ctx->in_ignored = true;
				} else if (strcmp(key, "outputs") == 0 &&
					   strcmp(ts_node_type(expr_node), "function_expression") == 0) {
					ctx->is_flake = true;
				} else if (strcmp(key, "passthru") == 0 ||
					   strcmp(key, "tests") == 0) {
					ctx->in_ignored = true;
				} else if (!ctx->in_ignored && strcmp(key, "src") == 0) {
					ctx->in_src = true;
				} else if (!ctx->in_ignored && strcmp(key, "meta") == 0) {
					ctx->in_meta = true;
				} else if (ctx->in_ignored) {
					/* skip */
				} else if (ctx->in_src) {
					if (strcmp(key, "owner") == 0 && !ctx->gh_owner) {
						ctx->gh_owner = extract_string_literal(
							expr_node, ctx->src, NULL);
					} else if (strcmp(key, "repo") == 0 && !ctx->gh_repo) {
						ctx->gh_repo = extract_string_literal(
							expr_node, ctx->src, NULL);
					} else if ((strcmp(key, "rev") == 0 ||
						    strcmp(key, "tag") == 0) && !ctx->gh_rev) {
						ctx->gh_rev = extract_string_literal(
							expr_node, ctx->src, NULL);
					} else if (strcmp(key, "url") == 0 && !ctx->fetch_url) {
						ctx->fetch_url = extract_string_literal(
							expr_node, ctx->src, NULL);
					} else if ((strcmp(key, "hash") == 0 ||
						    strcmp(key, "sha256") == 0) && !ctx->nix_hash) {
						ctx->nix_hash = extract_string_literal(
							expr_node, ctx->src, NULL);
					}
				} else if (ctx->in_meta) {
					if (strcmp(key, "description") == 0 &&
					    !ctx->recipe->package.description) {
						ctx->recipe->package.description =
							extract_string_literal(expr_node, ctx->src, NULL);
					} else if (strcmp(key, "homepage") == 0 &&
						   !ctx->recipe->package.homepage) {
						ctx->recipe->package.homepage =
							extract_string_literal(expr_node, ctx->src, NULL);
					}
				} else {
					if (strcmp(key, "pname") == 0 &&
					    !ctx->recipe->package.name) {
						ctx->recipe->package.name =
							extract_string_literal(expr_node, ctx->src, NULL);
					} else if (strcmp(key, "version") == 0 &&
						   !ctx->recipe->package.upstream_version) {
						ctx->recipe->package.upstream_version =
							extract_string_literal(expr_node, ctx->src, NULL);
					} else if (strcmp(key, "nativeBuildInputs") == 0) {
						extract_deps_expr(expr_node, ctx,
								  &ctx->recipe->u.cli.deps.build);
					} else if (strcmp(key, "buildInputs") == 0) {
						extract_deps_expr(expr_node, ctx,
								  &ctx->recipe->u.cli.deps.dynamic);
					} else if (strcmp(key, "cargoHash") == 0 ||
						   strcmp(key, "cargoSha256") == 0) {
						append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
							    "# TODO(rime-import): Nix cargoHash/cargoSha256 NAR hash ignored; Cargo.lock will be used during build");
					} else if (strcmp(key, "patches") == 0) {
						append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
							    "# TODO(rime-import): Nix patches detected; apply manually in [build].pre_build");
					} else if (strcmp(key, "postInstall") == 0 ||
						   strcmp(key, "postFixup") == 0 ||
						   strcmp(key, "preBuild") == 0) {
						append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
							    "# TODO(rime-import): Nix custom build/install hook detected; port to [build] shell phases");
					}
				}
				free(key);
			}

			n = ts_node_named_child_count(node);
			for (i = 0; i < n; i++)
				walk_ast(ts_node_named_child(node, i), ctx);

			ctx->in_src = prev_src;
			ctx->in_meta = prev_meta;
			ctx->in_ignored = prev_ignored;
			return;
		}
	} else if (!ctx->in_ignored &&
		   (strcmp(type, "variable_expression") == 0 ||
		    strcmp(type, "select_expression") == 0)) {
		char *txt = node_text(node, ctx->src);

		if (txt) {
			if (strstr(txt, "buildRustPackage"))
				ctx->has_cargo_builder = true;
			if (strstr(txt, "wrapProgram") || strstr(txt, "makeWrapper"))
				append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
					    "# TODO(rime-import): wrapProgram/makeWrapper detected; review runtime env requirements");
			free(txt);
		}
	}

	n = ts_node_named_child_count(node);
	for (i = 0; i < n; i++)
		walk_ast(ts_node_named_child(node, i), ctx);
}

int rime_import_nix(const char *path,
		    char **out_toml, size_t *out_len,
		    char *err, size_t err_cap)
{
	int ret = 0;
	char *nix_src = NULL;
	size_t nix_len = 0;
	TSParser *parser = NULL;
	TSTree *tree = NULL;
	TSNode root;
	struct rime_recipe recipe;
	struct nix_extract_ctx ctx;
	char *toml_buf = NULL;
	size_t toml_len = 0;
	char url_buf[512];
	char bin_buf[256];

	if (!path || !*path || !out_toml) {
		ret = -EINVAL;
		goto out;
	}
	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	ret = rime_fs_read_file(path, &nix_src, &nix_len);
	if (ret != 0) {
		set_err(err, err_cap, "failed to read %s: %s",
			path, strerror(-ret));
		goto out;
	}

	parser = ts_parser_new();
	if (!parser) {
		ret = -ENOMEM;
		goto out_src;
	}
	if (!ts_parser_set_language(parser, tree_sitter_nix())) {
		set_err(err, err_cap, "failed to initialize tree-sitter-nix");
		ret = -EIO;
		goto out_parser;
	}

	tree = ts_parser_parse_string(parser, NULL, nix_src, (uint32_t)nix_len);
	if (!tree) {
		set_err(err, err_cap, "failed to parse Nix AST");
		ret = -EINVAL;
		goto out_parser;
	}

	root = ts_tree_root_node(tree);
	if (ts_node_has_error(root)) {
		set_err(err, err_cap, "failed to parse Nix AST: syntax error");
		ret = -EINVAL;
		ts_tree_delete(tree);
		goto out_parser;
	}

	rime_recipe_init(&recipe, RIME_RECIPE_CLI);
	memset(&ctx, 0, sizeof(ctx));
	ctx.src = nix_src;
	ctx.recipe = &recipe;

	walk_ast(root, &ctx);

	if (!recipe.package.name) {
		recipe.package.name = strdup("unnamed-nix-pkg");
		append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			    "# TODO(rime-import): could not extract pname; set [package].name");
	}
	if (!recipe.package.upstream_version) {
		recipe.package.upstream_version = strdup("0.0.0");
		append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			    "# TODO(rime-import): could not extract version; set [package].upstream_version");
	}

	if (ctx.fetch_url) {
		char *interp = interpolate_nix_vars(
			ctx.fetch_url,
			recipe.package.name,
			recipe.package.upstream_version);

		if (interp) {
			free(ctx.fetch_url);
			ctx.fetch_url = interp;
		}
		if (strstr(ctx.fetch_url, "${") != NULL) {
			append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				    "# TODO(rime-import): unresolved Nix string interpolation in [source].url; review manually");
		}
		if (strncmp(ctx.fetch_url, "mirror://", 9) == 0) {
			char todo_line[640];

			snprintf(todo_line, sizeof(todo_line),
				 "# TODO(rime-import): Nix mirror:// URL '%s' cannot be fetched directly; replace with https:// URL",
				 ctx.fetch_url);
			append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				    todo_line);
			recipe.source.url = strdup("https://example.invalid/source.tar.gz");
		} else {
			recipe.source.url = strdup(ctx.fetch_url);
		}
	} else if (ctx.gh_owner && ctx.gh_repo) {
		const char *rev;

		if (ctx.gh_rev) {
			char *interp = interpolate_nix_vars(
				ctx.gh_rev,
				recipe.package.name,
				recipe.package.upstream_version);

			if (interp) {
				free(ctx.gh_rev);
				ctx.gh_rev = interp;
			}
			if (strstr(ctx.gh_rev, "${") != NULL) {
				append_todo(&ctx.todos, &ctx.todo_len,
					    &ctx.todo_cap,
					    "# TODO(rime-import): unresolved Nix string interpolation in GitHub rev/tag; review manually");
			}
		}
		rev = ctx.gh_rev ? ctx.gh_rev : recipe.package.upstream_version;
		snprintf(url_buf, sizeof(url_buf),
			 "https://github.com/%s/%s/archive/%s.tar.gz",
			 ctx.gh_owner, ctx.gh_repo, rev);
		recipe.source.url = strdup(url_buf);
	} else {
		recipe.source.url = strdup("https://example.invalid/source.tar.gz");
		append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			    "# TODO(rime-import): could not extract [source].url");
	}

	if (ctx.nix_hash && is_valid_sha256_hex(ctx.nix_hash)) {
		recipe.source.sha256 = strdup(ctx.nix_hash);
	} else {
		recipe.source.sha256 = strdup(PLACEHOLDER_SHA256);
		append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			    "# TODO(rime-import): convert Nix SRI/base32 hash to tarball sha256 hex");
	}

	recipe.source.importer = strdup("nixpkgs");
	recipe.source.origin_ref = strdup(path);

	if (ctx.has_cargo_builder)
		recipe.u.cli.build.preset = RIME_BUILD_CARGO;
	else if (ctx.has_cmake_dep)
		recipe.u.cli.build.preset = RIME_BUILD_CMAKE;
	else if (ctx.has_meson_dep)
		recipe.u.cli.build.preset = RIME_BUILD_MESON;
	else
		recipe.u.cli.build.preset = RIME_BUILD_MAKE;

	snprintf(bin_buf, sizeof(bin_buf), "bin/%s", recipe.package.name);
	rime_str_list_push(&recipe.u.cli.outputs.bins, bin_buf);

	if (ctx.is_flake)
		append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			    "# TODO(rime-import): flake.nix detected; verify package outputs and inputs");

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_ctx;

	if (ctx.todo_len > 0) {
		char *combined = malloc(toml_len + ctx.todo_len + 2);

		if (!combined) {
			ret = -ENOMEM;
			goto out_toml;
		}
		memcpy(combined, toml_buf, toml_len);
		combined[toml_len] = '\n';
		memcpy(combined + toml_len + 1, ctx.todos, ctx.todo_len);
		combined[toml_len + 1 + ctx.todo_len] = '\0';
		free(toml_buf);
		toml_buf = combined;
		toml_len += 1 + ctx.todo_len;
	}

	*out_toml = toml_buf;
	if (out_len)
		*out_len = toml_len;
	toml_buf = NULL;

out_toml:
	free(toml_buf);
out_ctx:
	free(ctx.gh_owner);
	free(ctx.gh_repo);
	free(ctx.gh_rev);
	free(ctx.fetch_url);
	free(ctx.nix_hash);
	free(ctx.todos);
	rime_recipe_free(&recipe);
	ts_tree_delete(tree);
out_parser:
	ts_parser_delete(parser);
out_src:
	free(nix_src);
out:
	return ret;
}
