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
	bool valid = true;
	size_t i;

	if (!s || strlen(s) != 64) {
		valid = false;
		goto out;
	}
	for (i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			valid = false;
			goto out;
		}
	}
out:
	return valid;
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

static int append_todo_fmt(char **buf, size_t *len, size_t *cap,
			   const char *fmt, ...)
{
	int ret = 0;
	char line[640];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);

	if (n < 0 || (size_t)n >= sizeof(line)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = append_todo(buf, len, cap, line);
out:
	return ret;
}

static char *node_text(TSNode node, const char *src)
{
	uint32_t start = ts_node_start_byte(node);
	uint32_t end = ts_node_end_byte(node);
	char *out = NULL;

	if (end < start) {
		out = strdup("");
		goto out;
	}
	out = malloc((size_t)(end - start) + 1);
	if (!out)
		goto out;
	memcpy(out, src + start, end - start);
	out[end - start] = '\0';
out:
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
		goto out;
	cur = strdup(raw);
	if (!cur)
		goto out;

	vals[0] = version ? version : "";
	vals[1] = version ? version : "";
	vals[2] = pname ? pname : "";
	vals[3] = pname ? pname : "";

	for (pass = 0; pass < 4; pass++) {
		const char *pat = pats[pass];
		const char *val = vals[pass];
		size_t pat_len = strlen(pat);
		size_t val_len = strlen(val);
		char *hit;

		if (val[0] == '\0')
			continue;

		while ((hit = strstr(cur, pat)) != NULL) {
			size_t prefix_len = (size_t)(hit - cur);
			size_t suffix_len = strlen(hit + pat_len);
			char *nb = malloc(prefix_len + val_len +
					  suffix_len + 1);

			if (!nb) {
				free(cur);
				cur = NULL;
				goto out;
			}
			memcpy(nb, cur, prefix_len);
			memcpy(nb + prefix_len, val, val_len);
			memcpy(nb + prefix_len + val_len,
			       hit + pat_len, suffix_len + 1);
			free(cur);
			cur = nb;
		}
	}
out:
	return cur;
}

static char *extract_string_literal(TSNode node, const char *src)
{
	const char *type = ts_node_type(node);
	char *raw = NULL;
	char *out = NULL;
	size_t len;

	if (strcmp(type, "string_expression") != 0 &&
	    strcmp(type, "indented_string_expression") != 0)
		goto out;

	raw = node_text(node, src);
	if (!raw)
		goto out;

	len = strlen(raw);
	if (strcmp(type, "string_expression") == 0 && len >= 2 &&
	    raw[0] == '"' && raw[len - 1] == '"') {
		out = malloc(len - 1);
		if (out) {
			memcpy(out, raw + 1, len - 2);
			out[len - 2] = '\0';
		}
	} else if (strcmp(type, "indented_string_expression") == 0 &&
		   len >= 4 && raw[0] == '\'' && raw[1] == '\'' &&
		   raw[len - 2] == '\'' && raw[len - 1] == '\'') {
		out = malloc(len - 3);
		if (out) {
			memcpy(out, raw + 2, len - 4);
			out[len - 4] = '\0';
		}
	}

	free(raw);
out:
	return out;
}

struct nix_extract_ctx {
	struct rime_recipe *recipe;
	const char *src;
	char *fetcher_name;
	char *gh_owner;
	char *gh_repo;
	char *gh_rev;
	char *fetch_url;
	char *nix_hash;
	bool has_cargo_builder;
	bool has_cmake_dep;
	bool has_meson_dep;
	bool is_flake;
	char *source_todos;
	size_t source_todo_len;
	size_t source_todo_cap;
	char *todos;
	size_t todo_len;
	size_t todo_cap;
};

static int add_dep_ident(struct nix_extract_ctx *ctx, const char *name,
			 bool is_build)
{
	int ret = 0;

	if (!name || name[0] == '\0')
		goto out;
	if (strcmp(name, "cmake") == 0)
		ctx->has_cmake_dep = true;
	if (strcmp(name, "meson") == 0)
		ctx->has_meson_dep = true;

	if (is_build)
		ret = rime_str_list_push(&ctx->recipe->u.cli.deps.build, name);
	else
		ret = rime_str_list_push(&ctx->recipe->u.cli.deps.dynamic,
					 name);
out:
	return ret;
}

static int extract_deps_expr(struct nix_extract_ctx *ctx, TSNode node,
			     bool is_build)
{
	int ret = 0;
	const char *type = ts_node_type(node);
	uint32_t i;
	uint32_t n = ts_node_named_child_count(node);

	if (strcmp(type, "list_expression") == 0) {
		for (i = 0; i < n; i++) {
			TSNode child = ts_node_named_child(node, i);
			const char *ctype = ts_node_type(child);

			if (strcmp(ctype, "variable_expression") == 0 ||
			    strcmp(ctype, "select_expression") == 0) {
				char *txt = node_text(child, ctx->src);
				const char *last_dot;

				if (!txt) {
					ret = -ENOMEM;
					goto out;
				}
				last_dot = strrchr(txt, '.');
				ret = add_dep_ident(ctx,
						    last_dot ? last_dot + 1 : txt,
						    is_build);
				free(txt);
				if (ret != 0)
					goto out;
			} else if (strcmp(ctype, "parenthesized_expression") == 0 ||
				   strcmp(ctype, "apply_expression") == 0 ||
				   strcmp(ctype, "if_expression") == 0) {
				ret = extract_deps_expr(ctx, child, is_build);
				if (ret != 0)
					goto out;
			}
		}
	} else if (strcmp(type, "binary_expression") == 0) {
		for (i = 0; i < n; i++) {
			ret = extract_deps_expr(ctx,
						ts_node_named_child(node, i),
						is_build);
			if (ret != 0)
				goto out;
		}
	} else if (strcmp(type, "with_expression") == 0) {
		TSNode body = ts_node_child_by_field_name(node, "body", 4);

		if (!ts_node_is_null(body))
			ret = extract_deps_expr(ctx, body, is_build);
	} else if (strcmp(type, "parenthesized_expression") == 0 && n > 0) {
		ret = extract_deps_expr(ctx, ts_node_named_child(node, 0),
					is_build);
	} else if (strcmp(type, "apply_expression") == 0 ||
		   strcmp(type, "if_expression") == 0) {
		ret = append_todo(&ctx->todos, &ctx->todo_len, &ctx->todo_cap,
				  "# TODO(rime-import): conditional or dynamic dependency expression in Nix list; review [deps]");
		if (ret != 0)
			goto out;
		for (i = 0; i < n; i++) {
			TSNode child = ts_node_named_child(node, i);

			if (strcmp(ts_node_type(child), "list_expression") == 0) {
				ret = extract_deps_expr(ctx, child, is_build);
				if (ret != 0)
					goto out;
			}
		}
	}
out:
	return ret;
}

static TSNode unwrap_expr(TSNode node)
{
	while (!ts_node_is_null(node)) {
		const char *type = ts_node_type(node);

		if (strcmp(type, "function_expression") == 0) {
			TSNode body = ts_node_child_by_field_name(node, "body", 4);

			if (ts_node_is_null(body))
				break;
			node = body;
		} else if (strcmp(type, "let_expression") == 0) {
			TSNode body = ts_node_child_by_field_name(node, "body", 4);

			if (ts_node_is_null(body))
				break;
			node = body;
		} else if (strcmp(type, "with_expression") == 0) {
			TSNode body = ts_node_child_by_field_name(node, "body", 4);

			if (ts_node_is_null(body))
				break;
			node = body;
		} else if (strcmp(type, "parenthesized_expression") == 0 &&
			   ts_node_named_child_count(node) > 0) {
			node = ts_node_named_child(node, 0);
		} else {
			break;
		}
	}
	return node;
}

static char *extract_fn_tail_name(TSNode fn_node, const char *src)
{
	char *full = node_text(fn_node, src);
	char *out = NULL;
	const char *dot;

	if (!full)
		goto out;
	dot = strrchr(full, '.');
	out = strdup(dot ? dot + 1 : full);
	free(full);
out:
	return out;
}

static bool is_derivation_fn_name(const char *name)
{
	bool match = false;

	if (!name)
		goto out;
	if (strcmp(name, "mkDerivation") == 0 ||
	    strcmp(name, "buildRustPackage") == 0 ||
	    strcmp(name, "buildGoModule") == 0 ||
	    strcmp(name, "buildPythonPackage") == 0 ||
	    strcmp(name, "buildPythonApplication") == 0)
		match = true;
out:
	return match;
}

static void count_derivations(TSNode node, const char *src, int *count)
{
	uint32_t i;
	uint32_t n = ts_node_named_child_count(node);

	if (strcmp(ts_node_type(node), "apply_expression") == 0) {
		TSNode fn = ts_node_child_by_field_name(node, "function", 8);

		if (!ts_node_is_null(fn)) {
			char *name = extract_fn_tail_name(fn, src);

			if (is_derivation_fn_name(name))
				(*count)++;
			free(name);
		}
	}

	for (i = 0; i < n; i++)
		count_derivations(ts_node_named_child(node, i), src, count);
}

static TSNode find_attr_binding_value(TSNode attrset_node, const char *src,
				      const char *target_attr)
{
	TSNode result = {0};
	uint32_t i;
	uint32_t n = ts_node_named_child_count(attrset_node);

	for (i = 0; i < n; i++) {
		TSNode child = ts_node_named_child(attrset_node, i);

		if (strcmp(ts_node_type(child), "binding_set") == 0) {
			uint32_t j;
			uint32_t bn = ts_node_named_child_count(child);

			for (j = 0; j < bn; j++) {
				TSNode b = ts_node_named_child(child, j);

				if (strcmp(ts_node_type(b), "binding") == 0) {
					TSNode ap = ts_node_child_by_field_name(
						b, "attrpath", 8);
					char *aname = node_text(ap, src);

					if (aname &&
					    strcmp(aname, target_attr) == 0) {
						result = ts_node_child_by_field_name(
							b, "expression", 10);
						free(aname);
						goto out;
					}
					free(aname);
				}
			}
		}
	}
out:
	return result;
}

static TSNode find_first_pkg_in_attrset(TSNode attrset_node, const char *src,
					char **pkg_name_out, int *pkg_count)
{
	TSNode result = {0};
	uint32_t i;
	uint32_t n = ts_node_named_child_count(attrset_node);

	for (i = 0; i < n; i++) {
		TSNode child = ts_node_named_child(attrset_node, i);

		if (strcmp(ts_node_type(child), "binding_set") == 0) {
			uint32_t j;
			uint32_t bn = ts_node_named_child_count(child);

			for (j = 0; j < bn; j++) {
				TSNode b = ts_node_named_child(child, j);

				if (strcmp(ts_node_type(b), "binding") == 0) {
					TSNode ap = ts_node_child_by_field_name(
						b, "attrpath", 8);
					TSNode ex = ts_node_child_by_field_name(
						b, "expression", 10);

					(*pkg_count)++;
					if (ts_node_is_null(result)) {
						result = ex;
						if (pkg_name_out)
							*pkg_name_out = node_text(ap, src);
					}
				}
			}
		}
	}
	return result;
}

static int parse_src_apply(struct nix_extract_ctx *ctx, TSNode src_expr)
{
	int ret = 0;
	TSNode inner = unwrap_expr(src_expr);
	TSNode fn;
	TSNode arg;
	uint32_t i;
	uint32_t n;

	if (strcmp(ts_node_type(inner), "apply_expression") != 0) {
		ret = append_todo(&ctx->source_todos, &ctx->source_todo_len,
				  &ctx->source_todo_cap,
				  "# TODO(rime-import): Nix src is not a fetcher call; replace [source] manually");
		goto out;
	}

	fn = ts_node_child_by_field_name(inner, "function", 8);
	arg = ts_node_child_by_field_name(inner, "argument", 8);
	ctx->fetcher_name = extract_fn_tail_name(fn, ctx->src);
	if (!ctx->fetcher_name) {
		ret = -ENOMEM;
		goto out;
	}

	if (strcmp(ctx->fetcher_name, "fetchurl") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchzip") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchFromGitHub") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchFromGitLab") != 0) {
		ret = append_todo_fmt(&ctx->source_todos, &ctx->source_todo_len,
				      &ctx->source_todo_cap,
				      "# TODO(rime-import): unsupported Nix fetcher '%s'; replace [source] with a tarball URL and sha256",
				      ctx->fetcher_name);
		goto out;
	}

	arg = unwrap_expr(arg);
	if (strcmp(ts_node_type(arg), "attrset_expression") != 0 &&
	    strcmp(ts_node_type(arg), "rec_attrset_expression") != 0)
		goto out;

	n = ts_node_named_child_count(arg);
	for (i = 0; i < n; i++) {
		TSNode child = ts_node_named_child(arg, i);

		if (strcmp(ts_node_type(child), "binding_set") != 0)
			continue;

		uint32_t j;
		uint32_t bn = ts_node_named_child_count(child);

		for (j = 0; j < bn; j++) {
			TSNode b = ts_node_named_child(child, j);
			TSNode ap;
			TSNode ex;
			char *aname;
			char *sval;

			if (strcmp(ts_node_type(b), "binding") != 0)
				continue;

			ap = ts_node_child_by_field_name(b, "attrpath", 8);
			ex = ts_node_child_by_field_name(b, "expression", 10);
			aname = node_text(ap, ctx->src);
			if (!aname) {
				ret = -ENOMEM;
				goto out;
			}
			sval = extract_string_literal(ex, ctx->src);

			if (strcmp(aname, "owner") == 0 && sval && !ctx->gh_owner)
				ctx->gh_owner = sval;
			else if (strcmp(aname, "repo") == 0 && sval && !ctx->gh_repo)
				ctx->gh_repo = sval;
			else if ((strcmp(aname, "rev") == 0 ||
				  strcmp(aname, "tag") == 0) &&
				 sval && !ctx->gh_rev)
				ctx->gh_rev = sval;
			else if (strcmp(aname, "url") == 0 && sval && !ctx->fetch_url)
				ctx->fetch_url = sval;
			else if ((strcmp(aname, "sha256") == 0 ||
				  strcmp(aname, "hash") == 0) &&
				 sval && !ctx->nix_hash)
				ctx->nix_hash = sval;
			else
				free(sval);

			free(aname);
		}
	}
out:
	return ret;
}

static bool is_phase_or_hook_attr(const char *name)
{
	size_t len;
	bool match = false;

	if (!name)
		goto out;
	len = strlen(name);
	if (len >= 5 && strcmp(name + len - 5, "Phase") == 0) {
		match = true;
		goto out;
	}
	if (strncmp(name, "pre", 3) == 0 || strncmp(name, "post", 4) == 0) {
		if (strcmp(name, "pre") != 0 && strcmp(name, "post") != 0)
			match = true;
	}
out:
	return match;
}

static bool is_flags_attr(const char *name)
{
	size_t len;
	bool match = false;

	if (!name)
		goto out;
	len = strlen(name);
	if (len >= 5 && strcmp(name + len - 5, "Flags") == 0)
		match = true;
out:
	return match;
}

static int extract_meta_attrset(struct nix_extract_ctx *ctx, TSNode meta_node)
{
	int ret = 0;
	TSNode inner = unwrap_expr(meta_node);
	uint32_t i;
	uint32_t n;

	if (strcmp(ts_node_type(inner), "attrset_expression") != 0 &&
	    strcmp(ts_node_type(inner), "rec_attrset_expression") != 0)
		goto out;

	n = ts_node_named_child_count(inner);
	for (i = 0; i < n; i++) {
		TSNode child = ts_node_named_child(inner, i);
		uint32_t j;
		uint32_t bn;

		if (strcmp(ts_node_type(child), "binding_set") != 0)
			continue;

		bn = ts_node_named_child_count(child);
		for (j = 0; j < bn; j++) {
			TSNode b = ts_node_named_child(child, j);
			TSNode ap;
			TSNode ex;
			char *aname;
			char *sval;

			if (strcmp(ts_node_type(b), "binding") != 0)
				continue;

			ap = ts_node_child_by_field_name(b, "attrpath", 8);
			ex = ts_node_child_by_field_name(b, "expression", 10);
			aname = node_text(ap, ctx->src);
			if (!aname) {
				ret = -ENOMEM;
				goto out;
			}
			sval = extract_string_literal(ex, ctx->src);
			if (strcmp(aname, "description") == 0 && sval &&
			    !ctx->recipe->package.description)
				ctx->recipe->package.description = sval;
			else if (strcmp(aname, "homepage") == 0 && sval &&
				 !ctx->recipe->package.homepage)
				ctx->recipe->package.homepage = sval;
			else
				free(sval);
			free(aname);
		}
	}
out:
	return ret;
}

static int extract_derivation_attrset(struct nix_extract_ctx *ctx,
				      TSNode attrset_node)
{
	int ret = 0;
	TSNode inner = unwrap_expr(attrset_node);
	uint32_t i;
	uint32_t n;

	if (strcmp(ts_node_type(inner), "attrset_expression") != 0 &&
	    strcmp(ts_node_type(inner), "rec_attrset_expression") != 0)
		goto out;

	n = ts_node_named_child_count(inner);
	for (i = 0; i < n; i++) {
		TSNode child = ts_node_named_child(inner, i);
		uint32_t j;
		uint32_t bn;

		if (strcmp(ts_node_type(child), "binding_set") != 0)
			continue;

		bn = ts_node_named_child_count(child);
		for (j = 0; j < bn; j++) {
			TSNode b = ts_node_named_child(child, j);
			TSNode ap;
			TSNode ex;
			char *aname;
			char *sval;

			if (strcmp(ts_node_type(b), "binding") != 0)
				continue;

			ap = ts_node_child_by_field_name(b, "attrpath", 8);
			ex = ts_node_child_by_field_name(b, "expression", 10);
			aname = node_text(ap, ctx->src);
			if (!aname) {
				ret = -ENOMEM;
				goto out;
			}

			if (strcmp(aname, "pname") == 0) {
				sval = extract_string_literal(ex, ctx->src);
				if (sval && !ctx->recipe->package.name)
					ctx->recipe->package.name = sval;
				else
					free(sval);
			} else if (strcmp(aname, "version") == 0) {
				sval = extract_string_literal(ex, ctx->src);
				if (sval && !ctx->recipe->package.upstream_version)
					ctx->recipe->package.upstream_version = sval;
				else
					free(sval);
			} else if (strcmp(aname, "src") == 0) {
				ret = parse_src_apply(ctx, ex);
			} else if (strcmp(aname, "meta") == 0) {
				ret = extract_meta_attrset(ctx, ex);
			} else if (strcmp(aname, "nativeBuildInputs") == 0) {
				ret = extract_deps_expr(ctx, ex, true);
			} else if (strcmp(aname, "buildInputs") == 0) {
				ret = extract_deps_expr(ctx, ex, false);
			} else if (strcmp(aname, "cargoHash") == 0) {
				ret = append_todo(&ctx->todos, &ctx->todo_len,
						  &ctx->todo_cap,
						  "# TODO(rime-import): Nix cargoHash (NAR) requires manual verification or cargo vendor");
			} else if (strcmp(aname, "patches") == 0) {
				ret = append_todo(&ctx->todos, &ctx->todo_len,
						  &ctx->todo_cap,
						  "# TODO(rime-import): Nix patches list requires manual porting");
			} else if (is_phase_or_hook_attr(aname)) {
				ret = append_todo_fmt(&ctx->todos, &ctx->todo_len,
						      &ctx->todo_cap,
						      "# TODO(rime-import): Nix custom phase/hook '%s' requires manual review",
						      aname);
			} else if (is_flags_attr(aname)) {
				ret = append_todo_fmt(&ctx->todos, &ctx->todo_len,
						      &ctx->todo_cap,
						      "# TODO(rime-import): Nix build flags '%s' require manual review",
						      aname);
			}

			free(aname);
			if (ret != 0)
				goto out;
		}
	}
out:
	return ret;
}

static int resolve_source_url(struct nix_extract_ctx *ctx)
{
	int ret = 0;
	char url_buf[1024];

	if (ctx->source_todo_len > 0) {
		ctx->recipe->source.url =
			strdup("https://example.invalid/unsupported-source.tar.gz");
		ctx->recipe->source.sha256 = strdup(PLACEHOLDER_SHA256);
		if (!ctx->recipe->source.url || !ctx->recipe->source.sha256)
			ret = -ENOMEM;
		goto out;
	}

	if (ctx->fetch_url) {
		char *interp = interpolate_nix_vars(
			ctx->fetch_url,
			ctx->recipe->package.name,
			ctx->recipe->package.upstream_version);

		if (!interp) {
			ret = -ENOMEM;
			goto out;
		}
		free(ctx->fetch_url);
		ctx->fetch_url = interp;

		if (strstr(ctx->fetch_url, "${") != NULL) {
			ret = append_todo_fmt(&ctx->source_todos,
					      &ctx->source_todo_len,
					      &ctx->source_todo_cap,
					      "# TODO(rime-import): unresolved Nix string interpolation in [source].url ('%s'); replace with concrete URL",
					      ctx->fetch_url);
			if (ret != 0)
				goto out;
			ctx->recipe->source.url =
				strdup("https://example.invalid/unresolved-interpolation.tar.gz");
		} else if (strncmp(ctx->fetch_url, "mirror://", 9) == 0) {
			ret = append_todo_fmt(&ctx->source_todos,
					      &ctx->source_todo_len,
					      &ctx->source_todo_cap,
					      "# TODO(rime-import): Nix mirror:// URL '%s' cannot be fetched directly; replace with https:// URL",
					      ctx->fetch_url);
			if (ret != 0)
				goto out;
			ctx->recipe->source.url =
				strdup("https://example.invalid/mirror-source.tar.gz");
		} else {
			ctx->recipe->source.url = strdup(ctx->fetch_url);
		}
	} else if (ctx->gh_owner && ctx->gh_repo) {
		char *owner_i = interpolate_nix_vars(
			ctx->gh_owner, ctx->recipe->package.name,
			ctx->recipe->package.upstream_version);
		char *repo_i = interpolate_nix_vars(
			ctx->gh_repo, ctx->recipe->package.name,
			ctx->recipe->package.upstream_version);
		char *rev_i = NULL;
		const char *rev;
		int n;

		if (!owner_i || !repo_i) {
			free(owner_i);
			free(repo_i);
			ret = -ENOMEM;
			goto out;
		}
		free(ctx->gh_owner);
		free(ctx->gh_repo);
		ctx->gh_owner = owner_i;
		ctx->gh_repo = repo_i;

		if (ctx->gh_rev) {
			rev_i = interpolate_nix_vars(
				ctx->gh_rev, ctx->recipe->package.name,
				ctx->recipe->package.upstream_version);
			if (!rev_i) {
				ret = -ENOMEM;
				goto out;
			}
			free(ctx->gh_rev);
			ctx->gh_rev = rev_i;
		}
		rev = ctx->gh_rev ? ctx->gh_rev
				  : ctx->recipe->package.upstream_version;

		if (strstr(ctx->gh_owner, "${") || strstr(ctx->gh_repo, "${") ||
		    strstr(rev, "${")) {
			ret = append_todo(&ctx->source_todos,
					  &ctx->source_todo_len,
					  &ctx->source_todo_cap,
					  "# TODO(rime-import): unresolved Nix string interpolation in GitHub source; replace [source].url");
			if (ret != 0)
				goto out;
			ctx->recipe->source.url =
				strdup("https://example.invalid/unresolved-interpolation.tar.gz");
		} else {
			if (ctx->fetcher_name &&
			    strcmp(ctx->fetcher_name, "fetchFromGitLab") == 0) {
				n = snprintf(url_buf, sizeof(url_buf),
					     "https://gitlab.com/%s/%s/-/archive/%s/%s-%s.tar.gz",
					     ctx->gh_owner, ctx->gh_repo,
					     rev, ctx->gh_repo, rev);
			} else {
				n = snprintf(url_buf, sizeof(url_buf),
					     "https://github.com/%s/%s/archive/%s.tar.gz",
					     ctx->gh_owner, ctx->gh_repo, rev);
			}
			if (n < 0 || (size_t)n >= sizeof(url_buf)) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			ctx->recipe->source.url = strdup(url_buf);
		}
	} else {
		ctx->recipe->source.url =
			strdup("https://example.invalid/missing-source.tar.gz");
		ret = append_todo(&ctx->source_todos, &ctx->source_todo_len,
				  &ctx->source_todo_cap,
				  "# TODO(rime-import): could not extract [source].url");
		if (ret != 0)
			goto out;
	}

	if (!ctx->recipe->source.url) {
		ret = -ENOMEM;
		goto out;
	}

	if (ctx->nix_hash && is_valid_sha256_hex(ctx->nix_hash)) {
		ctx->recipe->source.sha256 = strdup(ctx->nix_hash);
	} else {
		ctx->recipe->source.sha256 = strdup(PLACEHOLDER_SHA256);
		ret = append_todo(&ctx->source_todos, &ctx->source_todo_len,
				  &ctx->source_todo_cap,
				  "# TODO(rime-import): convert Nix SRI/base32 hash to tarball sha256 hex");
		if (ret != 0)
			goto out;
	}

	if (!ctx->recipe->source.sha256)
		ret = -ENOMEM;
out:
	return ret;
}

static int insert_source_todos(char **toml_buf, size_t *toml_len,
			       const char *source_todos, size_t source_todo_len)
{
	int ret = 0;
	char *marker;
	char *after_line;
	size_t prefix_len;
	size_t suffix_len;
	char *combined;

	if (!source_todos || source_todo_len == 0)
		goto out;

	marker = strstr(*toml_buf, "[source]\n");
	if (!marker)
		goto out;

	after_line = marker + strlen("[source]\n");
	prefix_len = (size_t)(after_line - *toml_buf);
	suffix_len = *toml_len - prefix_len;

	combined = malloc(*toml_len + source_todo_len + 1);
	if (!combined) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(combined, *toml_buf, prefix_len);
	memcpy(combined + prefix_len, source_todos, source_todo_len);
	memcpy(combined + prefix_len + source_todo_len, after_line,
	       suffix_len + 1);
	free(*toml_buf);
	*toml_buf = combined;
	*toml_len += source_todo_len;
out:
	return ret;
}

int rime_import_nix(const char *path, char **out_toml, size_t *out_len,
		    char *err, size_t err_cap)
{
	int ret = 0;
	char *nix_src = NULL;
	size_t nix_len = 0;
	TSParser *parser = NULL;
	TSTree *tree = NULL;
	TSNode root;
	TSNode expr;
	TSNode drv_node = {0};
	struct rime_recipe recipe;
	struct nix_extract_ctx ctx;
	char bin_buf[256];
	char *toml_buf = NULL;
	size_t toml_len = 0;
	int drv_count = 0;
	int n;

	if (!path || !out_toml) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	*out_toml = NULL;
	if (out_len)
		*out_len = 0;

	ret = rime_fs_read_file(path, &nix_src, &nix_len);
	if (ret != 0) {
		set_err(err, err_cap, "cannot read %s", path);
		goto out;
	}

	parser = ts_parser_new();
	if (!parser) {
		ret = -ENOMEM;
		goto out_src;
	}
	ts_parser_set_language(parser, tree_sitter_nix());

	tree = ts_parser_parse_string(parser, NULL, nix_src, (uint32_t)nix_len);
	if (!tree) {
		set_err(err, err_cap, "tree-sitter failed to parse %s", path);
		ret = -EINVAL;
		goto out_parser;
	}

	root = ts_tree_root_node(tree);
	if (ts_node_has_error(root)) {
		set_err(err, err_cap, "syntax error in Nix file: %s", path);
		ret = -EINVAL;
		goto out_tree;
	}

	rime_recipe_init(&recipe, RIME_RECIPE_CLI);
	recipe.package.revision = 1;

	memset(&ctx, 0, sizeof(ctx));
	ctx.recipe = &recipe;
	ctx.src = nix_src;

	count_derivations(root, nix_src, &drv_count);

	expr = unwrap_expr(ts_node_named_child_count(root) > 0 ?
			   ts_node_named_child(root, 0) : root);

	if (strcmp(ts_node_type(expr), "attrset_expression") == 0 ||
	    strcmp(ts_node_type(expr), "rec_attrset_expression") == 0) {
		TSNode outputs_val = find_attr_binding_value(expr, nix_src,
							     "outputs");
		TSNode inputs_val = find_attr_binding_value(expr, nix_src,
							    "inputs");

		if (!ts_node_is_null(outputs_val) ||
		    !ts_node_is_null(inputs_val)) {
			ctx.is_flake = true;
			if (!ts_node_is_null(outputs_val)) {
				TSNode out_body = unwrap_expr(outputs_val);
				TSNode pkgs = find_attr_binding_value(
					out_body, nix_src, "packages");

				if (!ts_node_is_null(pkgs)) {
					char *sys_name = NULL;
					int sys_cnt = 0;
					TSNode sys_node = find_first_pkg_in_attrset(
						unwrap_expr(pkgs), nix_src,
						&sys_name, &sys_cnt);

					free(sys_name);
					if (!ts_node_is_null(sys_node)) {
						char *pkg_name = NULL;
						int pkg_cnt = 0;
						TSNode p = find_first_pkg_in_attrset(
							unwrap_expr(sys_node),
							nix_src, &pkg_name,
							&pkg_cnt);

						if (!ts_node_is_null(p))
							drv_node = unwrap_expr(p);
						if (pkg_cnt > 1 && pkg_name) {
							ret = append_todo_fmt(
								&ctx.todos,
								&ctx.todo_len,
								&ctx.todo_cap,
								"# TODO(rime-import): flake defines multiple packages; imported '%s'",
								pkg_name);
						}
						free(pkg_name);
						if (ret != 0)
							goto out_ctx;
					}
				} else {
					/* Handle dotted attrpath like packages.aarch64-darwin.default */
					char *pkg_name = NULL;
					int pkg_cnt = 0;
					TSNode p = find_first_pkg_in_attrset(
						out_body, nix_src,
						&pkg_name, &pkg_cnt);

					if (!ts_node_is_null(p))
						drv_node = unwrap_expr(p);
					if (pkg_cnt > 1 && pkg_name) {
						ret = append_todo_fmt(
							&ctx.todos,
							&ctx.todo_len,
							&ctx.todo_cap,
							"# TODO(rime-import): flake defines multiple packages; imported '%s'",
							pkg_name);
					}
					free(pkg_name);
					if (ret != 0)
						goto out_ctx;
				}
			}
		}
	} else {
		drv_node = expr;
	}

	if (!ts_node_is_null(drv_node) &&
	    strcmp(ts_node_type(drv_node), "apply_expression") == 0) {
		TSNode fn = ts_node_child_by_field_name(drv_node, "function", 8);
		TSNode arg = ts_node_child_by_field_name(drv_node, "argument", 8);
		char *fn_name = extract_fn_tail_name(fn, nix_src);

		if (fn_name && strcmp(fn_name, "buildRustPackage") == 0)
			ctx.has_cargo_builder = true;
		free(fn_name);

		ret = extract_derivation_attrset(&ctx, arg);
		if (ret != 0)
			goto out_ctx;
	} else {
		ret = append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				  "# TODO(rime-import): could not locate top-level derivation call");
		if (ret != 0)
			goto out_ctx;
	}

	if (drv_count > 1) {
		ret = append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				  "# TODO(rime-import): multiple derivations in file; scoped to top-level result derivation");
		if (ret != 0)
			goto out_ctx;
	}

	if (!recipe.package.name) {
		recipe.package.name = strdup("unnamed-nix-pkg");
		if (!recipe.package.name) {
			ret = -ENOMEM;
			goto out_ctx;
		}
		ret = append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				  "# TODO(rime-import): set [package].name");
		if (ret != 0)
			goto out_ctx;
	}
	if (!recipe.package.upstream_version) {
		recipe.package.upstream_version = strdup("0.0.0");
		if (!recipe.package.upstream_version) {
			ret = -ENOMEM;
			goto out_ctx;
		}
		ret = append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				  "# TODO(rime-import): set [package].upstream_version");
		if (ret != 0)
			goto out_ctx;
	}

	ret = resolve_source_url(&ctx);
	if (ret != 0)
		goto out_ctx;

	recipe.source.importer = strdup("nixpkgs");
	recipe.source.origin_ref = strdup(path);
	if (!recipe.source.importer || !recipe.source.origin_ref) {
		ret = -ENOMEM;
		goto out_ctx;
	}

	if (ctx.has_cargo_builder)
		recipe.u.cli.build.preset = RIME_BUILD_CARGO;
	else if (ctx.has_cmake_dep)
		recipe.u.cli.build.preset = RIME_BUILD_CMAKE;
	else if (ctx.has_meson_dep)
		recipe.u.cli.build.preset = RIME_BUILD_MESON;
	else
		recipe.u.cli.build.preset = RIME_BUILD_MAKE;

	n = snprintf(bin_buf, sizeof(bin_buf), "bin/%s", recipe.package.name);
	if (n < 0 || (size_t)n >= sizeof(bin_buf)) {
		ret = -ENAMETOOLONG;
		goto out_ctx;
	}
	ret = rime_str_list_push(&recipe.u.cli.outputs.bins, bin_buf);
	if (ret != 0)
		goto out_ctx;

	ret = append_todo_fmt(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
			      "# TODO(rime-import): guessed outputs.bins = [\"%s\"]; verify actual binary name",
			      bin_buf);
	if (ret != 0)
		goto out_ctx;

	if (ctx.is_flake) {
		ret = append_todo(&ctx.todos, &ctx.todo_len, &ctx.todo_cap,
				  "# TODO(rime-import): flake.nix detected; verify package outputs and inputs");
		if (ret != 0)
			goto out_ctx;
	}

	ret = rime_recipe_serialize(&recipe, &toml_buf, &toml_len, err, err_cap);
	if (ret != 0)
		goto out_ctx;

	ret = insert_source_todos(&toml_buf, &toml_len,
				  ctx.source_todos, ctx.source_todo_len);
	if (ret != 0)
		goto out_toml;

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
	free(ctx.fetcher_name);
	free(ctx.gh_owner);
	free(ctx.gh_repo);
	free(ctx.gh_rev);
	free(ctx.fetch_url);
	free(ctx.nix_hash);
	free(ctx.source_todos);
	free(ctx.todos);
	rime_recipe_free(&recipe);
out_tree:
	ts_tree_delete(tree);
out_parser:
	ts_parser_delete(parser);
out_src:
	free(nix_src);
out:
	return ret;
}
