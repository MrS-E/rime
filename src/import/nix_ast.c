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
#define PLACEHOLDER_URL \
	"https://example.invalid/rime-import-placeholder.tar.gz"
#define TODO_PREFIX		"# TODO(rime-import): "
#define NIX_MAX_BINDINGS	256
#define NIX_MAX_DEPTH		16
#define NIX_MAX_FLAKE_PKGS	32
#define NIX_PATH_CAP		256

/*
 * The importer never evaluates Nix.  It walks the tree-sitter AST of the
 * top-level result derivation, resolves only statically known strings
 * (literals, let bindings, inherit, rec and finalAttrs references) and
 * replaces anything else with a non-installable placeholder plus an
 * explicit TODO(rime-import) comment.
 */

struct todo_buf {
	char *buf;
	size_t len;
	size_t cap;
};

struct sbuf {
	char *p;
	size_t len;
	size_t cap;
};

struct nix_binding {
	TSNode name;		/* attrpath or inherited identifier */
	TSNode expr;		/* value, or inherit source expression */
	bool inherited;
	bool inherit_from;
};

struct nix_scope {
	struct nix_binding items[NIX_MAX_BINDINGS];
	size_t count;
};

struct flake_pkg {
	char path[NIX_PATH_CAP];
	TSNode node;
};

struct flake_scan {
	struct flake_pkg items[NIX_MAX_FLAKE_PKGS];
	size_t count;
	bool opaque;
	char opaque_path[NIX_PATH_CAP];
};

struct nix_extract_ctx {
	struct rime_recipe *recipe;
	const char *src;
	struct nix_scope lets;
	struct nix_scope drv;
	struct nix_scope fetch;
	bool drv_rec;
	bool has_self;
	TSNode self_param;
	bool is_flake;
	bool has_cargo_builder;
	bool has_cmake_dep;
	bool has_meson_dep;
	bool src_blocked;
	char *fetcher_name;
	char *main_program;
	struct todo_buf src_todos;
	struct todo_buf todos;
};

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

static int b64_val(int c)
{
	int v = -1;

	if (c >= 'A' && c <= 'Z')
		v = c - 'A';
	else if (c >= 'a' && c <= 'z')
		v = c - 'a' + 26;
	else if (c >= '0' && c <= '9')
		v = c - '0' + 52;
	else if (c == '+')
		v = 62;
	else if (c == '/')
		v = 63;

	return v;
}

/*
 * Decode an SRI "sha256-<base64>" hash.  For fetchurl this is the flat
 * file hash, i.e. exactly the tarball sha256 rime verifies.
 */
static bool sri_sha256_to_hex(const char *sri, char hex[65])
{
	static const char hex_chars[] = "0123456789abcdef";
	bool ok = false;
	unsigned char bytes[32];
	const char *p;
	unsigned int acc = 0;
	int bits = 0;
	size_t nb = 0;
	size_t i;
	int v;

	if (!sri || strncmp(sri, "sha256-", 7) != 0)
		goto out;
	p = sri + 7;
	if (strlen(p) != 44 || p[43] != '=')
		goto out;

	for (i = 0; i < 43; i++) {
		v = b64_val((unsigned char)p[i]);
		if (v < 0)
			goto out;
		acc = ((acc << 6) | (unsigned int)v) & 0xffffffu;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (nb >= sizeof(bytes))
				goto out;
			bytes[nb++] = (unsigned char)((acc >> bits) & 0xff);
		}
	}
	if (nb != sizeof(bytes))
		goto out;

	for (i = 0; i < sizeof(bytes); i++) {
		hex[i * 2] = hex_chars[bytes[i] >> 4];
		hex[i * 2 + 1] = hex_chars[bytes[i] & 0x0f];
	}
	hex[64] = '\0';
	ok = true;
out:
	return ok;
}

static bool todo_has_line(const struct todo_buf *tb, const char *line)
{
	bool found = false;
	size_t len = strlen(line);
	const char *p = tb->buf;

	while (p && (p = strstr(p, line)) != NULL) {
		if ((p == tb->buf || p[-1] == '\n') && p[len] == '\n') {
			found = true;
			break;
		}
		p++;
	}

	return found;
}

static int todo_add(struct todo_buf *tb, const char *fmt, ...)
{
	int ret = 0;
	char line[768];
	size_t plen = strlen(TODO_PREFIX);
	size_t len;
	size_t ncap;
	size_t i;
	char *nb;
	va_list ap;
	int n;

	memcpy(line, TODO_PREFIX, plen);
	va_start(ap, fmt);
	n = vsnprintf(line + plen, sizeof(line) - plen, fmt, ap);
	va_end(ap);
	if (n < 0) {
		ret = -EINVAL;
		goto out;
	}
	if ((size_t)n >= sizeof(line) - plen)
		memcpy(line + sizeof(line) - 4, "...", 4);

	/* TODOs are TOML comments: never let a newline escape them */
	len = strlen(line);
	for (i = 0; i < len; i++) {
		if ((unsigned char)line[i] < 0x20)
			line[i] = ' ';
	}

	if (todo_has_line(tb, line))
		goto out;

	if (tb->len + len + 2 > tb->cap) {
		ncap = tb->cap == 0 ? 512 : tb->cap * 2;
		while (ncap < tb->len + len + 2)
			ncap *= 2;
		nb = realloc(tb->buf, ncap);
		if (!nb) {
			ret = -ENOMEM;
			goto out;
		}
		tb->buf = nb;
		tb->cap = ncap;
	}

	memcpy(tb->buf + tb->len, line, len);
	tb->len += len;
	tb->buf[tb->len++] = '\n';
	tb->buf[tb->len] = '\0';
out:
	return ret;
}

static int sbuf_add(struct sbuf *sb, const char *s, size_t n)
{
	int ret = 0;
	size_t ncap;
	char *nb;

	if (sb->len + n + 1 > sb->cap) {
		ncap = sb->cap == 0 ? 128 : sb->cap * 2;
		while (ncap < sb->len + n + 1)
			ncap *= 2;
		nb = realloc(sb->p, ncap);
		if (!nb) {
			ret = -ENOMEM;
			goto out;
		}
		sb->p = nb;
		sb->cap = ncap;
	}
	memcpy(sb->p + sb->len, s, n);
	sb->len += n;
	sb->p[sb->len] = '\0';
out:
	return ret;
}

static char *node_text(TSNode node, const char *src)
{
	uint32_t start = ts_node_start_byte(node);
	uint32_t end = ts_node_end_byte(node);
	char *out = NULL;

	if (ts_node_is_null(node) || end < start) {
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

static bool node_text_eq(TSNode node, const char *src, const char *s,
			 size_t n)
{
	bool eq = false;
	uint32_t start;
	uint32_t end;

	if (ts_node_is_null(node))
		goto out;
	start = ts_node_start_byte(node);
	end = ts_node_end_byte(node);
	if (end >= start && (size_t)(end - start) == n &&
	    memcmp(src + start, s, n) == 0)
		eq = true;
out:
	return eq;
}

static bool node_is(TSNode node, const char *type)
{
	return !ts_node_is_null(node) && strcmp(ts_node_type(node), type) == 0;
}

static bool node_is_attrset(TSNode node)
{
	return node_is(node, "attrset_expression") ||
	       node_is(node, "rec_attrset_expression");
}

static bool contains_node_type(TSNode node, const char *type)
{
	uint32_t i;

	if (node_is(node, type))
		return true;
	for (i = 0; i < ts_node_named_child_count(node); i++) {
		if (contains_node_type(ts_node_named_child(node, i), type))
			return true;
	}
	return false;
}

static TSNode field(TSNode node, const char *name)
{
	return ts_node_child_by_field_name(node, name, (uint32_t)strlen(name));
}

static void scope_push(struct nix_scope *sc, TSNode name, TSNode expr,
		       bool inherited, bool inherit_from)
{
	if (sc->count < NIX_MAX_BINDINGS) {
		sc->items[sc->count].name = name;
		sc->items[sc->count].expr = expr;
		sc->items[sc->count].inherited = inherited;
		sc->items[sc->count].inherit_from = inherit_from;
		sc->count++;
	}
}

static void scope_collect(struct nix_scope *sc, TSNode node)
{
	uint32_t i;
	uint32_t j;
	uint32_t k;
	uint32_t n = ts_node_named_child_count(node);

	for (i = 0; i < n; i++) {
		TSNode set = ts_node_named_child(node, i);
		uint32_t bn;

		if (!node_is(set, "binding_set"))
			continue;

		bn = ts_node_named_child_count(set);
		for (j = 0; j < bn; j++) {
			TSNode b = ts_node_named_child(set, j);
			bool from = node_is(b, "inherit_from");
			TSNode attrs;
			uint32_t an;

			if (node_is(b, "binding")) {
				scope_push(sc, field(b, "attrpath"),
					   field(b, "expression"), false,
					   false);
				continue;
			}
			if (!node_is(b, "inherit") && !from)
				continue;

			attrs = field(b, "attrs");
			an = ts_node_named_child_count(attrs);
			for (k = 0; k < an; k++) {
				TSNode id = ts_node_named_child(attrs, k);

				if (node_is(id, "identifier"))
					scope_push(sc, id,
						   from ? field(b, "expression")
							: id,
						   true, from);
			}
		}
	}
}

static const struct nix_binding *scope_find(const struct nix_scope *sc,
					    const char *src, const char *name,
					    size_t name_len)
{
	const struct nix_binding *hit = NULL;
	size_t i;

	for (i = sc->count; i-- > 0; ) {
		if (node_text_eq(sc->items[i].name, src, name, name_len)) {
			hit = &sc->items[i];
			break;
		}
	}

	return hit;
}

static const struct nix_binding *scope_get(const struct nix_scope *sc,
					   const char *src, const char *name)
{
	return scope_find(sc, src, name, strlen(name));
}

/*
 * Strip function headers, let blocks, with blocks and parentheses.  Let
 * bindings are recorded so later string resolution can see them; when
 * record_self is set, the "finalAttrs:" parameter name is remembered.
 */
static TSNode unwrap_collect(struct nix_extract_ctx *ctx, TSNode node,
			     bool record_self)
{
	TSNode next;

	while (!ts_node_is_null(node)) {
		if (node_is(node, "function_expression")) {
			next = field(node, "universal");
			if (record_self && !ts_node_is_null(next) &&
			    ts_node_is_null(field(node, "formals"))) {
				ctx->self_param = next;
				ctx->has_self = true;
			}
			next = field(node, "body");
		} else if (node_is(node, "let_expression")) {
			if (ctx)
				scope_collect(&ctx->lets, node);
			next = field(node, "body");
		} else if (node_is(node, "with_expression")) {
			next = field(node, "body");
		} else if (node_is(node, "parenthesized_expression") &&
			   ts_node_named_child_count(node) > 0) {
			next = ts_node_named_child(node, 0);
		} else {
			break;
		}
		if (ts_node_is_null(next))
			break;
		node = next;
	}

	return node;
}

static int resolve_expr(struct nix_extract_ctx *ctx, TSNode node, int depth,
			char **out);

static int resolve_binding(struct nix_extract_ctx *ctx,
			   const struct nix_scope *owner,
			   const struct nix_binding *b, int depth, char **out)
{
	int ret = 0;
	const struct nix_binding *outer;
	uint32_t s;
	uint32_t e;

	*out = NULL;
	if (!b || depth > NIX_MAX_DEPTH)
		goto out;

	if (b->inherit_from) {
		/* inherit (finalAttrs) version; */
		if (ctx->has_self && node_is(b->expr, "variable_expression") &&
		    node_text_eq(b->expr, ctx->src,
				 ctx->src + ts_node_start_byte(ctx->self_param),
				 ts_node_end_byte(ctx->self_param) -
				 ts_node_start_byte(ctx->self_param))) {
			s = ts_node_start_byte(b->name);
			e = ts_node_end_byte(b->name);
			outer = scope_find(&ctx->drv, ctx->src, ctx->src + s,
					   e - s);
			if (outer && outer != b)
				ret = resolve_binding(ctx, &ctx->drv, outer,
						      depth + 1, out);
		}
	} else if (b->inherited) {
		/* inherit x; takes x from the enclosing (let) scope */
		if (owner != &ctx->lets) {
			s = ts_node_start_byte(b->name);
			e = ts_node_end_byte(b->name);
			outer = scope_find(&ctx->lets, ctx->src, ctx->src + s,
					   e - s);
			ret = resolve_binding(ctx, &ctx->lets, outer,
					      depth + 1, out);
		}
	} else {
		ret = resolve_expr(ctx, b->expr, depth + 1, out);
	}
out:
	return ret;
}

static int lookup_var(struct nix_extract_ctx *ctx, TSNode name, int depth,
		      char **out)
{
	int ret = 0;
	const struct nix_binding *b = NULL;
	const struct nix_scope *owner = NULL;
	uint32_t s = ts_node_start_byte(name);
	uint32_t e = ts_node_end_byte(name);

	*out = NULL;
	if (ctx->drv_rec) {
		b = scope_find(&ctx->drv, ctx->src, ctx->src + s, e - s);
		owner = &ctx->drv;
	}
	if (!b) {
		b = scope_find(&ctx->lets, ctx->src, ctx->src + s, e - s);
		owner = &ctx->lets;
	}
	if (b)
		ret = resolve_binding(ctx, owner, b, depth, out);

	return ret;
}

static int append_escape(struct sbuf *sb, const char *t, size_t n,
			 bool indented)
{
	int ret = 0;
	char c;

	if (indented && n >= 3 && strncmp(t, "'''", 3) == 0) {
		ret = sbuf_add(sb, "''", 2);
		goto out;
	}
	if (indented && n >= 3 && t[0] == '\'' && t[1] == '\'') {
		t += 2;
		n -= 2;
	}
	if (n >= 2 && t[0] == '\\') {
		c = t[1];
		if (c == 'n')
			c = '\n';
		else if (c == 't')
			c = '\t';
		else if (c == 'r')
			c = '\r';
		ret = sbuf_add(sb, &c, 1);
	} else if (n >= 1 && t[0] == '$') {
		ret = sbuf_add(sb, "$", 1);
	} else {
		ret = sbuf_add(sb, t, n);
	}
out:
	return ret;
}

static int resolve_string(struct nix_extract_ctx *ctx, TSNode node, int depth,
			  char **out)
{
	int ret = 0;
	bool indented = node_is(node, "indented_string_expression");
	struct sbuf sb = {0};
	bool ok = true;
	char *part = NULL;
	uint32_t i;
	uint32_t n = ts_node_named_child_count(node);

	*out = NULL;
	ret = sbuf_add(&sb, "", 0);
	if (ret != 0)
		goto out;

	for (i = 0; i < n && ok; i++) {
		TSNode c = ts_node_named_child(node, i);
		uint32_t s = ts_node_start_byte(c);
		uint32_t e = ts_node_end_byte(c);

		if (node_is(c, "string_fragment")) {
			ret = sbuf_add(&sb, ctx->src + s, e - s);
		} else if (node_is(c, "escape_sequence") ||
			   node_is(c, "dollar_escape")) {
			ret = append_escape(&sb, ctx->src + s, e - s,
					    indented);
		} else if (node_is(c, "interpolation")) {
			ret = resolve_expr(ctx, field(c, "expression"),
					   depth + 1, &part);
			if (ret == 0 && part)
				ret = sbuf_add(&sb, part, strlen(part));
			else if (ret == 0)
				ok = false;
			free(part);
			part = NULL;
		}
		if (ret != 0)
			goto out;
	}

	if (ok) {
		*out = sb.p;
		sb.p = NULL;
	}
out:
	free(sb.p);
	return ret;
}

static int resolve_expr(struct nix_extract_ctx *ctx, TSNode node, int depth,
			char **out)
{
	int ret = 0;
	TSNode inner;
	TSNode ap;
	const struct nix_binding *b;
	uint32_t s;
	uint32_t e;

	*out = NULL;
	if (ts_node_is_null(node) || depth > NIX_MAX_DEPTH)
		goto out;

	if (node_is(node, "parenthesized_expression") &&
	    ts_node_named_child_count(node) > 0) {
		ret = resolve_expr(ctx, ts_node_named_child(node, 0), depth + 1,
				   out);
	} else if (node_is(node, "string_expression") ||
		   node_is(node, "indented_string_expression")) {
		ret = resolve_string(ctx, node, depth, out);
	} else if (node_is(node, "variable_expression")) {
		ret = lookup_var(ctx, field(node, "name"), depth, out);
	} else if (node_is(node, "select_expression") && ctx->has_self &&
		   ts_node_is_null(field(node, "default"))) {
		/* finalAttrs.<attr> refers to the derivation attrset */
		inner = field(node, "expression");
		ap = field(node, "attrpath");
		s = ts_node_start_byte(ctx->self_param);
		e = ts_node_end_byte(ctx->self_param);
		if (node_is(inner, "variable_expression") &&
		    node_text_eq(inner, ctx->src, ctx->src + s, e - s) &&
		    ts_node_named_child_count(ap) == 1) {
			s = ts_node_start_byte(ap);
			e = ts_node_end_byte(ap);
			b = scope_find(&ctx->drv, ctx->src, ctx->src + s,
				       e - s);
			ret = resolve_binding(ctx, &ctx->drv, b, depth, out);
		}
	}
out:
	return ret;
}

static char *extract_fn_tail_name(TSNode fn_node, const char *src)
{
	char *full = NULL;
	char *out = NULL;
	const char *dot;

	if (!node_is(fn_node, "variable_expression") &&
	    !node_is(fn_node, "select_expression")) {
		out = strdup("");
		goto out;
	}
	full = node_text(fn_node, src);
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
	    strcmp(name, "buildGoPackage") == 0 ||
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
	char *name;

	if (node_is(node, "apply_expression")) {
		name = extract_fn_tail_name(field(node, "function"), src);
		if (is_derivation_fn_name(name))
			(*count)++;
		free(name);
	}

	for (i = 0; i < n; i++)
		count_derivations(ts_node_named_child(node, i), src, count);
}

static bool is_setup_hook_name(const char *name)
{
	return strstr(name, "Hook") != NULL ||
	       strcmp(name, "installShellFiles") == 0 ||
	       strcmp(name, "makeWrapper") == 0 ||
	       strcmp(name, "makeBinaryWrapper") == 0 ||
	       strcmp(name, "removeReferencesTo") == 0 ||
	       strcmp(name, "copyDesktopItems") == 0;
}

static bool str_list_has(const struct rime_str_list *list, const char *val)
{
	bool found = false;
	size_t i;

	for (i = 0; i < list->count; i++) {
		if (strcmp(list->items[i], val) == 0) {
			found = true;
			break;
		}
	}

	return found;
}

static int add_dep_node(struct nix_extract_ctx *ctx, TSNode item,
			bool is_build)
{
	int ret = 0;
	char *txt = node_text(item, ctx->src);
	const char *name;
	struct rime_str_list *list;

	if (!txt) {
		ret = -ENOMEM;
		goto out;
	}

	name = txt;
	if (strncmp(name, "pkgs.", 5) == 0)
		name += 5;

	if (strchr(name, '.')) {
		ret = todo_add(&ctx->todos,
			       "Nix dependency selector '%.120s' is not a plain package name; skipped, review [deps]",
			       txt);
		goto out_free;
	}
	if (is_setup_hook_name(name)) {
		ret = todo_add(&ctx->todos,
			       "Nix setup hook '%.120s' has no rime equivalent; omitted from [deps]",
			       name);
		goto out_free;
	}

	if (strcmp(name, "cmake") == 0)
		ctx->has_cmake_dep = true;
	if (strcmp(name, "meson") == 0)
		ctx->has_meson_dep = true;

	list = is_build ? &ctx->recipe->u.cli.deps.build
			: &ctx->recipe->u.cli.deps.dynamic;
	if (!str_list_has(list, name))
		ret = rime_str_list_push(list, name);
out_free:
	free(txt);
out:
	return ret;
}

static bool is_optional_fn(TSNode fn, const char *src, bool *plural)
{
	bool match = false;

	if (node_text_eq(fn, src, "lib.optional", 12) ||
	    node_text_eq(fn, src, "optional", 8)) {
		match = true;
		*plural = false;
	} else if (node_text_eq(fn, src, "lib.optionals", 13) ||
		   node_text_eq(fn, src, "optionals", 9)) {
		match = true;
		*plural = true;
	}

	return match;
}

static int extract_deps_expr(struct nix_extract_ctx *ctx, TSNode node,
			     bool is_build, int depth);

static int extract_deps_item(struct nix_extract_ctx *ctx, TSNode node,
			     bool is_build, int depth)
{
	int ret = 0;

	if (node_is(node, "variable_expression") ||
	    node_is(node, "select_expression"))
		ret = add_dep_node(ctx, node, is_build);
	else
		ret = extract_deps_expr(ctx, node, is_build, depth + 1);

	return ret;
}

static int extract_deps_expr(struct nix_extract_ctx *ctx, TSNode node,
			     bool is_build, int depth)
{
	int ret = 0;
	uint32_t i;
	uint32_t n = ts_node_named_child_count(node);
	TSNode fn;
	TSNode child;
	bool plural = false;
	char *txt = NULL;

	if (ts_node_is_null(node) || depth > NIX_MAX_DEPTH)
		goto out;

	if (node_is(node, "list_expression")) {
		for (i = 0; i < n; i++) {
			child = ts_node_named_child(node, i);
			if (node_is(child, "comment"))
				continue;
			ret = extract_deps_item(ctx, child, is_build, depth);
			if (ret != 0)
				goto out;
		}
	} else if (node_is(node, "binary_expression")) {
		ret = extract_deps_expr(ctx, field(node, "left"), is_build,
					depth + 1);
		if (ret == 0)
			ret = extract_deps_expr(ctx, field(node, "right"),
						is_build, depth + 1);
	} else if (node_is(node, "with_expression")) {
		ret = extract_deps_expr(ctx, field(node, "body"), is_build,
					depth + 1);
	} else if (node_is(node, "parenthesized_expression") && n > 0) {
		ret = extract_deps_expr(ctx, ts_node_named_child(node, 0),
					is_build, depth + 1);
	} else if (node_is(node, "apply_expression") &&
		   node_is(field(node, "function"), "apply_expression") &&
		   is_optional_fn(field(field(node, "function"), "function"),
				  ctx->src, &plural)) {
		txt = node_text(node, ctx->src);
		if (!txt) {
			ret = -ENOMEM;
			goto out;
		}
		ret = todo_add(&ctx->todos,
			       "conditional or dynamic dependency expression '%.160s' imported unconditionally; review [deps]",
			       txt);
		if (ret != 0)
			goto out;
		fn = field(node, "argument");
		if (plural)
			ret = extract_deps_expr(ctx, fn, is_build, depth + 1);
		else
			ret = extract_deps_item(ctx, fn, is_build, depth);
	} else if (node_is(node, "if_expression")) {
		txt = node_text(field(node, "condition"), ctx->src);
		if (!txt) {
			ret = -ENOMEM;
			goto out;
		}
		ret = todo_add(&ctx->todos,
			       "conditional or dynamic dependency expression 'if %.160s' imported from both branches; review [deps]",
			       txt);
		if (ret == 0)
			ret = extract_deps_expr(ctx, field(node, "consequence"),
						is_build, depth + 1);
		if (ret == 0)
			ret = extract_deps_expr(ctx, field(node, "alternative"),
						is_build, depth + 1);
	} else {
		txt = node_text(node, ctx->src);
		if (!txt) {
			ret = -ENOMEM;
			goto out;
		}
		ret = todo_add(&ctx->todos,
			       "conditional or dynamic dependency expression '%.160s' not imported; review [deps]",
			       txt);
	}
out:
	free(txt);
	return ret;
}

static bool is_phase_or_hook_attr(const char *name)
{
	size_t len = strlen(name);
	bool match = false;

	if (len >= 5 && strcmp(name + len - 5, "Phase") == 0)
		match = true;
	else if ((strncmp(name, "pre", 3) == 0 && len > 3 &&
		  isupper((unsigned char)name[3])) ||
		 (strncmp(name, "post", 4) == 0 && len > 4 &&
		  isupper((unsigned char)name[4])))
		match = true;

	return match;
}

static bool is_flags_attr(const char *name)
{
	size_t len = strlen(name);

	return len >= 5 && strcmp(name + len - 5, "Flags") == 0;
}

static int extract_meta(struct nix_extract_ctx *ctx, TSNode meta_node)
{
	int ret = 0;
	struct nix_scope *meta = NULL;
	TSNode inner = unwrap_collect(NULL, meta_node, false);
	char *val = NULL;

	if (!node_is_attrset(inner))
		goto out;

	meta = calloc(1, sizeof(*meta));
	if (!meta) {
		ret = -ENOMEM;
		goto out;
	}
	scope_collect(meta, inner);

	ret = resolve_binding(ctx, meta, scope_get(meta, ctx->src,
						     "description"), 0, &val);
	if (ret != 0)
		goto out;
	ctx->recipe->package.description = val;

	ret = resolve_binding(ctx, meta, scope_get(meta, ctx->src,
						     "homepage"), 0, &val);
	if (ret != 0)
		goto out;
	ctx->recipe->package.homepage = val;

	ret = resolve_binding(ctx, meta, scope_get(meta, ctx->src,
						     "mainProgram"), 0, &val);
	if (ret != 0)
		goto out;
	ctx->main_program = val;
out:
	free(meta);
	return ret;
}

static int src_todo_text(struct nix_extract_ctx *ctx, const char *fmt,
			 TSNode node)
{
	int ret = 0;
	char *txt = node_text(node, ctx->src);

	if (!txt) {
		ret = -ENOMEM;
		goto out;
	}
	ctx->src_blocked = true;
	ret = todo_add(&ctx->src_todos, fmt, txt);
	free(txt);
out:
	return ret;
}

static int parse_src(struct nix_extract_ctx *ctx,
		     const struct nix_binding *b)
{
	int ret = 0;
	TSNode inner;
	TSNode arg;

	if (!b) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "derivation has no src attribute; set [source] manually");
		goto out;
	}
	if (b->inherited || b->inherit_from) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix src is inherited and cannot be resolved statically; set [source] manually");
		goto out;
	}

	if (contains_node_type(b->expr, "let_expression")) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix src expression contains 'let'; lexical scoping of let bindings in src is not supported; set [source] manually");
		goto out;
	}

	inner = unwrap_collect(ctx, b->expr, false);
	if (!node_is(inner, "apply_expression")) {
		ret = src_todo_text(ctx,
				    "Nix src '%.160s' is not a fetcher call; replace [source] manually",
				    inner);
		goto out;
	}

	ctx->fetcher_name = extract_fn_tail_name(field(inner, "function"),
						 ctx->src);
	if (!ctx->fetcher_name) {
		ret = -ENOMEM;
		goto out;
	}
	if (strcmp(ctx->fetcher_name, "fetchurl") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchzip") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchFromGitHub") != 0 &&
	    strcmp(ctx->fetcher_name, "fetchFromGitLab") != 0) {
		ret = src_todo_text(ctx,
				    "unsupported Nix fetcher '%.120s'; replace [source] with a tarball URL and sha256",
				    field(inner, "function"));
		goto out;
	}

	arg = unwrap_collect(ctx, field(inner, "argument"), false);
	if (!node_is_attrset(arg)) {
		ret = src_todo_text(ctx,
				    "Nix fetcher argument '%.160s' is not an attribute set; replace [source] manually",
				    arg);
		goto out;
	}
	scope_collect(&ctx->fetch, arg);
out:
	return ret;
}

/*
 * Resolve one fetcher argument.  *present reports whether it was written
 * at all; a present but unresolvable argument emits a [source] TODO.
 */
static int fetch_arg(struct nix_extract_ctx *ctx, const char *name,
		     bool *present, char **out)
{
	int ret = 0;
	const struct nix_binding *b = scope_get(&ctx->fetch, ctx->src, name);
	char *txt = NULL;

	*out = NULL;
	if (present)
		*present = b != NULL;
	if (!b)
		goto out;

	ret = resolve_binding(ctx, &ctx->fetch, b, 0, out);
	if (ret != 0 || *out)
		goto out;

	txt = node_text(b->inherited ? b->name : b->expr, ctx->src);
	if (!txt) {
		ret = -ENOMEM;
		goto out;
	}
	ctx->src_blocked = true;
	ret = todo_add(&ctx->src_todos,
		       "unresolved Nix string interpolation or non-literal fetcher argument '%s' ('%.160s'); replace [source].url",
		       name, txt);
	if (ret != 0)
		goto out;
	/* keep the attribute name visible even when the TODO is truncated */
	ret = todo_add(&ctx->src_todos,
		       "fetcher argument '%s' needs a concrete value", name);
out:
	free(txt);
	return ret;
}

static bool is_safe_component(const char *s, bool allow_slash)
{
	bool ok = s && s[0] != '\0';
	size_t i;

	for (i = 0; ok && s[i]; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!(isalnum(c) || c == '-' || c == '_' || c == '.' ||
		      c == '+' || (allow_slash && c == '/')))
			ok = false;
	}
	if (ok && (strstr(s, "..") || s[0] == '.' || s[0] == '/'))
		ok = false;

	return ok;
}

static int check_tree_altering_opts(struct nix_extract_ctx *ctx)
{
	static const char *const opts[] = {
		"fetchSubmodules", "leaveDotGit", "deepClone", "postFetch",
		"forceFetchGit", "sparseCheckout", "fetchLFS", "extraPostFetch",
		"githubBase", "group", "private", NULL
	};
	const struct nix_binding *b;
	int ret = 0;
	size_t i;

	for (i = 0; opts[i]; i++) {
		b = scope_get(&ctx->fetch, ctx->src, opts[i]);
		if (!b || (!b->inherited &&
			   node_text_eq(b->expr, ctx->src, "false", 5)))
			continue;
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix fetcher option '%s' changes the fetched host or source tree; the archive URL cannot be derived, replace [source] manually",
			       opts[i]);
		if (ret != 0)
			goto out;
	}
out:
	return ret;
}

static int resolve_forge_url(struct nix_extract_ctx *ctx, char **url_out)
{
	int ret = 0;
	bool gitlab = strcmp(ctx->fetcher_name, "fetchFromGitLab") == 0;
	bool has_tag = false;
	bool has_domain = false;
	char *owner = NULL;
	char *repo = NULL;
	char *rev = NULL;
	char *domain = NULL;
	char buf[1024];
	int n;

	*url_out = NULL;
	ret = check_tree_altering_opts(ctx);
	if (ret != 0)
		goto out;

	ret = fetch_arg(ctx, "owner", NULL, &owner);
	if (ret == 0)
		ret = fetch_arg(ctx, "repo", NULL, &repo);
	if (ret == 0)
		ret = fetch_arg(ctx, "tag", &has_tag, &rev);
	if (ret == 0 && !has_tag)
		ret = fetch_arg(ctx, "rev", NULL, &rev);
	if (ret == 0 && gitlab)
		ret = fetch_arg(ctx, "domain", &has_domain, &domain);
	if (ret != 0 || ctx->src_blocked)
		goto out;

	if (!owner || !repo || !rev) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix %s call lacks owner/repo/rev; replace [source] manually",
			       ctx->fetcher_name);
		goto out;
	}
	if (!is_safe_component(owner, false) ||
	    !is_safe_component(repo, false) ||
	    !is_safe_component(rev, true) ||
	    (domain && !is_safe_component(domain, false))) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix %s arguments contain characters unsafe for an archive URL; replace [source] manually",
			       ctx->fetcher_name);
		goto out;
	}

	if (gitlab)
		n = snprintf(buf, sizeof(buf),
			     "https://%s/%s/%s/-/archive/%s/%s-%s.tar.gz",
			     domain ? domain : "gitlab.com", owner, repo, rev,
			     repo, rev);
	else if (has_tag)
		n = snprintf(buf, sizeof(buf),
			     "https://github.com/%s/%s/archive/refs/tags/%s.tar.gz",
			     owner, repo, rev);
	else
		n = snprintf(buf, sizeof(buf),
			     "https://github.com/%s/%s/archive/%s.tar.gz",
			     owner, repo, rev);
	if (n < 0 || (size_t)n >= sizeof(buf)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	*url_out = strdup(buf);
	if (!*url_out) {
		ret = -ENOMEM;
		goto out;
	}

	ret = todo_add(&ctx->src_todos,
		       "Nix %s hash is a NAR hash of the unpacked tree, not the archive sha256; download the URL and set [source].sha256",
		       ctx->fetcher_name);
out:
	free(owner);
	free(repo);
	free(rev);
	free(domain);
	return ret;
}

static int resolve_fetchurl(struct nix_extract_ctx *ctx, char **url_out,
			    char **sha_out)
{
	int ret = 0;
	bool zip = strcmp(ctx->fetcher_name, "fetchzip") == 0;
	bool present = false;
	const struct nix_binding *b;
	TSNode list;
	char *url = NULL;
	char *hash = NULL;
	char hex[65];
	size_t i;

	*url_out = NULL;
	*sha_out = NULL;

	ret = check_tree_altering_opts(ctx);
	if (ret != 0)
		goto out;

	ret = fetch_arg(ctx, "url", &present, &url);
	if (ret != 0)
		goto out;
	if (!present) {
		b = scope_get(&ctx->fetch, ctx->src, "urls");
		list = b && !b->inherited ? b->expr : (TSNode){0};
		if (node_is(list, "list_expression") &&
		    ts_node_named_child_count(list) > 0) {
			ret = resolve_expr(ctx, ts_node_named_child(list, 0),
					   0, &url);
			if (ret == 0)
				ret = todo_add(&ctx->src_todos,
					       "Nix fetchurl 'urls' mirror list: imported the first entry only");
			if (ret != 0)
				goto out;
		}
		if (!url) {
			ctx->src_blocked = true;
			ret = todo_add(&ctx->src_todos,
				       "could not extract a concrete [source].url from Nix %s",
				       ctx->fetcher_name);
			goto out;
		}
	}
	if (ctx->src_blocked)
		goto out;

	if (strncmp(url, "mirror://", 9) == 0) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix mirror:// URL '%.200s' cannot be fetched directly; replace with https:// URL",
			       url);
		goto out;
	}
	if (strncmp(url, "https://", 8) != 0 &&
	    strncmp(url, "http://", 7) != 0) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "Nix source URL '%.200s' uses an unsupported scheme; replace [source].url",
			       url);
		goto out;
	}

	*url_out = url;
	url = NULL;

	if (zip) {
		ret = todo_add(&ctx->src_todos,
			       "Nix fetchzip hash is a NAR hash of the unpacked tree, not the archive sha256; download the URL and set [source].sha256");
		goto out;
	}

	ret = fetch_arg(ctx, "hash", &present, &hash);
	if (ret == 0 && !present)
		ret = fetch_arg(ctx, "sha256", &present, &hash);
	if (ret != 0)
		goto out;

	if (hash && is_valid_sha256_hex(hash)) {
		for (i = 0; i < 64; i++)
			hex[i] = (char)tolower((unsigned char)hash[i]);
		hex[64] = '\0';
		*sha_out = strdup(hex);
	} else if (hash && sri_sha256_to_hex(hash, hex)) {
		*sha_out = strdup(hex);
	} else {
		ret = todo_add(&ctx->src_todos,
			       "convert Nix hash '%.100s' (SRI/base32 or non-sha256) to tarball sha256 hex",
			       hash ? hash : "<missing>");
		goto out;
	}
	if (!*sha_out)
		ret = -ENOMEM;
out:
	free(url);
	free(hash);
	return ret;
}

static int resolve_source(struct nix_extract_ctx *ctx)
{
	int ret = 0;
	char *url = NULL;
	char *sha = NULL;

	if (!ctx->src_blocked && ctx->fetcher_name) {
		if (strcmp(ctx->fetcher_name, "fetchurl") == 0 ||
		    strcmp(ctx->fetcher_name, "fetchzip") == 0)
			ret = resolve_fetchurl(ctx, &url, &sha);
		else
			ret = resolve_forge_url(ctx, &url);
		if (ret != 0)
			goto out;
	}

	/* any source TODO means the URL must not look installable */
	if (ctx->src_blocked || !url) {
		free(url);
		free(sha);
		url = NULL;
		sha = NULL;
		if (!ctx->src_blocked) {
			ret = todo_add(&ctx->src_todos,
				       "could not extract [source].url");
			if (ret != 0)
				goto out;
		}
	}

	ctx->recipe->source.url = url ? url : strdup(PLACEHOLDER_URL);
	ctx->recipe->source.sha256 = sha ? sha : strdup(PLACEHOLDER_SHA256);
	url = NULL;
	sha = NULL;
	if (!ctx->recipe->source.url || !ctx->recipe->source.sha256)
		ret = -ENOMEM;
out:
	free(url);
	free(sha);
	return ret;
}

static int extract_misc_attrs(struct nix_extract_ctx *ctx)
{
	int ret = 0;
	size_t i;
	char *name = NULL;
	const struct nix_binding *b;

	for (i = 0; i < ctx->drv.count; i++) {
		b = &ctx->drv.items[i];
		name = node_text(b->name, ctx->src);
		if (!name) {
			ret = -ENOMEM;
			goto out;
		}

		if (strcmp(name, "nativeBuildInputs") == 0 ||
		    strcmp(name, "buildInputs") == 0 ||
		    strcmp(name, "propagatedBuildInputs") == 0) {
			if (b->inherited || b->inherit_from)
				ret = todo_add(&ctx->todos,
					       "Nix '%s' is inherited; review [deps]",
					       name);
			else
				ret = extract_deps_expr(
					ctx, b->expr,
					strcmp(name, "nativeBuildInputs") == 0,
					0);
		} else if (strcmp(name, "cargoHash") == 0 ||
			   strcmp(name, "cargoSha256") == 0 ||
			   strcmp(name, "cargoLock") == 0) {
			ret = todo_add(&ctx->todos,
				       "Nix %s (NAR) requires manual verification or cargo vendor",
				       name);
		} else if (strcmp(name, "vendorHash") == 0 ||
			   strcmp(name, "vendorSha256") == 0) {
			ret = todo_add(&ctx->todos,
				       "Nix %s (Go module NAR hash) has no rime equivalent; vendor Go modules manually",
				       name);
		} else if (strcmp(name, "patches") == 0) {
			ret = todo_add(&ctx->todos,
				       "Nix patches list requires manual porting");
		} else if (strcmp(name, "sourceRoot") == 0) {
			ret = todo_add(&ctx->todos,
				       "Nix sourceRoot changes the build directory; adjust [build]");
		} else if (is_phase_or_hook_attr(name)) {
			ret = todo_add(&ctx->todos,
				       "Nix custom phase/hook '%s' requires manual review",
				       name);
		} else if (is_flags_attr(name)) {
			ret = todo_add(&ctx->todos,
				       "Nix build flags '%s' require manual review",
				       name);
		}

		free(name);
		name = NULL;
		if (ret != 0)
			goto out;
	}
out:
	return ret;
}

static int load_derivation(struct nix_extract_ctx *ctx, TSNode drv_node)
{
	int ret = 0;
	TSNode fn = field(drv_node, "function");
	TSNode arg;
	char *fn_name = NULL;
	char *fn_text = NULL;
	char *val = NULL;
	const struct nix_binding *b;

	fn_name = extract_fn_tail_name(fn, ctx->src);
	fn_text = node_text(fn, ctx->src);
	if (!fn_name || !fn_text) {
		ret = -ENOMEM;
		goto out;
	}

	if (!is_derivation_fn_name(fn_name)) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "top-level expression calls '%.120s', which is not a recognized derivation builder (stdenv.mkDerivation, buildRustPackage); nothing was imported",
			       fn_text);
		goto out;
	}
	if (strcmp(fn_name, "buildRustPackage") == 0) {
		ctx->has_cargo_builder = true;
	} else if (strncmp(fn_name, "buildGo", 7) == 0) {
		ret = todo_add(&ctx->todos,
			       "Nix Go builder '%.120s' has no rime preset; preset 'make' is a placeholder, write [build] phases for 'go build'",
			       fn_text);
	} else if (strncmp(fn_name, "buildPython", 11) == 0) {
		ret = todo_add(&ctx->todos,
			       "Nix Python builder '%.120s' has no rime preset; preset 'make' is a placeholder, write [build] phases manually",
			       fn_text);
	}
	if (ret != 0)
		goto out;

	arg = unwrap_collect(ctx, field(drv_node, "argument"), true);
	if (!node_is_attrset(arg)) {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "derivation argument is not a literal attribute set; nothing was imported");
		goto out;
	}
	ctx->drv_rec = node_is(arg, "rec_attrset_expression");
	scope_collect(&ctx->drv, arg);

	b = scope_get(&ctx->drv, ctx->src, "pname");
	ret = resolve_binding(ctx, &ctx->drv, b, 0, &val);
	if (ret != 0)
		goto out;
	ctx->recipe->package.name = val;
	if (b && !val)
		ret = todo_add(&ctx->todos,
			       "Nix pname is not a statically resolvable string");
	else if (!b && scope_get(&ctx->drv, ctx->src, "name"))
		ret = todo_add(&ctx->todos,
			       "Nix derivation uses 'name' instead of pname/version; split it manually");
	if (ret != 0)
		goto out;

	b = scope_get(&ctx->drv, ctx->src, "version");
	ret = resolve_binding(ctx, &ctx->drv, b, 0, &val);
	if (ret != 0)
		goto out;
	ctx->recipe->package.upstream_version = val;
	if (b && !val) {
		ret = todo_add(&ctx->todos,
			       "Nix version is not a statically resolvable string");
		if (ret != 0)
			goto out;
	}

	b = scope_get(&ctx->drv, ctx->src, "meta");
	if (b && !b->inherited && !b->inherit_from) {
		ret = extract_meta(ctx, b->expr);
		if (ret != 0)
			goto out;
	}

	ret = parse_src(ctx, scope_get(&ctx->drv, ctx->src, "src"));
	if (ret != 0)
		goto out;

	ret = extract_misc_attrs(ctx);
out:
	free(fn_name);
	free(fn_text);
	return ret;
}

static int scan_flake_attrset(struct nix_extract_ctx *ctx, TSNode attrset,
			      const char *prefix, struct flake_scan *fs,
			      int depth)
{
	int ret = 0;
	uint32_t i;
	uint32_t j;
	uint32_t n = ts_node_named_child_count(attrset);
	char *ap = NULL;
	char full[NIX_PATH_CAP];
	TSNode val;
	size_t segs;
	size_t k;
	int w;

	if (depth > 3)
		goto out;

	for (i = 0; i < n; i++) {
		TSNode set = ts_node_named_child(attrset, i);
		uint32_t bn;

		if (!node_is(set, "binding_set"))
			continue;
		bn = ts_node_named_child_count(set);
		for (j = 0; j < bn; j++) {
			TSNode b = ts_node_named_child(set, j);

			if (!node_is(b, "binding"))
				continue;
			ap = node_text(field(b, "attrpath"), ctx->src);
			if (!ap) {
				ret = -ENOMEM;
				goto out;
			}
			if (prefix[0])
				w = snprintf(full, sizeof(full), "%s.%s",
					     prefix, ap);
			else
				w = snprintf(full, sizeof(full), "%s", ap);
			free(ap);
			ap = NULL;
			if (w < 0 || (size_t)w >= sizeof(full))
				continue;
			if (strcmp(full, "packages") != 0 &&
			    strncmp(full, "packages.", 9) != 0)
				continue;

			segs = 1;
			for (k = 0; full[k]; k++) {
				if (full[k] == '.')
					segs++;
			}

			val = unwrap_collect(NULL, field(b, "expression"),
					     false);
			if (segs == 3) {
				if (fs->count < NIX_MAX_FLAKE_PKGS) {
					memcpy(fs->items[fs->count].path, full,
					       sizeof(full));
					fs->items[fs->count].node =
						field(b, "expression");
					fs->count++;
				}
			} else if (segs < 3 && node_is_attrset(val)) {
				ret = scan_flake_attrset(ctx, val, full, fs,
							 depth + 1);
				if (ret != 0)
					goto out;
			} else if (segs < 3) {
				fs->opaque = true;
				memcpy(fs->opaque_path, full, sizeof(full));
			}
		}
	}
out:
	return ret;
}

static int flake_pkg_score(const char *path)
{
	int score = 0;
	const char *sys = path + strlen("packages.");
	const char *dot = strchr(sys, '.');

	if (dot && (size_t)(dot - sys) == strlen("aarch64-darwin") &&
	    strncmp(sys, "aarch64-darwin", (size_t)(dot - sys)) == 0)
		score += 2;
	if (dot && strcmp(dot + 1, "default") == 0)
		score += 1;

	return score;
}

static int select_flake_pkg(struct nix_extract_ctx *ctx, TSNode root_set,
			    TSNode *drv_out)
{
	int ret = 0;
	const struct nix_binding *outputs;
	struct nix_scope *root = NULL;
	struct flake_scan *fs = NULL;
	TSNode body;
	size_t best = 0;
	size_t i;

	*drv_out = (TSNode){0};
	root = calloc(1, sizeof(*root));
	fs = calloc(1, sizeof(*fs));
	if (!root || !fs) {
		ret = -ENOMEM;
		goto out;
	}
	scope_collect(root, root_set);
	outputs = scope_get(root, ctx->src, "outputs");
	if (!outputs || outputs->inherited || outputs->inherit_from) {
		ret = todo_add(&ctx->todos,
			       "flake has no literal 'outputs' function; write [package]/[source] manually");
		goto out;
	}

	body = unwrap_collect(ctx, outputs->expr, false);
	if (!node_is_attrset(body)) {
		ret = todo_add(&ctx->todos,
			       "flake outputs are computed (e.g. flake-utils eachDefaultSystem) and cannot be traversed statically; write [package]/[source] manually");
		goto out;
	}

	ret = scan_flake_attrset(ctx, body, "", fs, 0);
	if (ret != 0)
		goto out;

	if (fs->count == 0) {
		if (fs->opaque)
			ret = todo_add(&ctx->todos,
				       "flake output '%s' is computed (e.g. forAllSystems) and cannot be traversed statically; write [package]/[source] manually",
				       fs->opaque_path);
		else
			ret = todo_add(&ctx->todos,
				       "flake defines no packages.<system>.<name> output");
		goto out;
	}

	for (i = 1; i < fs->count; i++) {
		if (flake_pkg_score(fs->items[i].path) >
		    flake_pkg_score(fs->items[best].path))
			best = i;
	}
	if (fs->count > 1 || fs->opaque) {
		ret = todo_add(&ctx->todos,
			       "flake defines multiple package outputs; imported '%s' (prefers aarch64-darwin, then default)",
			       fs->items[best].path);
		if (ret != 0)
			goto out;
	}
	if (flake_pkg_score(fs->items[best].path) < 2) {
		ret = todo_add(&ctx->todos,
			       "flake package '%s' is not an aarch64-darwin output; verify it builds on macOS arm64",
			       fs->items[best].path);
		if (ret != 0)
			goto out;
	}

	*drv_out = unwrap_collect(ctx, fs->items[best].node, false);
out:
	free(root);
	free(fs);
	return ret;
}

static bool root_is_flake(TSNode set, const char *src)
{
	bool flake = false;
	uint32_t i;
	uint32_t j;
	uint32_t n = ts_node_named_child_count(set);

	for (i = 0; i < n && !flake; i++) {
		TSNode bs = ts_node_named_child(set, i);
		uint32_t bn;

		if (!node_is(bs, "binding_set"))
			continue;
		bn = ts_node_named_child_count(bs);
		for (j = 0; j < bn && !flake; j++) {
			TSNode b = ts_node_named_child(bs, j);
			TSNode ap = field(b, "attrpath");
			TSNode first;

			if (!node_is(b, "binding"))
				continue;
			first = ts_node_named_child(ap, 0);
			if (node_text_eq(first, src, "inputs", 6) ||
			    (node_text_eq(ap, src, "outputs", 7) &&
			     node_is(unwrap_collect(NULL,
						    field(b, "expression"),
						    false),
				     "attrset_expression")) ||
			    (node_text_eq(ap, src, "outputs", 7) &&
			     node_is(field(b, "expression"),
				     "function_expression")))
				flake = true;
		}
	}

	return flake;
}

static int insert_source_todos(char **toml_buf, size_t *toml_len,
			       const struct todo_buf *tb)
{
	int ret = 0;
	char *marker;
	char *after_line;
	size_t prefix_len;
	size_t suffix_len;
	char *combined;

	if (!tb->buf || tb->len == 0)
		goto out;

	marker = strstr(*toml_buf, "[source]\n");
	if (!marker)
		goto out;

	after_line = marker + strlen("[source]\n");
	prefix_len = (size_t)(after_line - *toml_buf);
	suffix_len = *toml_len - prefix_len;

	combined = malloc(*toml_len + tb->len + 1);
	if (!combined) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(combined, *toml_buf, prefix_len);
	memcpy(combined + prefix_len, tb->buf, tb->len);
	memcpy(combined + prefix_len + tb->len, after_line, suffix_len + 1);
	free(*toml_buf);
	*toml_buf = combined;
	*toml_len += tb->len;
out:
	return ret;
}

static int finalize_recipe(struct nix_extract_ctx *ctx)
{
	int ret = 0;
	struct rime_recipe *recipe = ctx->recipe;
	char bin_buf[256];
	bool from_meta;
	int n;

	if (!recipe->package.name) {
		recipe->package.name = strdup("unnamed-nix-pkg");
		if (!recipe->package.name) {
			ret = -ENOMEM;
			goto out;
		}
		ret = todo_add(&ctx->todos, "set [package].name");
		if (ret != 0)
			goto out;
	}
	if (!recipe->package.upstream_version) {
		recipe->package.upstream_version = strdup("0.0.0");
		if (!recipe->package.upstream_version) {
			ret = -ENOMEM;
			goto out;
		}
		ret = todo_add(&ctx->todos, "set [package].upstream_version");
		if (ret != 0)
			goto out;
	}

	recipe->source.importer = strdup("nixpkgs");
	if (!recipe->source.importer) {
		ret = -ENOMEM;
		goto out;
	}

	if (ctx->has_cargo_builder)
		recipe->u.cli.build.preset = RIME_BUILD_CARGO;
	else if (ctx->has_cmake_dep)
		recipe->u.cli.build.preset = RIME_BUILD_CMAKE;
	else if (ctx->has_meson_dep)
		recipe->u.cli.build.preset = RIME_BUILD_MESON;
	else
		recipe->u.cli.build.preset = RIME_BUILD_MAKE;

	from_meta = ctx->main_program && is_safe_component(ctx->main_program,
							    false);
	n = snprintf(bin_buf, sizeof(bin_buf), "bin/%s",
		     from_meta ? ctx->main_program : recipe->package.name);
	if (n < 0 || (size_t)n >= sizeof(bin_buf)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	ret = rime_str_list_push(&recipe->u.cli.outputs.bins, bin_buf);
	if (ret != 0)
		goto out;

	if (!from_meta)
		ret = todo_add(&ctx->todos,
			       "guessed outputs.bins = [\"%s\"]; verify actual binary name",
			       bin_buf);
	if (ret == 0 && ctx->is_flake)
		ret = todo_add(&ctx->todos,
			       "flake.nix detected; verify package outputs and inputs");
out:
	return ret;
}

static int emit_toml(struct nix_extract_ctx *ctx, char **out_toml,
		     size_t *out_len, char *err, size_t err_cap)
{
	int ret = 0;
	char *toml_buf = NULL;
	size_t toml_len = 0;
	char *combined;
	struct rime_recipe check;

	ret = rime_recipe_serialize(ctx->recipe, &toml_buf, &toml_len, err,
				    err_cap);
	if (ret != 0)
		goto out;

	ret = insert_source_todos(&toml_buf, &toml_len, &ctx->src_todos);
	if (ret != 0)
		goto out;

	if (ctx->todos.len > 0) {
		combined = malloc(toml_len + ctx->todos.len + 2);
		if (!combined) {
			ret = -ENOMEM;
			goto out;
		}
		memcpy(combined, toml_buf, toml_len);
		combined[toml_len] = '\n';
		memcpy(combined + toml_len + 1, ctx->todos.buf,
		       ctx->todos.len);
		combined[toml_len + 1 + ctx->todos.len] = '\0';
		free(toml_buf);
		toml_buf = combined;
		toml_len += 1 + ctx->todos.len;
	}

	/* never hand out a draft the strict recipe parser would reject */
	ret = rime_recipe_load_string(toml_buf, &check, err, err_cap);
	if (ret != 0)
		goto out;
	rime_recipe_free(&check);

	*out_toml = toml_buf;
	if (out_len)
		*out_len = toml_len;
	toml_buf = NULL;
out:
	free(toml_buf);
	return ret;
}

static int import_tree_do(struct nix_extract_ctx *ctx, TSNode root,
			  const char *path, char **out_toml, size_t *out_len,
			  char *err, size_t err_cap)
{
	int ret = 0;
	TSNode expr;
	TSNode drv_node = {0};
	int drv_count = 0;

	count_derivations(root, ctx->src, &drv_count);

	expr = unwrap_collect(ctx, ts_node_named_child_count(root) > 0 ?
				   ts_node_named_child(root, 0) : root,
			      false);

	if (node_is_attrset(expr) && root_is_flake(expr, ctx->src)) {
		ctx->is_flake = true;
		ret = select_flake_pkg(ctx, expr, &drv_node);
		if (ret != 0)
			goto out;
	} else {
		drv_node = expr;
	}

	if (node_is(drv_node, "apply_expression")) {
		ret = load_derivation(ctx, drv_node);
	} else {
		ctx->src_blocked = true;
		ret = todo_add(&ctx->src_todos,
			       "could not locate a top-level derivation call; nothing was imported");
	}
	if (ret != 0)
		goto out;

	if (drv_count > 1) {
		ret = todo_add(&ctx->todos,
			       "multiple derivations in file; scoped to top-level result derivation");
		if (ret != 0)
			goto out;
	}

	ret = resolve_source(ctx);
	if (ret != 0)
		goto out;

	ret = finalize_recipe(ctx);
	if (ret != 0)
		goto out;

	ctx->recipe->source.origin_ref = strdup(path);
	if (!ctx->recipe->source.origin_ref) {
		ret = -ENOMEM;
		goto out;
	}

	ret = emit_toml(ctx, out_toml, out_len, err, err_cap);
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
	struct rime_recipe recipe;
	struct nix_extract_ctx *ctx = NULL;

	if (err && err_cap > 0)
		err[0] = '\0';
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

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		ret = -ENOMEM;
		goto out_tree;
	}

	rime_recipe_init(&recipe, RIME_RECIPE_CLI);
	recipe.package.revision = 1;
	ctx->recipe = &recipe;
	ctx->src = nix_src;

	ret = import_tree_do(ctx, root, path, out_toml, out_len, err,
			     err_cap);
	if (ret != 0 && err && err_cap > 0 && err[0] == '\0')
		set_err(err, err_cap, "failed to import %s: %s", path,
			strerror(-ret));

	free(ctx->fetcher_name);
	free(ctx->main_program);
	free(ctx->src_todos.buf);
	free(ctx->todos.buf);
	free(ctx);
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
