 #include "cask/cask.h"
#include "cask/extract.h"
#include "cask/plist.h"
#include "core/fs.h"
#include "core/proc.h"
#include "db/db.h"
#include "fetch/fetch.h"
#include "recipe/recipe.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

struct cask_bin_backup {
	char link_path[PATH_MAX];
	char backup_path[PATH_MAX];
	bool had_existing;
};

struct cask_bin_backup_list {
	struct cask_bin_backup *items;
	size_t count;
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

static bool is_ver_delim(unsigned char c)
{
	return c == '.' || c == '-' || c == '_' || c == '+';
}

static int cmp_digit_runs(const char *a, size_t alen,
			  const char *b, size_t blen)
{
	int cmp = 0;

	while (alen > 0 && *a == '0') {
		a++;
		alen--;
	}
	while (blen > 0 && *b == '0') {
		b++;
		blen--;
	}

	if (alen < blen) {
		cmp = -1;
	} else if (alen > blen) {
		cmp = 1;
	} else if (alen > 0) {
		int m = memcmp(a, b, alen);

		cmp = (m < 0) ? -1 : ((m > 0) ? 1 : 0);
	}

	return cmp;
}

static int cmp_alpha_runs(const char *a, size_t alen,
			  const char *b, size_t blen)
{
	int cmp = 0;
	size_t min_len = alen < blen ? alen : blen;
	int m = memcmp(a, b, min_len);

	if (m < 0)
		cmp = -1;
	else if (m > 0)
		cmp = 1;
	else if (alen < blen)
		cmp = -1;
	else if (alen > blen)
		cmp = 1;

	return cmp;
}

static bool rest_is_all_zero(const char *p)
{
	bool zero = true;

	while (*p != '\0') {
		if (!is_ver_delim((unsigned char)*p) && *p != '0') {
			zero = false;
			break;
		}
		p++;
	}

	return zero;
}

static bool next_ver_token(const char **p, const char **tok, size_t *len,
			   bool *is_num, char *preceding_delim)
{
	bool has = false;
	const char *s = *p;
	char delim = '\0';

	while (*s != '\0' && is_ver_delim((unsigned char)*s)) {
		delim = *s;
		s++;
	}

	if (*s == '\0') {
		*p = s;
		goto out;
	}

	*tok = s;
	if (isdigit((unsigned char)*s)) {
		*is_num = true;
		while (*s != '\0' && isdigit((unsigned char)*s))
			s++;
	} else {
		*is_num = false;
		while (*s != '\0' && !is_ver_delim((unsigned char)*s) &&
		       !isdigit((unsigned char)*s))
			s++;
	}

	*len = (size_t)(s - *tok);
	*preceding_delim = delim;
	*p = s;
	has = true;
out:
	return has;
}

int rime_version_cmp(const char *a, const char *b)
{
	int cmp = 0;
	const char *pa = a;
	const char *pb = b;

	if (!a && !b)
		goto out;
	if (!a) {
		cmp = -1;
		goto out;
	}
	if (!b) {
		cmp = 1;
		goto out;
	}

	for (;;) {
		const char *ta = NULL;
		const char *tb = NULL;
		size_t la = 0;
		size_t lb = 0;
		bool na = false;
		bool nb = false;
		char da = '\0';
		char db = '\0';
		bool ha = next_ver_token(&pa, &ta, &la, &na, &da);
		bool hb = next_ver_token(&pb, &tb, &lb, &nb, &db);

		if (!ha && !hb)
			break;
		if (!ha) {
			if (rest_is_all_zero(tb))
				cmp = 0;
			else if (db == '-' && !nb)
				cmp = 1;
			else
				cmp = -1;
			break;
		}
		if (!hb) {
			if (rest_is_all_zero(ta))
				cmp = 0;
			else if (da == '-' && !na)
				cmp = -1;
			else
				cmp = 1;
			break;
		}

		if (na && nb) {
			cmp = cmp_digit_runs(ta, la, tb, lb);
		} else if (na != nb) {
			cmp = na ? 1 : -1;
		} else {
			cmp = cmp_alpha_runs(ta, la, tb, lb);
		}

		if (cmp != 0)
			break;
	}
out:
	return cmp;
}

static bool has_ctrl_chars(const char *s)
{
	bool bad = false;
	const unsigned char *p;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		if (*p < 0x20 || *p == 0x7f) {
			bad = true;
			break;
		}
	}

	return bad;
}

static bool has_non_ascii_bytes(const char *s)
{
	bool bad = false;
	const unsigned char *p;

	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		if (*p >= 0x80) {
			bad = true;
			break;
		}
	}

	return bad;
}

static int resolve_home_dir(char *dst, size_t cap)
{
	int ret = 0;
	const char *home = getenv("HOME");
	struct passwd *pw;
	size_t len;
	const char *src;

	if (home && home[0] == '/') {
		src = home;
	} else {
		pw = getpwuid(getuid());
		if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') {
			ret = -ENOENT;
			goto out;
		}
		src = pw->pw_dir;
	}

	len = strlen(src);
	while (len > 1 && src[len - 1] == '/')
		len--;

	if (len >= cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	memcpy(dst, src, len);
	dst[len] = '\0';
out:
	return ret;
}

static bool path_has_dot_segments(const char *p)
{
	bool bad = false;
	const char *seg = p;

	if (seg[0] == '/')
		seg++;

	while (*seg != '\0') {
		const char *slash = strchr(seg, '/');
		size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);

		if ((slen == 1 && seg[0] == '.') ||
		    (slen == 2 && seg[0] == '.' && seg[1] == '.')) {
			bad = true;
			break;
		}
		if (!slash)
			break;
		seg = slash + 1;
	}

	return bad;
}

static bool is_under_prefix(const char *path, const char *prefix)
{
	bool inside = false;
	size_t plen;

	if (!path || !prefix || prefix[0] == '\0')
		goto out;

	plen = strlen(prefix);
	if (strcasecmp(prefix, "/") == 0) {
		inside = (path[0] == '/');
	} else if (strncasecmp(path, prefix, plen) == 0 &&
		   (path[plen] == '\0' || path[plen] == '/')) {
		inside = true;
	}
out:
	return inside;
}

static int canonicalize_with_deepest_ancestor(const char *path,
					      char *out_canon, size_t out_cap,
					      char *err, size_t err_cap)
{
	int ret = 0;
	char anc[PATH_MAX];
	char real_anc[PATH_MAX];
	size_t path_len;
	int n;

	if (!path || path[0] != '/' || !out_canon || out_cap == 0) {
		ret = -EINVAL;
		goto out;
	}

	path_len = strlen(path);
	if (path_len >= sizeof(anc)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	strcpy(anc, path);

	for (;;) {
		struct stat st;
		size_t anc_len;
		const char *suffix;
		char *slash;
		int rp_err;

		if (realpath(anc, real_anc)) {
			anc_len = strlen(anc);
			suffix = (strcasecmp(anc, "/") == 0 && path_len > 1) ?
				 path : (path + anc_len);
			if (strcasecmp(real_anc, "/") == 0)
				n = snprintf(out_canon, out_cap, "%s",
					     suffix[0] ? suffix : "/");
			else
				n = snprintf(out_canon, out_cap, "%s%s",
					     real_anc, suffix);
			if (n < 0 || (size_t)n >= out_cap)
				ret = -ENAMETOOLONG;
			break;
		}

		rp_err = errno;
		if (rp_err != ENOENT && rp_err != ENOTDIR) {
			ret = -rp_err;
			set_err(err, err_cap,
				"cannot resolve path '%s': %s",
				path, strerror(-ret));
			break;
		}

		if (lstat(anc, &st) == 0 && S_ISLNK(st.st_mode)) {
			set_err(err, err_cap,
				"refusing dangling symlink in path '%s'",
				path);
			ret = -EPERM;
			break;
		}

		slash = strrchr(anc, '/');
		if (!slash) {
			ret = -EINVAL;
			break;
		}
		if (slash == anc) {
			if (anc[1] == '\0') {
				ret = -ENOENT;
				break;
			}
			anc[1] = '\0';
		} else {
			*slash = '\0';
		}
	}
out:
	return ret;
}

static void canonicalize_best_effort(const char *path, char *out, size_t cap)
{
	if (!path || path[0] == '\0') {
		if (cap > 0)
			out[0] = '\0';
		goto out;
	}
	if (canonicalize_with_deepest_ancestor(path, out, cap, NULL, 0) < 0) {
		if (strlen(path) < cap)
			strcpy(out, path);
		else if (cap > 0)
			out[0] = '\0';
	}
out:
	return;
}

static bool is_allowed_library_subpath(const char *lib_path)
{
	static const char *const allowed_subs[] = {
		"/Library/Application Support/",
		"/Library/Caches/",
		"/Library/Preferences/",
		"/Library/Logs/",
		"/Library/LaunchAgents/",
		"/Library/LaunchDaemons/",
		"/Library/PrivilegedHelperTools/",
		"/Library/PreferencePanes/",
		"/Library/Screen Savers/",
		"/Library/QuickLook/",
		"/Library/Audio/Plug-Ins/",
		"/Library/Internet Plug-Ins/",
		NULL
	};
	bool allowed = false;
	size_t i;

	for (i = 0; allowed_subs[i]; i++) {
		size_t plen = strlen(allowed_subs[i]);

		if (strncasecmp(lib_path, allowed_subs[i], plen) == 0) {
			const char *tail = lib_path + plen;

			if (tail[0] == '\0')
				break;
			if (strcasecmp(tail, "Apple") == 0 ||
			    strncasecmp(tail, "Apple/", 6) == 0 ||
			    strncasecmp(tail, "com.apple.", 10) == 0)
				break;
			allowed = true;
			break;
		}
	}

	return allowed;
}

static bool is_allowed_home_library_subpath(const char *rel)
{
	static const char *const allowed_subs[] = {
		"Library/Application Support/",
		"Library/Caches/",
		"Library/Preferences/",
		"Library/Logs/",
		"Library/Containers/",
		"Library/Group Containers/",
		"Library/Saved Application State/",
		"Library/LaunchAgents/",
		"Library/WebKit/",
		"Library/HTTPStorages/",
		"Library/Cookies/",
		"Library/Application Scripts/",
		"Library/PreferencePanes/",
		"Library/Screen Savers/",
		"Library/QuickLook/",
		"Library/Internet Plug-Ins/",
		"Library/Audio/Plug-Ins/Components/",
		"Library/Audio/Plug-Ins/VST/",
		"Library/Audio/Plug-Ins/VST3/",
		"Library/Audio/Plug-Ins/HAL/",
		"Library/SyncedPreferences/",
		"Library/SplashBoard/Snapshots/",
		NULL
	};
	bool allowed = false;
	size_t i;

	for (i = 0; allowed_subs[i]; i++) {
		size_t plen = strlen(allowed_subs[i]);

		if (strncasecmp(rel, allowed_subs[i], plen) == 0) {
			const char *tail = rel + plen;

			if (tail[0] == '\0')
				break;
			if (strcasecmp(tail, "Apple") == 0 ||
			    strncasecmp(tail, "Apple/", 6) == 0 ||
			    strncasecmp(tail, "com.apple.", 10) == 0)
				break;
			if (strcasecmp(allowed_subs[i],
				   "Library/Preferences/") == 0) {
				if (strcasecmp(tail, "ByHost") == 0)
					break;
				if (strncasecmp(tail, "ByHost/", 7) == 0) {
					const char *bh = tail + 7;

					if (bh[0] == '\0' ||
					    strcasecmp(bh, "Apple") == 0 ||
					    strncasecmp(bh, "Apple/", 6) == 0 ||
					    strncasecmp(bh, "com.apple.", 10) == 0)
						break;
				}
			}
			if (strcasecmp(allowed_subs[i],
				   "Library/Application Support/") == 0) {
				if (is_under_prefix(tail, "AddressBook") ||
				    is_under_prefix(tail, "CallHistoryDB") ||
				    is_under_prefix(tail, "CloudDocs") ||
				    is_under_prefix(tail, "CrashReporter") ||
				    is_under_prefix(tail, "Dock") ||
				    is_under_prefix(tail, "FileProvider") ||
				    is_under_prefix(tail, "Knowledge") ||
				    is_under_prefix(tail, "MobileSync") ||
				    is_under_prefix(tail, "SyncServices"))
					break;
			}
			if (strcasecmp(allowed_subs[i],
				   "Library/Cookies/") == 0 &&
			    strcasecmp(tail, "Cookies.binarycookies") == 0)
				break;
			allowed = true;
			break;
		}
	}

	return allowed;
}

static bool is_protected_home_rel(const char *rel, const char *canon,
				  const char *real_apps_dir)
{
	static const char *const user_data_trees[] = {
		"Desktop", "Documents", "Downloads", "Movies",
		"Music", "Pictures", "Public", "Sites", NULL
	};
	static const char *const sensitive_dot_trees[] = {
		".ssh", ".gnupg", ".aws", ".azure", ".kube", ".docker",
		".password-store", ".Trash", ".lldb", ".cups", ".MacOSX",
		".zsh_sessions", ".zsh_history", ".bash_history", ".sh_history",
		".lesshst", ".python_history", ".node_repl_history",
		".zshrc", ".zshenv", ".zprofile", ".zlogin", ".zlogout",
		".bashrc", ".bash_profile", ".bash_login", ".bash_logout",
		".profile", ".netrc", ".git-credentials", ".gitconfig",
		".npmrc", ".pypirc", ".gemrc", ".CFUserTextEncoding",
		".DS_Store", ".local/rime", ".local/bin", ".local/lib",
		".local/include", ".local/share/Trash",
		".cargo/credentials", ".cargo/credentials.toml", NULL
	};
	static const char *const sensitive_dot_exact[] = {
		".config", ".cache", ".local", ".local/share",
		".local/state", ".cargo", ".rustup", ".pyenv",
		".nvm", ".rbenv", ".conda", ".m2", ".gradle", NULL
	};
	bool prot = false;
	size_t i;

	if (!rel || rel[0] == '\0') {
		prot = true;
		goto out;
	}

	/* Refuse every direct non-dot child of HOME */
	if (strchr(rel, '/') == NULL && rel[0] != '.') {
		prot = true;
		goto out;
	}

	for (i = 0; user_data_trees[i]; i++) {
		if (is_under_prefix(rel, user_data_trees[i])) {
			prot = true;
			goto out;
		}
	}

	for (i = 0; sensitive_dot_trees[i]; i++) {
		if (is_under_prefix(rel, sensitive_dot_trees[i])) {
			prot = true;
			goto out;
		}
	}

	for (i = 0; sensitive_dot_exact[i]; i++) {
		if (strcasecmp(rel, sensitive_dot_exact[i]) == 0) {
			prot = true;
			goto out;
		}
	}

	if (is_under_prefix(rel, "Library")) {
		if (!is_allowed_home_library_subpath(rel))
			prot = true;
		goto out;
	}

	if (is_under_prefix(rel, "Applications")) {
		const char *tail = rel + strlen("Applications");

		if (tail[0] != '/') {
			prot = true;
			goto out;
		}
		tail++;
		if (tail[0] == '\0' ||
		    is_under_prefix(tail, "Utilities") ||
		    is_under_prefix(tail, "Safari.app") ||
		    is_under_prefix(tail, "App Store.app") ||
		    is_under_prefix(tail, "System Settings.app") ||
		    strcasecmp(tail, "Apple") == 0 ||
		    strncasecmp(tail, "Apple/", 6) == 0 ||
		    strncasecmp(tail, "com.apple.", 10) == 0)
			prot = true;
		goto out;
	}

	/*
	 * Reject any other non-dot path inside HOME unless it lives under
	 * apps_dir (when apps_dir itself is inside HOME).
	 */
	if (rel[0] != '.' &&
	    (!real_apps_dir || real_apps_dir[0] == '\0' ||
	     !is_under_prefix(canon, real_apps_dir) ||
	     strcasecmp(canon, real_apps_dir) == 0))
		prot = true;
out:
	return prot;
}

static bool is_protected_canonical_path(const char *canon,
					const char *real_home,
					const struct rime_paths *paths)
{
	static const char *const sys_trees[] = {
		"/System", "/bin", "/sbin", "/usr", "/etc", "/private/etc",
		"/var", "/private/var", "/opt", "/dev", "/cores",
		"/Network", "/Volumes", NULL
	};
	static const char *const app_protected[] = {
		"/Applications/Utilities", "/Applications/Safari.app",
		"/Applications/App Store.app",
		"/Applications/System Settings.app", NULL
	};
	char real_prefix[PATH_MAX] = { 0 };
	char real_apps_dir[PATH_MAX] = { 0 };
	char real_store_dir[PATH_MAX] = { 0 };
	char real_var_dir[PATH_MAX] = { 0 };
	char real_bin_dir[PATH_MAX] = { 0 };
	char real_cache_dir[PATH_MAX] = { 0 };
	bool prot = false;
	bool in_test_tmp_root = false;
	size_t i;

	if (!canon || canon[0] != '/') {
		prot = true;
		goto out;
	}

	if (paths) {
		canonicalize_best_effort(paths->prefix, real_prefix,
					 sizeof(real_prefix));
		canonicalize_best_effort(paths->apps_dir, real_apps_dir,
					 sizeof(real_apps_dir));
		canonicalize_best_effort(paths->store_dir, real_store_dir,
					 sizeof(real_store_dir));
		canonicalize_best_effort(paths->var_dir, real_var_dir,
					 sizeof(real_var_dir));
		canonicalize_best_effort(paths->bin_dir, real_bin_dir,
					 sizeof(real_bin_dir));
		canonicalize_best_effort(paths->cache_dir, real_cache_dir,
					 sizeof(real_cache_dir));
	}

	if (strcasecmp(canon, "/") == 0 ||
	    strcasecmp(canon, "/private") == 0 ||
	    strcasecmp(canon, "/tmp") == 0 ||
	    strcasecmp(canon, "/private/tmp") == 0 ||
	    strcasecmp(canon, "/Applications") == 0 ||
	    strcasecmp(canon, "/Library") == 0 ||
	    strcasecmp(canon, "/Users") == 0) {
		prot = true;
		goto out;
	}

	for (i = 0; sys_trees[i]; i++) {
		if (is_under_prefix(canon, sys_trees[i])) {
			prot = true;
			goto out;
		}
	}

	if (real_home && real_home[0] != '\0' &&
	    is_under_prefix(real_home, "/private/tmp") &&
	    is_under_prefix(canon, real_home) &&
	    strcasecmp(canon, real_home) != 0)
		in_test_tmp_root = true;
	if (real_apps_dir[0] != '\0' &&
	    is_under_prefix(real_apps_dir, "/private/tmp") &&
	    is_under_prefix(canon, real_apps_dir) &&
	    strcasecmp(canon, real_apps_dir) != 0)
		in_test_tmp_root = true;
	if (real_prefix[0] != '\0' &&
	    is_under_prefix(real_prefix, "/private/tmp") &&
	    is_under_prefix(canon, real_prefix) &&
	    strcasecmp(canon, real_prefix) != 0)
		in_test_tmp_root = true;

	if (is_under_prefix(canon, "/tmp") ||
	    (is_under_prefix(canon, "/private") && !in_test_tmp_root)) {
		prot = true;
		goto out;
	}

	if (is_under_prefix(canon, "/Users")) {
		bool my_home = real_home && real_home[0] != '\0' &&
			       is_under_prefix(real_home, "/Users") &&
			       is_under_prefix(canon, real_home) &&
			       strcasecmp(canon, real_home) != 0;

		if (!my_home) {
			prot = true;
			goto out;
		}
	}

	for (i = 0; app_protected[i]; i++) {
		if (is_under_prefix(canon, app_protected[i])) {
			prot = true;
			goto out;
		}
	}

	if (is_under_prefix(canon, "/Library") &&
	    !is_allowed_library_subpath(canon)) {
		prot = true;
		goto out;
	}

	if (real_home && real_home[0] != '\0' &&
	    is_under_prefix(canon, real_home)) {
		const char *rel;

		if (strcasecmp(canon, real_home) == 0 ||
		    strcasecmp(real_home, "/") == 0) {
			prot = true;
			goto out;
		}
		rel = canon + strlen(real_home) + 1;
		if (is_protected_home_rel(rel, canon, real_apps_dir)) {
			prot = true;
			goto out;
		}
	}

	if (paths) {
		if (strcasecmp(canon, real_prefix) == 0 ||
		    strcasecmp(canon, real_apps_dir) == 0 ||
		    is_under_prefix(canon, real_store_dir) ||
		    is_under_prefix(canon, real_var_dir) ||
		    is_under_prefix(canon, real_bin_dir) ||
		    is_under_prefix(canon, real_cache_dir)) {
			prot = true;
			goto out;
		}
	}
out:
	return prot;
}

static int validate_zap_or_delete_path(const struct rime_paths *paths,
				       const char *raw_path, bool is_zap,
				       char *out_resolved, size_t out_cap,
				       char *err, size_t err_cap)
{
	int ret = 0;
	char home[PATH_MAX] = { 0 };
	char real_home[PATH_MAX] = { 0 };
	char real_apps_dir[PATH_MAX] = { 0 };
	char real_prefix[PATH_MAX] = { 0 };
	char buf[PATH_MAX];
	char parent[PATH_MAX];
	char canon_parent[PATH_MAX];
	char canon[PATH_MAX];
	char *slash;
	const char *leaf;
	size_t len;
	bool from_home = false;
	const char *kind = is_zap ? "zap" : "delete";
	int n;

	if (out_resolved && out_cap > 0)
		out_resolved[0] = '\0';

	if (!paths || !raw_path || raw_path[0] == '\0' ||
	    has_ctrl_chars(raw_path) || strstr(raw_path, "//") != NULL) {
		set_err(err, err_cap, "invalid %s path", kind);
		ret = -EINVAL;
		goto out;
	}
	if (has_non_ascii_bytes(raw_path)) {
		set_err(err, err_cap,
			"non-ASCII bytes are disallowed in %s paths for filesystem safety: '%s'",
			kind, raw_path);
		ret = -EPERM;
		goto out;
	}

	if (strpbrk(raw_path, "*?[") != NULL) {
		set_err(err, err_cap,
			"wildcard characters are disallowed in %s path '%s'",
			kind, raw_path);
		ret = -EINVAL;
		goto out;
	}

	if (strncasecmp(raw_path, "~/", 2) == 0) {
		from_home = true;
		ret = resolve_home_dir(home, sizeof(home));
		if (ret < 0) {
			set_err(err, err_cap,
				"cannot resolve HOME for %s path '%s'",
				kind, raw_path);
			goto out;
		}
		if (raw_path[2] == '\0') {
			set_err(err, err_cap,
				"refusing bare home directory in %s", kind);
			ret = -EPERM;
			goto out;
		}
		if (strcasecmp(home, "/") == 0)
			n = snprintf(buf, sizeof(buf), "/%s", raw_path + 2);
		else
			n = snprintf(buf, sizeof(buf), "%s/%s",
				     home, raw_path + 2);
		if (n < 0 || (size_t)n >= sizeof(buf)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
	} else if (raw_path[0] == '/') {
		(void)resolve_home_dir(home, sizeof(home));
		if (strlen(raw_path) >= sizeof(buf)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(buf, raw_path);
	} else {
		set_err(err, err_cap,
			"%s path '%s' must start with ~/ or /", kind, raw_path);
		ret = -EINVAL;
		goto out;
	}

	if (path_has_dot_segments(buf)) {
		set_err(err, err_cap,
			"%s path '%s' must not contain . or .. segments",
			kind, raw_path);
		ret = -EPERM;
		goto out;
	}

	len = strlen(buf);
	while (len > 1 && buf[len - 1] == '/') {
		buf[len - 1] = '\0';
		len--;
	}

	if (strcasecmp(buf, "/") == 0) {
		set_err(err, err_cap, "refusing root %s path '%s'",
			kind, raw_path);
		ret = -EPERM;
		goto out;
	}

	strcpy(parent, buf);
	slash = strrchr(parent, '/');
	if (!slash || slash[1] == '\0') {
		set_err(err, err_cap, "invalid %s path '%s'", kind, raw_path);
		ret = -EINVAL;
		goto out;
	}
	leaf = slash + 1;
	if (slash == parent)
		parent[1] = '\0';
	else
		*slash = '\0';

	canonicalize_best_effort(home, real_home, sizeof(real_home));
	canonicalize_best_effort(paths->apps_dir, real_apps_dir,
				 sizeof(real_apps_dir));
	canonicalize_best_effort(paths->prefix, real_prefix,
				 sizeof(real_prefix));

	/*
	 * Canonicalize only the parent directory so a symlink leaf is never
	 * followed to its target; lstat-safe rime_fs_rm_rf() will unlink the
	 * symlink itself.
	 */
	ret = canonicalize_with_deepest_ancestor(parent, canon_parent,
						 sizeof(canon_parent),
						 err, err_cap);
	if (ret < 0)
		goto out;

	if (strcasecmp(canon_parent, "/") == 0)
		n = snprintf(canon, sizeof(canon), "/%s", leaf);
	else
		n = snprintf(canon, sizeof(canon), "%s/%s",
			     canon_parent, leaf);
	if (n < 0 || (size_t)n >= sizeof(canon)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (from_home) {
		if (!is_under_prefix(canon_parent, real_home) ||
		    !is_under_prefix(canon, real_home) ||
		    strcasecmp(canon, real_home) == 0) {
			set_err(err, err_cap,
				"unsafe symlink traversal in %s path '%s' (escapes HOME)",
				kind, raw_path);
			ret = -EPERM;
			goto out;
		}
	} else if (is_under_prefix(buf, paths->apps_dir)) {
		if (!is_under_prefix(canon_parent, real_apps_dir) ||
		    !is_under_prefix(canon, real_apps_dir) ||
		    strcasecmp(canon, real_apps_dir) == 0) {
			set_err(err, err_cap,
				"unsafe symlink traversal in %s path '%s' (escapes '%s')",
				kind, raw_path, paths->apps_dir);
			ret = -EPERM;
			goto out;
		}
	} else if (is_under_prefix(buf, paths->prefix)) {
		if (!is_under_prefix(canon_parent, real_prefix) ||
		    !is_under_prefix(canon, real_prefix) ||
		    strcasecmp(canon, real_prefix) == 0) {
			set_err(err, err_cap,
				"unsafe symlink traversal in %s path '%s' (escapes '%s')",
				kind, raw_path, paths->prefix);
			ret = -EPERM;
			goto out;
		}
	}

	if (is_protected_canonical_path(canon, real_home, paths)) {
		set_err(err, err_cap,
			"refusing protected %s path '%s'", kind, raw_path);
		ret = -EPERM;
		goto out;
	}

	if (paths->scope == RIME_SCOPE_USER) {
		bool allowed = (from_home &&
				is_under_prefix(canon_parent, real_home) &&
				is_under_prefix(canon, real_home)) ||
			       (is_under_prefix(canon_parent, real_apps_dir) &&
				is_under_prefix(canon, real_apps_dir)) ||
			       (is_under_prefix(canon_parent, real_prefix) &&
				is_under_prefix(canon, real_prefix));
		if (!allowed) {
			set_err(err, err_cap,
				"%s path '%s' is outside user scope",
				kind, raw_path);
			ret = -EPERM;
			goto out;
		}
	}

	if (out_resolved) {
		if (strlen(canon) >= out_cap) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(out_resolved, canon);
	}
out:
	return ret;
}

int rime_cask_resolve_pkgutil_path(const char *volume,
				   const char *install_location,
				   const char *rel_file,
				   const char *root_override,
				   char *out_path, size_t out_cap,
				   char *err, size_t err_cap)
{
	int ret = 0;
	char clean_loc[PATH_MAX] = { 0 };
	char clean_rel[PATH_MAX] = { 0 };
	char root_dir[PATH_MAX];
	char real_root[PATH_MAX];
	char base_dir[PATH_MAX];
	char rel_combined[PATH_MAX];
	char rel_as_abs[PATH_MAX];
	char joined[PATH_MAX];
	char parent[PATH_MAX];
	char canon_base[PATH_MAX];
	char canon_parent[PATH_MAX];
	char canon_allowed[PATH_MAX];
	char allowed_sub[PATH_MAX];
	char *slash;
	const char *base_name;
	size_t len;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';
	if (out_path && out_cap > 0)
		out_path[0] = '\0';

	if (!rel_file || rel_file[0] == '\0' || !out_path || out_cap == 0) {
		set_err(err, err_cap, "invalid pkgutil path arguments");
		ret = -EINVAL;
		goto out;
	}

	if (!volume || strcmp(volume, "/") != 0) {
		set_err(err, err_cap,
			"untrusted pkgutil volume '%s'",
			volume ? volume : "(null)");
		ret = -EPERM;
		goto out;
	}

	if (has_non_ascii_bytes(rel_file)) {
		set_err(err, err_cap,
			"non-ASCII bytes are disallowed in pkgutil file path '%s' for filesystem safety",
			rel_file);
		ret = -EPERM;
		goto out;
	}

	if (has_ctrl_chars(rel_file) || strpbrk(rel_file, "*?[") != NULL ||
	    rel_file[0] == '/' || strstr(rel_file, "//") != NULL ||
	    path_has_dot_segments(rel_file)) {
		set_err(err, err_cap,
			"unsafe pkgutil file path '%s'", rel_file);
		ret = -EPERM;
		goto out;
	}

	len = strlen(rel_file);
	if (len >= sizeof(clean_rel)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	strcpy(clean_rel, rel_file);
	while (len > 0 && clean_rel[len - 1] == '/') {
		clean_rel[len - 1] = '\0';
		len--;
	}
	if (clean_rel[0] == '\0') {
		set_err(err, err_cap, "empty pkgutil file path");
		ret = -EINVAL;
		goto out;
	}

	if (install_location && install_location[0] != '\0') {
		const char *p = install_location;

		if (has_non_ascii_bytes(p)) {
			set_err(err, err_cap,
				"non-ASCII bytes are disallowed in pkgutil install-location '%s' for filesystem safety",
				p);
			ret = -EPERM;
			goto out;
		}

		if (has_ctrl_chars(p) || strpbrk(p, "*?[") != NULL ||
		    strstr(p, "//") != NULL || path_has_dot_segments(p)) {
			set_err(err, err_cap,
				"unsafe pkgutil install-location '%s'", p);
			ret = -EPERM;
			goto out;
		}
		while (*p == '/')
			p++;
		len = strlen(p);
		if (len >= sizeof(clean_loc)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(clean_loc, p);
		while (len > 0 && clean_loc[len - 1] == '/') {
			clean_loc[len - 1] = '\0';
			len--;
		}
	}

	if (root_override && root_override[0] != '\0') {
		if (root_override[0] != '/') {
			set_err(err, err_cap,
				"pkgutil root_override must be absolute");
			ret = -EINVAL;
			goto out;
		}
		len = strlen(root_override);
		if (len >= sizeof(root_dir)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(root_dir, root_override);
		while (len > 1 && root_dir[len - 1] == '/') {
			root_dir[len - 1] = '\0';
			len--;
		}
		if (!realpath(root_dir, real_root)) {
			ret = -errno;
			set_err(err, err_cap,
				"cannot resolve root_override '%s': %s",
				root_dir, strerror(-ret));
			goto out;
		}
	} else {
		strcpy(root_dir, "/");
		strcpy(real_root, "/");
	}

	if (clean_loc[0] == '\0') {
		if (strlen(root_dir) >= sizeof(base_dir) ||
		    strlen(clean_rel) >= sizeof(rel_combined)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(base_dir, root_dir);
		strcpy(rel_combined, clean_rel);
	} else {
		if (strcmp(root_dir, "/") == 0)
			n = snprintf(base_dir, sizeof(base_dir), "/%s",
				     clean_loc);
		else
			n = snprintf(base_dir, sizeof(base_dir), "%s/%s",
				     root_dir, clean_loc);
		if (n < 0 || (size_t)n >= sizeof(base_dir)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		n = snprintf(rel_combined, sizeof(rel_combined), "%s/%s",
			     clean_loc, clean_rel);
		if (n < 0 || (size_t)n >= sizeof(rel_combined)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
	}

	n = snprintf(rel_as_abs, sizeof(rel_as_abs), "/%s", rel_combined);
	if (n < 0 || (size_t)n >= sizeof(rel_as_abs)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (is_under_prefix(rel_as_abs, "/Applications") &&
	    strcmp(rel_as_abs, "/Applications") != 0 &&
	    !is_under_prefix(rel_as_abs, "/Applications/Utilities") &&
	    !is_under_prefix(rel_as_abs, "/Applications/Safari.app") &&
	    !is_under_prefix(rel_as_abs, "/Applications/App Store.app") &&
	    !is_under_prefix(rel_as_abs, "/Applications/System Settings.app")) {
		n = snprintf(allowed_sub, sizeof(allowed_sub), "%s",
			     strcmp(real_root, "/") == 0 ? "/Applications" :
			     "");
		if (strcmp(real_root, "/") != 0)
			n = snprintf(allowed_sub, sizeof(allowed_sub),
				     "%s/Applications", real_root);
	} else if (is_allowed_library_subpath(rel_as_abs)) {
		if (strcmp(real_root, "/") == 0)
			n = snprintf(allowed_sub, sizeof(allowed_sub),
				     "/Library");
		else
			n = snprintf(allowed_sub, sizeof(allowed_sub),
				     "%s/Library", real_root);
	} else {
		set_err(err, err_cap,
			"untrusted pkgutil target location '%s'", rel_as_abs);
		ret = -EPERM;
		goto out;
	}
	if (n < 0 || (size_t)n >= sizeof(allowed_sub)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	canonicalize_best_effort(allowed_sub, canon_allowed,
				 sizeof(canon_allowed));

	if (strcmp(base_dir, "/") == 0)
		n = snprintf(joined, sizeof(joined), "/%s", clean_rel);
	else
		n = snprintf(joined, sizeof(joined), "%s/%s",
			     base_dir, clean_rel);
	if (n < 0 || (size_t)n >= sizeof(joined)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	strcpy(parent, joined);
	slash = strrchr(parent, '/');
	if (!slash) {
		ret = -EINVAL;
		goto out;
	}
	base_name = slash + 1;
	if (slash == parent)
		parent[1] = '\0';
	else
		*slash = '\0';

	if (clean_loc[0] != '\0') {
		ret = canonicalize_with_deepest_ancestor(base_dir, canon_base,
							 sizeof(canon_base),
							 err, err_cap);
		if (ret < 0)
			goto out;
		if (!is_under_prefix(canon_base, canon_allowed)) {
			set_err(err, err_cap,
				"pkgutil install-location '%s' escapes '%s'",
				base_dir, canon_allowed);
			ret = -EPERM;
			goto out;
		}
	} else {
		strcpy(canon_base, canon_allowed);
	}

	ret = canonicalize_with_deepest_ancestor(parent, canon_parent,
						 sizeof(canon_parent),
						 err, err_cap);
	if (ret < 0)
		goto out;

	if (!is_under_prefix(canon_parent, canon_base) ||
	    !is_under_prefix(canon_parent, canon_allowed)) {
		set_err(err, err_cap,
			"pkgutil path '%s' escapes base '%s'",
			joined, canon_base);
		ret = -EPERM;
		goto out;
	}

	if (strcmp(canon_parent, "/") == 0)
		n = snprintf(out_path, out_cap, "/%s", base_name);
	else
		n = snprintf(out_path, out_cap, "%s/%s",
			     canon_parent, base_name);
	if (n < 0 || (size_t)n >= out_cap) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (!root_override || root_override[0] == '\0') {
		if (is_protected_canonical_path(out_path, NULL, NULL)) {
			set_err(err, err_cap,
				"refusing protected pkgutil path '%s'",
				out_path);
			ret = -EPERM;
			goto out;
		}
	}
out:
	return ret;
}

int rime_cask_validate_zap_path(const struct rime_paths *paths,
				const char *raw_path,
				char *out_resolved, size_t out_cap,
				char *err, size_t err_cap)
{
	if (err && err_cap > 0)
		err[0] = '\0';

	return validate_zap_or_delete_path(paths, raw_path, true,
					   out_resolved, out_cap,
					   err, err_cap);
}

static int validate_app_target_path(const struct rime_paths *paths,
				    const char *target_path,
				    char *err, size_t err_cap)
{
	int ret = 0;
	size_t dir_len;
	const char *rel;
	size_t rlen;

	if (!paths || !target_path || target_path[0] == '\0') {
		set_err(err, err_cap, "invalid app target path");
		ret = -EINVAL;
		goto out;
	}

	dir_len = strlen(paths->apps_dir);
	if (strncmp(target_path, paths->apps_dir, dir_len) != 0 ||
	    target_path[dir_len] != '/') {
		set_err(err, err_cap,
			"app target path '%s' is outside '%s'",
			target_path, paths->apps_dir);
		ret = -EPERM;
		goto out;
	}

	rel = target_path + dir_len + 1;
	rlen = strlen(rel);
	if (rlen < 5 || strchr(rel, '/') != NULL ||
	    strcmp(rel, ".") == 0 || strcmp(rel, "..") == 0 ||
	    strcmp(rel + rlen - 4, ".app") != 0) {
		set_err(err, err_cap,
			"unsafe app target path '%s'", target_path);
		ret = -EPERM;
	}
out:
	return ret;
}

static void bin_backup_list_cleanup_files(struct cask_bin_backup_list *baks)
{
	size_t i;

	if (!baks)
		goto out;

	for (i = 0; i < baks->count; i++) {
		if (baks->items[i].had_existing)
			(void)unlink(baks->items[i].backup_path);
	}
	free(baks->items);
	baks->items = NULL;
	baks->count = 0;
out:
	return;
}

static void bin_backup_list_rollback(struct cask_bin_backup_list *baks)
{
	size_t i;

	if (!baks)
		goto out;

	for (i = baks->count; i > 0; i--) {
		struct cask_bin_backup *b = &baks->items[i - 1];

		(void)unlink(b->link_path);
		if (b->had_existing)
			(void)rename(b->backup_path, b->link_path);
	}
	free(baks->items);
	baks->items = NULL;
	baks->count = 0;
out:
	return;
}

static bool symlink_owned_by_target(const char *link_path,
				    const char *owned_target_path)
{
	bool owned = false;
	char target[PATH_MAX];
	ssize_t rlen;
	size_t olen;

	if (!owned_target_path || owned_target_path[0] == '\0')
		goto out;

	rlen = readlink(link_path, target, sizeof(target) - 1);
	if (rlen <= 0)
		goto out;
	target[rlen] = '\0';

	olen = strlen(owned_target_path);
	if (strncmp(target, owned_target_path, olen) == 0 &&
	    target[olen] == '/') {
		owned = true;
	}
out:
	return owned;
}

static int install_cask_binaries(const struct rime_paths *paths,
				 const char *app_target_path,
				 const char *owned_target_path,
				 const struct rime_str_list *binaries,
				 bool force,
				 struct cask_bin_backup_list *baks,
				 char *err, size_t err_cap)
{
	static unsigned long bak_seq;
	int ret = 0;
	size_t i;

	if (binaries->count == 0)
		goto out;

	ret = rime_fs_mkdir_p(paths->bin_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed creating '%s': %s",
			paths->bin_dir, strerror(-ret));
		goto out;
	}

	baks->items = calloc(binaries->count, sizeof(*baks->items));
	if (!baks->items) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < binaries->count; i++) {
		const char *rel = binaries->items[i];
		const char *slash = strrchr(rel, '/');
		const char *base = slash ? slash + 1 : rel;
		char target[PATH_MAX];
		char link_path[PATH_MAX];
		struct stat st;
		struct cask_bin_backup *b;
		int n;

		if (base[0] == '\0' || strcmp(base, ".") == 0 ||
		    strcmp(base, "..") == 0) {
			set_err(err, err_cap,
				"invalid cask binary basename '%s'", rel);
			ret = -EINVAL;
			goto out_rb;
		}

		ret = rime_fs_validate_contained_symlink(app_target_path, rel,
							 true, err, err_cap);
		if (ret < 0)
			goto out_rb;

		n = snprintf(target, sizeof(target), "%s/%s",
			     app_target_path, rel);
		if (n < 0 || (size_t)n >= sizeof(target)) {
			ret = -ENAMETOOLONG;
			goto out_rb;
		}

		n = snprintf(link_path, sizeof(link_path), "%s/%s",
			     paths->bin_dir, base);
		if (n < 0 || (size_t)n >= sizeof(link_path)) {
			ret = -ENAMETOOLONG;
			goto out_rb;
		}

		b = &baks->items[baks->count];
		strcpy(b->link_path, link_path);

		if (lstat(link_path, &st) == 0) {
			bool self_owned = S_ISLNK(st.st_mode) &&
					  symlink_owned_by_target(
						  link_path, owned_target_path);

			if (!force && !self_owned) {
				set_err(err, err_cap,
					"binary link '%s' already exists (pass --force to overwrite)",
					link_path);
				ret = -EEXIST;
				goto out_rb;
			}
			if (S_ISDIR(st.st_mode)) {
				set_err(err, err_cap,
					"cannot overwrite directory '%s'",
					link_path);
				ret = -EISDIR;
				goto out_rb;
			}

			bak_seq++;
			n = snprintf(b->backup_path, sizeof(b->backup_path),
				     "%s/.rime-bak-%ld-%lu",
				     paths->bin_dir, (long)getpid(), bak_seq);
			if (n < 0 || (size_t)n >= sizeof(b->backup_path)) {
				ret = -ENAMETOOLONG;
				goto out_rb;
			}
			if (rename(link_path, b->backup_path) < 0) {
				ret = -errno;
				set_err(err, err_cap,
					"failed backing up '%s': %s",
					link_path, strerror(-ret));
				goto out_rb;
			}
			b->had_existing = true;
		} else if (errno != ENOENT) {
			ret = -errno;
			goto out_rb;
		}

		baks->count++;
		ret = rime_fs_symlink_atomic(target, link_path);
		if (ret < 0) {
			set_err(err, err_cap,
				"failed symlinking '%s': %s",
				link_path, strerror(-ret));
			goto out_rb;
		}
	}

	goto out;

out_rb:
	bin_backup_list_rollback(baks);
out:
	return ret;
}

static int build_uninstall_rules_for_recipe(const struct rime_paths *paths,
					    const struct rime_recipe *rec,
					    struct rime_db_uninstall_rule **out,
					    size_t *out_count,
					    char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe_cask *c = &rec->u.cask;
	size_t total = c->pkgutil_ids.count + c->delete_paths.count +
		       c->binaries.count + c->zap.count;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t pos = 0;
	size_t i;

	*out = NULL;
	*out_count = 0;

	if (total == 0)
		goto out;

	rules = calloc(total, sizeof(*rules));
	if (!rules) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < c->pkgutil_ids.count; i++) {
		rules[pos].rule_kind = strdup("pkgutil");
		rules[pos].value = strdup(c->pkgutil_ids.items[i]);
		if (!rules[pos].rule_kind || !rules[pos].value) {
			ret = -ENOMEM;
			goto out_err;
		}
		pos++;
	}

	for (i = 0; i < c->delete_paths.count; i++) {
		ret = validate_zap_or_delete_path(paths,
						  c->delete_paths.items[i],
						  false, NULL, 0,
						  err, err_cap);
		if (ret < 0)
			goto out_err;

		rules[pos].rule_kind = strdup("delete");
		rules[pos].value = strdup(c->delete_paths.items[i]);
		if (!rules[pos].rule_kind || !rules[pos].value) {
			ret = -ENOMEM;
			goto out_err;
		}
		pos++;
	}

	for (i = 0; i < c->binaries.count; i++) {
		const char *rel = c->binaries.items[i];
		const char *slash = strrchr(rel, '/');
		const char *base = slash ? slash + 1 : rel;

		rules[pos].rule_kind = strdup("binary");
		rules[pos].value = strdup(base);
		if (!rules[pos].rule_kind || !rules[pos].value) {
			ret = -ENOMEM;
			goto out_err;
		}
		pos++;
	}

	for (i = 0; i < c->zap.count; i++) {
		ret = validate_zap_or_delete_path(paths, c->zap.items[i],
						  true, NULL, 0,
						  err, err_cap);
		if (ret < 0)
			goto out_err;

		rules[pos].rule_kind = strdup("zap");
		rules[pos].value = strdup(c->zap.items[i]);
		if (!rules[pos].rule_kind || !rules[pos].value) {
			ret = -ENOMEM;
			goto out_err;
		}
		pos++;
	}

	*out = rules;
	*out_count = pos;
	goto out;

out_err:
	rime_db_uninstall_rule_list_free(rules, pos);
out:
	return ret;
}

static int compare_plist_newer(const char *short_a, const char *bundle_a,
			       const char *short_b, const char *bundle_b)
{
	int cmp = 0;

	if (short_a && short_b) {
		cmp = rime_version_cmp(short_a, short_b);
		if (cmp != 0)
			goto out;
	}
	if (bundle_a && bundle_b)
		cmp = rime_version_cmp(bundle_a, bundle_b);
out:
	return cmp;
}

static int apply_quarantine_flag(const char *app_path, bool no_quarantine,
				 char *err, size_t err_cap)
{
	int ret = 0;

	if (no_quarantine) {
		if (removexattr(app_path, "com.apple.quarantine",
				XATTR_NOFOLLOW) < 0 &&
		    errno != ENOATTR && errno != ENOTSUP) {
			ret = -errno;
			set_err(err, err_cap,
				"failed removing quarantine xattr: %s",
				strerror(-ret));
		}
	} else {
		char qval[64];
		int n;

		n = snprintf(qval, sizeof(qval), "0081;%08lx;rime;",
			     (unsigned long)time(NULL));
		if (n < 0 || (size_t)n >= sizeof(qval)) {
			ret = -EINVAL;
			goto out;
		}
		if (setxattr(app_path, "com.apple.quarantine", qval,
			     (size_t)n, 0, XATTR_NOFOLLOW) < 0 &&
		    errno != ENOTSUP) {
			ret = -errno;
			set_err(err, err_cap,
				"failed setting quarantine xattr: %s",
				strerror(-ret));
		}
	}
out:
	return ret;
}

static int copy_app_with_ditto(const char *src_app, const char *dst_app,
			       char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_proc_opts opts;
	struct rime_proc_result res = { 0 };
	const char *const argv[] = {
		"/usr/bin/ditto", src_app, dst_app, NULL
	};

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv;
	opts.use_path = false;

	ret = rime_proc_run(&opts, &res);
	if (ret < 0) {
		set_err(err, err_cap, "failed running ditto: %s",
			strerror(-ret));
		goto out;
	}

	if (res.exit_code != 0) {
		set_err(err, err_cap, "ditto failed (%d): %s",
			res.exit_code,
			(res.stderr_buf && res.stderr_buf[0]) ?
			res.stderr_buf : "copy error");
		ret = -EIO;
	}
	rime_proc_result_free(&res);
out:
	return ret;
}

static int format_opposite_db_err(enum rime_scope opp_scope, int db_ret,
				  char *err, size_t err_cap)
{
	struct rime_paths opp_paths;
	const char *path_str = "<opposite-db>";

	if (rime_paths_init(&opp_paths, opp_scope) == 0)
		path_str = opp_paths.db_path;

	set_err(err, err_cap,
		"cannot inspect %s scope database '%s' for Bundle ID conflicts (%s); ensure permissions allow read-only access (or inspect with appropriate privileges)",
		rime_scope_name(opp_scope), path_str, strerror(-db_ret));

	return db_ret;
}

static int install_app_cask_do(const struct rime_paths *paths,
			       const struct rime_recipe *rec,
			       const char *archive_path,
			       const struct rime_cask_stage *stage,
			       bool force, bool no_quarantine,
			       char *err, size_t err_cap)
{
	static unsigned long app_seq;
	int ret = 0;
	struct rime_plist_info staged_plist = { 0 };
	struct rime_plist_info live_plist = { 0 };
	struct rime_db_app opp_conflict = { 0 };
	bool opp_found = false;
	struct rime_db *db = NULL;
	struct rime_db_app same_conflict = { 0 };
	bool same_found = false;
	struct rime_db_app existing_app = { 0 };
	bool existing_found = false;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_rules = 0;
	struct rime_db_uninstall_rule *old_rules = NULL;
	size_t n_old_rules = 0;
	struct rime_db_app new_app;
	const char *art_slash = strrchr(rec->u.cask.artifact, '/');
	const char *app_name = art_slash ? art_slash + 1 : rec->u.cask.artifact;
	char target_path[PATH_MAX];
	char tmp_dest[PATH_MAX];
	char bak_dest[PATH_MAX];
	bool has_tmp_dest = false;
	bool placed_new = false;
	bool has_backup = false;
	struct cask_bin_backup_list bin_baks = { 0 };
	struct stat st;
	bool in_tx = false;
	int n;

	ret = rime_plist_read_app(stage->artifact_path, &staged_plist,
				  err, err_cap);
	if (ret < 0)
		goto out;

	/* Strict symmetric cross-scope CFBundleIdentifier guard */
	ret = rime_db_check_opposite_bundle_id(paths->scope,
						staged_plist.bundle_id,
						&opp_conflict, &opp_found);
	if (ret < 0) {
		ret = format_opposite_db_err(rime_scope_opposite(paths->scope),
					     ret, err, err_cap);
		goto out_free;
	}
	if (opp_found && !force) {
		set_err(err, err_cap,
			"CFBundleIdentifier '%s' is already installed in %s scope as '%s' at '%s' (LaunchServices/Spotlight conflict; pass --force to override)",
			staged_plist.bundle_id,
			rime_scope_name(rime_scope_opposite(paths->scope)),
			opp_conflict.token, opp_conflict.target_path);
		ret = -EEXIST;
		goto out_free;
	}

	ret = rime_paths_ensure_dirs(paths);
	if (ret < 0) {
		set_err(err, err_cap, "failed creating scope dirs: %s",
			strerror(-ret));
		goto out_free;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database '%s': %s",
			paths->db_path, strerror(-ret));
		goto out_free;
	}

	ret = rime_db_find_app_by_bundle_id(db, staged_plist.bundle_id,
					    &same_conflict, &same_found);
	if (ret < 0)
		goto out_free;
	if (same_found && strcmp(same_conflict.token, rec->package.name) != 0 &&
	    !force) {
		set_err(err, err_cap,
			"CFBundleIdentifier '%s' is already managed by '%s' in %s scope (pass --force to override)",
			staged_plist.bundle_id, same_conflict.token,
			rime_scope_name(paths->scope));
		ret = -EEXIST;
		goto out_free;
	}

	n = snprintf(target_path, sizeof(target_path), "%s/%s",
		     paths->apps_dir, app_name);
	if (n < 0 || (size_t)n >= sizeof(target_path)) {
		ret = -ENAMETOOLONG;
		goto out_free;
	}

	ret = validate_app_target_path(paths, target_path, err, err_cap);
	if (ret < 0)
		goto out_free;

	ret = rime_db_get_app(db, rec->package.name, &existing_app,
			      &existing_found);
	if (ret < 0)
		goto out_free;

	if (existing_found) {
		ret = rime_db_get_app_uninstall_rules(db, rec->package.name,
						       &old_rules,
						       &n_old_rules);
		if (ret < 0)
			goto out_free;
	}

	if (existing_found && !force) {
		if (lstat(existing_app.target_path, &st) == 0 &&
		    rime_plist_read_app(existing_app.target_path,
					&live_plist, NULL, 0) == 0) {
			if (compare_plist_newer(live_plist.short_version,
						live_plist.bundle_version,
						staged_plist.short_version,
						staged_plist.bundle_version) > 0) {
				set_err(err, err_cap,
					"refusing downgrade of '%s': on-disk Info.plist (%s/%s) is newer than staged bundle (%s/%s) (pass --force to override)",
					rec->package.name,
					live_plist.short_version ?
					live_plist.short_version : "-",
					live_plist.bundle_version ?
					live_plist.bundle_version : "-",
					staged_plist.short_version ?
					staged_plist.short_version : "-",
					staged_plist.bundle_version ?
					staged_plist.bundle_version : "-");
				ret = -EEXIST;
				goto out_free;
			}
		}

		if (rime_version_cmp(existing_app.upstream_version,
				     rec->package.upstream_version) > 0) {
			set_err(err, err_cap,
				"refusing downgrade of '%s' from %s to %s (pass --force to override)",
				rec->package.name,
				existing_app.upstream_version,
				rec->package.upstream_version);
			ret = -EEXIST;
			goto out_free;
		}
	}

	if (lstat(target_path, &st) == 0) {
		bool same_target = existing_found &&
				   strcmp(existing_app.target_path,
					  target_path) == 0;

		if (!same_target && !force) {
			set_err(err, err_cap,
				"destination '%s' already exists (pass --force to overwrite)",
				target_path);
			ret = -EEXIST;
			goto out_free;
		}
	} else if (errno != ENOENT) {
		ret = -errno;
		goto out_free;
	}

	ret = build_uninstall_rules_for_recipe(paths, rec, &rules, &n_rules,
					       err, err_cap);
	if (ret < 0)
		goto out_free;

	app_seq++;
	n = snprintf(tmp_dest, sizeof(tmp_dest), "%s/.rime-tmp-%ld-%lu.app",
		     paths->apps_dir, (long)getpid(), app_seq);
	if (n < 0 || (size_t)n >= sizeof(tmp_dest)) {
		ret = -ENAMETOOLONG;
		goto out_free;
	}

	ret = copy_app_with_ditto(stage->artifact_path, tmp_dest, err, err_cap);
	if (ret < 0)
		goto out_free;
	has_tmp_dest = true;

	ret = apply_quarantine_flag(tmp_dest, no_quarantine, err, err_cap);
	if (ret < 0)
		goto out_rollback;

	if (lstat(target_path, &st) == 0) {
		n = snprintf(bak_dest, sizeof(bak_dest),
			     "%s/.rime-bak-%ld-%lu.app",
			     paths->apps_dir, (long)getpid(), app_seq);
		if (n < 0 || (size_t)n >= sizeof(bak_dest)) {
			ret = -ENAMETOOLONG;
			goto out_rollback;
		}
		if (rename(target_path, bak_dest) < 0) {
			ret = -errno;
			set_err(err, err_cap, "failed backing up '%s': %s",
				target_path, strerror(-ret));
			goto out_rollback;
		}
		has_backup = true;
	}

	if (rename(tmp_dest, target_path) < 0) {
		ret = -errno;
		set_err(err, err_cap, "failed placing '%s': %s",
			target_path, strerror(-ret));
		goto out_rollback;
	}
	has_tmp_dest = false;
	placed_new = true;

	ret = install_cask_binaries(paths, target_path,
				    existing_found ?
				    existing_app.target_path : NULL,
				    &rec->u.cask.binaries,
				    force, &bin_baks, err, err_cap);
	if (ret < 0)
		goto out_rollback;

	memset(&new_app, 0, sizeof(new_app));
	new_app.token = rec->package.name;
	new_app.install_type = "app";
	new_app.target_path = target_path;
	new_app.bundle_id = staged_plist.bundle_id;
	new_app.upstream_version = rec->package.upstream_version;
	new_app.recorded_bundle_short_version = staged_plist.short_version;
	new_app.recorded_bundle_version = staged_plist.bundle_version;
	new_app.importer = rec->source.importer;
	new_app.origin_ref = rec->source.origin_ref;
	new_app.src_url = rec->source.url;
	new_app.src_sha256 = rec->source.sha256;
	new_app.auto_updates = rec->u.cask.auto_updates;
	new_app.installed_at = (int64_t)time(NULL);

	ret = rime_db_begin(db);
	if (ret < 0) {
		set_err(err, err_cap, "db begin failed: %s", strerror(-ret));
		goto out_rollback;
	}
	in_tx = true;

	if (existing_found) {
		ret = rime_db_delete_app(db, rec->package.name);
		if (ret < 0) {
			set_err(err, err_cap, "db delete failed: %s",
				strerror(-ret));
			goto out_rollback;
		}
	}

	ret = rime_db_insert_app(db, &new_app, rules, n_rules);
	if (ret < 0) {
		set_err(err, err_cap, "db insert failed: %s", strerror(-ret));
		goto out_rollback;
	}

	ret = rime_db_commit(db);
	if (ret < 0) {
		set_err(err, err_cap, "db commit failed: %s", strerror(-ret));
		goto out_rollback;
	}
	in_tx = false;

	/* Post-commit: remove stale binary symlinks and old app path */
	if (existing_found) {
		size_t oi;
		size_t ni;

		for (oi = 0; oi < n_old_rules; oi++) {
			bool kept = false;
			char old_lnk[PATH_MAX];

			if (strcmp(old_rules[oi].rule_kind, "binary") != 0)
				continue;
			for (ni = 0; ni < n_rules; ni++) {
				if (strcmp(rules[ni].rule_kind, "binary") == 0 &&
				    strcmp(rules[ni].value,
					   old_rules[oi].value) == 0) {
					kept = true;
					break;
				}
			}
			if (!kept) {
				snprintf(old_lnk, sizeof(old_lnk), "%s/%s",
					 paths->bin_dir, old_rules[oi].value);
				if (symlink_owned_by_target(
					    old_lnk, existing_app.target_path))
					(void)unlink(old_lnk);
			}
		}

		if (strcmp(existing_app.target_path, target_path) != 0 &&
		    validate_app_target_path(paths, existing_app.target_path,
					     NULL, 0) == 0) {
			(void)rime_fs_rm_rf(existing_app.target_path);
		}
	}

	if (has_backup)
		(void)rime_fs_rm_rf(bak_dest);
	bin_backup_list_cleanup_files(&bin_baks);
	(void)archive_path;
	goto out_free;

out_rollback:
	if (in_tx)
		(void)rime_db_rollback(db);
	bin_backup_list_rollback(&bin_baks);
	if (placed_new)
		(void)rime_fs_rm_rf(target_path);
	if (has_tmp_dest)
		(void)rime_fs_rm_rf(tmp_dest);
	if (has_backup)
		(void)rename(bak_dest, target_path);
out_free:
	rime_db_uninstall_rule_list_free(old_rules, n_old_rules);
	rime_db_uninstall_rule_list_free(rules, n_rules);
	rime_db_app_free(&existing_app);
	rime_db_app_free(&same_conflict);
	rime_db_close(db);
	rime_db_app_free(&opp_conflict);
	rime_plist_info_free(&live_plist);
	rime_plist_info_free(&staged_plist);
out:
	return ret;
}

static int install_pkg_cask_do(const struct rime_paths *paths,
			       const struct rime_recipe *rec,
			       const struct rime_cask_stage *stage,
			       bool force,
			       char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_app existing_app = { 0 };
	bool existing_found = false;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_rules = 0;
	struct rime_db_app new_app;
	struct rime_proc_opts popts;
	struct rime_proc_result pres = { 0 };
	const char *const argv[] = {
		"/usr/sbin/installer", "-pkg", stage->artifact_path,
		"-target", "/", NULL
	};
	const char *target_path = "/Applications";
	bool in_tx = false;

	ret = rime_paths_ensure_dirs(paths);
	if (ret < 0) {
		set_err(err, err_cap, "failed creating scope dirs: %s",
			strerror(-ret));
		goto out;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database '%s': %s",
			paths->db_path, strerror(-ret));
		goto out;
	}

	ret = rime_db_get_app(db, rec->package.name, &existing_app,
			      &existing_found);
	if (ret < 0)
		goto out_free;

	if (existing_found && !force &&
	    rime_version_cmp(existing_app.upstream_version,
			     rec->package.upstream_version) > 0) {
		set_err(err, err_cap,
			"refusing downgrade of '%s' from %s to %s (pass --force to override)",
			rec->package.name,
			existing_app.upstream_version,
			rec->package.upstream_version);
		ret = -EEXIST;
		goto out_free;
	}

	ret = build_uninstall_rules_for_recipe(paths, rec, &rules, &n_rules,
					       err, err_cap);
	if (ret < 0)
		goto out_free;

	memset(&popts, 0, sizeof(popts));
	popts.argv = argv;
	popts.use_path = false;
	ret = rime_proc_run(&popts, &pres);
	if (ret < 0) {
		set_err(err, err_cap, "failed running /usr/sbin/installer: %s",
			strerror(-ret));
		goto out_free;
	}
	if (pres.exit_code != 0) {
		set_err(err, err_cap, "installer failed (%d): %s",
			pres.exit_code,
			(pres.stderr_buf && pres.stderr_buf[0]) ?
			pres.stderr_buf :
			((pres.stdout_buf && pres.stdout_buf[0]) ?
			 pres.stdout_buf : "pkg install failed"));
		ret = -EIO;
		goto out_free;
	}

	if (rec->u.cask.delete_paths.count > 0)
		target_path = rec->u.cask.delete_paths.items[0];

	memset(&new_app, 0, sizeof(new_app));
	new_app.token = rec->package.name;
	new_app.install_type = "pkg";
	new_app.target_path = (char *)target_path;
	new_app.bundle_id = NULL;
	new_app.upstream_version = rec->package.upstream_version;
	new_app.importer = rec->source.importer;
	new_app.origin_ref = rec->source.origin_ref;
	new_app.src_url = rec->source.url;
	new_app.src_sha256 = rec->source.sha256;
	new_app.auto_updates = rec->u.cask.auto_updates;
	new_app.installed_at = (int64_t)time(NULL);

	ret = rime_db_begin(db);
	if (ret < 0)
		goto out_free;
	in_tx = true;

	if (existing_found) {
		ret = rime_db_delete_app(db, rec->package.name);
		if (ret < 0)
			goto out_rb;
	}

	ret = rime_db_insert_app(db, &new_app, rules, n_rules);
	if (ret < 0)
		goto out_rb;

	ret = rime_db_commit(db);
	in_tx = false;
	goto out_free;

out_rb:
	if (in_tx)
		(void)rime_db_rollback(db);
out_free:
	rime_proc_result_free(&pres);
	rime_db_uninstall_rule_list_free(rules, n_rules);
	rime_db_app_free(&existing_app);
	rime_db_close(db);
out:
	return ret;
}

int rime_cask_install_recipe_file(const struct rime_paths *paths,
				  const char *recipe_path,
				  bool force, bool no_quarantine,
				  char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_recipe rec;
	char archive_path[PATH_MAX];
	struct rime_cask_stage stage = { 0 };

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !recipe_path || recipe_path[0] == '\0') {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	rime_recipe_init(&rec, RIME_RECIPE_CASK);
	ret = rime_recipe_load_file(recipe_path, &rec, err, err_cap);
	if (ret < 0)
		goto out_free_rec;

	if (rec.package.kind != RIME_RECIPE_CASK) {
		set_err(err, err_cap, "recipe '%s' is not a cask recipe",
			recipe_path);
		ret = -EINVAL;
		goto out_free_rec;
	}

	if (rec.u.cask.install_type == RIME_CASK_PKG) {
		if (paths->scope != RIME_SCOPE_GLOBAL) {
			set_err(err, err_cap,
				"cask '%s' is a .pkg installer and is strictly global-only (re-run with --scope=global)",
				rec.package.name);
			ret = -EACCES;
			goto out_free_rec;
		}
		if (geteuid() != 0) {
			set_err(err, err_cap,
				"installing .pkg cask '%s' requires root privileges (run: sudo rime install %s --scope=global)",
				rec.package.name, recipe_path);
			ret = -EACCES;
			goto out_free_rec;
		}
	}

	ret = rime_fetch_source(paths, rec.source.url, rec.source.sha256,
				archive_path, sizeof(archive_path),
				err, err_cap);
	if (ret < 0)
		goto out_free_rec;

	ret = rime_cask_stage_archive(paths, archive_path, rec.u.cask.artifact,
				      rec.u.cask.install_type, &stage,
				      err, err_cap);
	if (ret < 0)
		goto out_stage;

	if (rec.u.cask.install_type == RIME_CASK_APP) {
		ret = install_app_cask_do(paths, &rec, archive_path, &stage,
					  force, no_quarantine, err, err_cap);
	} else {
		ret = install_pkg_cask_do(paths, &rec, &stage,
					  force, err, err_cap);
	}

out_stage:
	rime_cask_stage_cleanup(&stage);
out_free_rec:
	rime_recipe_free(&rec);
out:
	return ret;
}

static void remove_cask_binary_links(const struct rime_paths *paths,
				     const char *target_path,
				     const struct rime_db_uninstall_rule *rules,
				     size_t n_rules)
{
	size_t i;
	size_t tlen = strlen(target_path);

	for (i = 0; i < n_rules; i++) {
		char link_path[PATH_MAX];
		char target[PATH_MAX];
		struct stat st;
		ssize_t rlen;

		if (strcmp(rules[i].rule_kind, "binary") != 0)
			continue;

		snprintf(link_path, sizeof(link_path), "%s/%s",
			 paths->bin_dir, rules[i].value);
		if (lstat(link_path, &st) == 0 && S_ISLNK(st.st_mode)) {
			rlen = readlink(link_path, target, sizeof(target) - 1);
			if (rlen > 0) {
				target[rlen] = '\0';
				if (strncmp(target, target_path, tlen) == 0 &&
				    target[tlen] == '/')
					(void)unlink(link_path);
			}
		}
	}
}

static void teardown_pkg_receipt_do(const char *pkgutil_id)
{
	struct rime_proc_opts opts;
	struct rime_proc_result info_res = { 0 };
	struct rime_proc_result res = { 0 };
	char volume[PATH_MAX] = { 0 };
	char install_location[PATH_MAX] = { 0 };
	const char *const argv_info[] = {
		"/usr/sbin/pkgutil", "--pkg-info-plist", pkgutil_id, NULL
	};
	const char *const argv_files[] = {
		"/usr/sbin/pkgutil", "--only-files", "--files", pkgutil_id, NULL
	};
	const char *const argv_forget[] = {
		"/usr/sbin/pkgutil", "--forget", pkgutil_id, NULL
	};
	bool have_info = false;

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv_info;
	if (rime_proc_run(&opts, &info_res) == 0 && info_res.exit_code == 0 &&
	    info_res.stdout_buf &&
	    rime_plist_parse_pkgutil_info(info_res.stdout_buf,
					  info_res.stdout_len,
					  volume, sizeof(volume),
					  install_location,
					  sizeof(install_location),
					  NULL, 0) == 0) {
		have_info = true;
	}
	rime_proc_result_free(&info_res);

	if (have_info) {
		memset(&opts, 0, sizeof(opts));
		opts.argv = argv_files;
		if (rime_proc_run(&opts, &res) == 0 && res.exit_code == 0 &&
		    res.stdout_buf) {
			char *line = res.stdout_buf;

			while (line && *line != '\0') {
				char *nl = strchr(line, '\n');
				char abs_path[PATH_MAX];
				struct stat st;

				if (nl)
					*nl = '\0';

				if (line[0] != '\0' &&
				    rime_cask_resolve_pkgutil_path(
					    volume, install_location, line,
					    NULL, abs_path, sizeof(abs_path),
					    NULL, 0) == 0 &&
				    lstat(abs_path, &st) == 0 &&
				    !S_ISDIR(st.st_mode)) {
					(void)unlink(abs_path);
				}

				line = nl ? nl + 1 : NULL;
			}
		}
		rime_proc_result_free(&res);
	}

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv_forget;
	if (rime_proc_run(&opts, &res) == 0)
		rime_proc_result_free(&res);
}

int rime_cask_remove(const struct rime_paths *paths,
		     const char *token,
		     bool force, bool zap,
		     char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_app app = { 0 };
	bool found = false;
	struct rime_db_uninstall_rule *rules = NULL;
	size_t n_rules = 0;
	char **del_paths = NULL;
	size_t n_del = 0;
	char **zap_paths = NULL;
	size_t n_zap = 0;
	size_t i;
	bool in_tx = false;

	(void)force;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !token || token[0] == '\0') {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	ret = rime_db_open(&db, paths->db_path, false);
	if (ret < 0) {
		if (ret == -ENOENT)
			set_err(err, err_cap, "'%s' is not installed in %s scope",
				token, rime_scope_name(paths->scope));
		else
			set_err(err, err_cap, "failed to open database: %s",
				strerror(-ret));
		goto out;
	}

	ret = rime_db_get_app(db, token, &app, &found);
	if (ret < 0)
		goto out_free;
	if (!found) {
		set_err(err, err_cap, "cask '%s' is not installed in %s scope",
			token, rime_scope_name(paths->scope));
		ret = -ENOENT;
		goto out_free;
	}

	if (strcmp(app.install_type, "pkg") == 0) {
		if (paths->scope != RIME_SCOPE_GLOBAL) {
			set_err(err, err_cap,
				"cannot remove .pkg cask '%s' from %s scope",
				token, rime_scope_name(paths->scope));
			ret = -EACCES;
			goto out_free;
		}
		if (geteuid() != 0) {
			set_err(err, err_cap,
				"removing .pkg cask '%s' requires root privileges (run with sudo)",
				token);
			ret = -EACCES;
			goto out_free;
		}
	} else {
		ret = validate_app_target_path(paths, app.target_path,
					       err, err_cap);
		if (ret < 0)
			goto out_free;
	}

	ret = rime_db_get_app_uninstall_rules(db, token, &rules, &n_rules);
	if (ret < 0)
		goto out_free;

	if (n_rules > 0) {
		del_paths = calloc(n_rules, sizeof(*del_paths));
		zap_paths = calloc(n_rules, sizeof(*zap_paths));
		if (!del_paths || !zap_paths) {
			ret = -ENOMEM;
			goto out_free;
		}
	}

	for (i = 0; i < n_rules; i++) {
		char resolved[PATH_MAX];

		if (strcmp(rules[i].rule_kind, "delete") == 0) {
			ret = validate_zap_or_delete_path(paths, rules[i].value,
							  false, resolved,
							  sizeof(resolved),
							  err, err_cap);
			if (ret < 0)
				goto out_free;
			del_paths[n_del] = strdup(resolved);
			if (!del_paths[n_del]) {
				ret = -ENOMEM;
				goto out_free;
			}
			n_del++;
		} else if (zap && strcmp(rules[i].rule_kind, "zap") == 0) {
			ret = validate_zap_or_delete_path(paths, rules[i].value,
							  true, resolved,
							  sizeof(resolved),
							  err, err_cap);
			if (ret < 0)
				goto out_free;
			zap_paths[n_zap] = strdup(resolved);
			if (!zap_paths[n_zap]) {
				ret = -ENOMEM;
				goto out_free;
			}
			n_zap++;
		}
	}

	ret = rime_db_begin(db);
	if (ret < 0) {
		set_err(err, err_cap, "db begin failed: %s", strerror(-ret));
		goto out_free;
	}
	in_tx = true;

	ret = rime_db_delete_app(db, token);
	if (ret < 0) {
		set_err(err, err_cap, "db delete failed: %s", strerror(-ret));
		goto out_rb;
	}

	ret = rime_db_commit(db);
	in_tx = false;
	if (ret < 0) {
		set_err(err, err_cap, "db commit failed: %s", strerror(-ret));
		goto out_free;
	}

	/* Post-commit filesystem cleanup */
	remove_cask_binary_links(paths, app.target_path, rules, n_rules);

	if (strcmp(app.install_type, "app") == 0) {
		int rm_ret = rime_fs_rm_rf(app.target_path);

		if (rm_ret < 0) {
			set_err(err, err_cap,
				"removed DB record for '%s' but failed deleting '%s': %s",
				token, app.target_path, strerror(-rm_ret));
			ret = rm_ret;
			goto out_free;
		}
	} else {
		for (i = 0; i < n_rules; i++) {
			if (strcmp(rules[i].rule_kind, "pkgutil") == 0)
				teardown_pkg_receipt_do(rules[i].value);
		}
	}

	for (i = 0; i < n_del; i++) {
		int rm_ret = rime_fs_rm_rf(del_paths[i]);

		if (rm_ret < 0 && ret == 0) {
			set_err(err, err_cap,
				"failed deleting '%s': %s",
				del_paths[i], strerror(-rm_ret));
			ret = rm_ret;
		}
	}

	if (zap) {
		for (i = 0; i < n_zap; i++) {
			int rm_ret = rime_fs_rm_rf(zap_paths[i]);

			if (rm_ret < 0 && ret == 0) {
				set_err(err, err_cap,
					"failed zapping '%s': %s",
					zap_paths[i], strerror(-rm_ret));
				ret = rm_ret;
			}
		}
	}

	goto out_free;

out_rb:
	if (in_tx)
		(void)rime_db_rollback(db);
out_free:
	for (i = 0; i < n_del; i++)
		free(del_paths[i]);
	free(del_paths);
	for (i = 0; i < n_zap; i++)
		free(zap_paths[i]);
	free(zap_paths);
	rime_db_uninstall_rule_list_free(rules, n_rules);
	rime_db_app_free(&app);
	rime_db_close(db);
out:
	return ret;
}

static int verify_app_binaries_do(const struct rime_paths *paths,
				  const struct rime_db_app *app,
				  const struct rime_db_uninstall_rule *rules,
				  size_t n_rules,
				  char *err, size_t err_cap)
{
	int ret = 0;
	size_t i;
	size_t tlen = strlen(app->target_path);

	for (i = 0; i < n_rules; i++) {
		char link_path[PATH_MAX];
		char target[PATH_MAX];
		struct stat st;
		ssize_t rlen;

		if (strcmp(rules[i].rule_kind, "binary") != 0)
			continue;

		snprintf(link_path, sizeof(link_path), "%s/%s",
			 paths->bin_dir, rules[i].value);
		if (lstat(link_path, &st) < 0 || !S_ISLNK(st.st_mode)) {
			set_err(err, err_cap,
				"missing cask binary symlink '%s' for '%s'",
				link_path, app->token);
			ret = -ENOENT;
			break;
		}
		rlen = readlink(link_path, target, sizeof(target) - 1);
		if (rlen <= 0) {
			ret = -errno;
			break;
		}
		target[rlen] = '\0';
		if (strncmp(target, app->target_path, tlen) != 0 ||
		    target[tlen] != '/' || stat(link_path, &st) < 0) {
			set_err(err, err_cap,
				"broken cask binary symlink '%s' -> '%s' for '%s'",
				link_path, target, app->token);
			ret = -ENOENT;
			break;
		}
	}

	return ret;
}

static bool has_pkgutil_receipt(const char *pkgutil_id)
{
	bool ok = false;
	struct rime_proc_opts opts;
	struct rime_proc_result res = { 0 };
	const char *const argv[] = {
		"/usr/sbin/pkgutil", "--pkg-info", pkgutil_id, NULL
	};

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv;
	if (rime_proc_run(&opts, &res) == 0 && res.exit_code == 0)
		ok = true;
	rime_proc_result_free(&res);
	return ok;
}

int rime_cask_verify(const struct rime_paths *paths,
		     struct rime_cask_verify_result *out,
		     char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_db *db = NULL;
	struct rime_db_app *apps = NULL;
	size_t n_apps = 0;
	size_t i;
	char first_err[512] = { 0 };
	int first_err_ret = 0;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	memset(out, 0, sizeof(*out));

	ret = rime_db_open(&db, paths->db_path, true);
	if (ret == -ENOENT) {
		ret = 0;
		goto out;
	}
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database: %s",
			strerror(-ret));
		goto out;
	}

	ret = rime_db_list_apps(db, &apps, &n_apps);
	if (ret < 0)
		goto out_close;

	for (i = 0; i < n_apps; i++) {
		struct rime_db_uninstall_rule *rules = NULL;
		size_t n_rules = 0;
		struct rime_plist_info live = { 0 };
		char app_err[512] = { 0 };
		int aret = 0;

		out->apps_checked++;

		aret = rime_db_get_app_uninstall_rules(db, apps[i].token,
						       &rules, &n_rules);
		if (aret < 0)
			goto next_app;

		if (strcmp(apps[i].install_type, "app") == 0) {
			struct stat st;

			if (lstat(apps[i].target_path, &st) < 0 ||
			    !S_ISDIR(st.st_mode)) {
				snprintf(app_err, sizeof(app_err),
					 "missing app bundle '%s' for '%s'",
					 apps[i].target_path, apps[i].token);
				aret = -ENOENT;
				goto next_app;
			}

			aret = rime_plist_read_app(apps[i].target_path, &live,
						   app_err, sizeof(app_err));
			if (aret < 0)
				goto next_app;

			if (apps[i].bundle_id &&
			    strcmp(live.bundle_id, apps[i].bundle_id) != 0) {
				snprintf(app_err, sizeof(app_err),
					 "CFBundleIdentifier mismatch for '%s': expected '%s', got '%s'",
					 apps[i].token, apps[i].bundle_id,
					 live.bundle_id);
				aret = -EINVAL;
				goto next_app;
			}

			if (compare_plist_newer(live.short_version,
						live.bundle_version,
						apps[i].recorded_bundle_short_version,
						apps[i].recorded_bundle_version) != 0) {
				out->apps_drifted++;
			}

			aret = verify_app_binaries_do(paths, &apps[i],
						      rules, n_rules,
						      app_err, sizeof(app_err));
		} else {
			size_t j;

			for (j = 0; j < n_rules; j++) {
				if (strcmp(rules[j].rule_kind, "pkgutil") == 0 &&
				    !has_pkgutil_receipt(rules[j].value)) {
					snprintf(app_err, sizeof(app_err),
						 "missing pkgutil receipt '%s' for '%s'",
						 rules[j].value,
						 apps[i].token);
					aret = -ENOENT;
					break;
				}
			}
		}

next_app:
		if (aret < 0) {
			out->failures++;
			if (first_err_ret == 0)
				first_err_ret = aret;
			if (first_err[0] == '\0')
				snprintf(first_err, sizeof(first_err), "%s",
					 app_err[0] ? app_err : strerror(-aret));
		}
		rime_plist_info_free(&live);
		rime_db_uninstall_rule_list_free(rules, n_rules);
	}

	if (out->failures > 0) {
		set_err(err, err_cap, "%s", first_err);
		ret = first_err_ret != 0 ? first_err_ret : -EIO;
	}

	rime_db_app_list_free(apps, n_apps);
out_close:
	rime_db_close(db);
out:
	return ret;
}

static bool ends_with_toml(const char *s)
{
	size_t len = strlen(s);

	return len > 5 && strcmp(s + len - 5, ".toml") == 0;
}

static int load_recipes_from_inputs(const char *const *recipe_paths,
				    size_t n_recipes,
				    struct rime_recipe **out_recs,
				    size_t *out_count,
				    char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_recipe *recs = NULL;
	size_t count = 0;
	size_t cap = 0;
	size_t i;

	*out_recs = NULL;
	*out_count = 0;

	for (i = 0; i < n_recipes; i++) {
		struct stat st;

		if (stat(recipe_paths[i], &st) < 0) {
			ret = -errno;
			set_err(err, err_cap, "cannot stat '%s': %s",
				recipe_paths[i], strerror(-ret));
			goto out_err;
		}

		if (S_ISDIR(st.st_mode)) {
			DIR *dir = opendir(recipe_paths[i]);
			struct dirent *ent;

			if (!dir) {
				ret = -errno;
				set_err(err, err_cap, "cannot open '%s': %s",
					recipe_paths[i], strerror(-ret));
				goto out_err;
			}

			for (;;) {
				char full[PATH_MAX];
				struct rime_recipe tmp;

				errno = 0;
				ent = readdir(dir);
				if (!ent) {
					if (errno != 0)
						ret = -errno;
					break;
				}
				if (!ends_with_toml(ent->d_name))
					continue;
				snprintf(full, sizeof(full), "%s/%s",
					 recipe_paths[i], ent->d_name);
				rime_recipe_init(&tmp, RIME_RECIPE_CASK);
				ret = rime_recipe_load_file(full, &tmp,
							    err, err_cap);
				if (ret < 0) {
					rime_recipe_free(&tmp);
					break;
				}
				if (count == cap) {
					size_t ncap = cap == 0 ? 8 : cap * 2;
					struct rime_recipe *grown = realloc(
						recs, ncap * sizeof(*grown));

					if (!grown) {
						rime_recipe_free(&tmp);
						ret = -ENOMEM;
						break;
					}
					recs = grown;
					cap = ncap;
				}
				recs[count++] = tmp;
			}
			closedir(dir);
			if (ret < 0)
				goto out_err;
		} else {
			struct rime_recipe tmp;

			rime_recipe_init(&tmp, RIME_RECIPE_CASK);
			ret = rime_recipe_load_file(recipe_paths[i], &tmp,
						    err, err_cap);
			if (ret < 0) {
				rime_recipe_free(&tmp);
				goto out_err;
			}
			if (count == cap) {
				size_t ncap = cap == 0 ? 8 : cap * 2;
				struct rime_recipe *grown = realloc(
					recs, ncap * sizeof(*grown));

				if (!grown) {
					rime_recipe_free(&tmp);
					ret = -ENOMEM;
					goto out_err;
				}
				recs = grown;
				cap = ncap;
			}
			recs[count++] = tmp;
		}
	}

	*out_recs = recs;
	*out_count = count;
	goto out;

out_err:
	for (i = 0; i < count; i++)
		rime_recipe_free(&recs[i]);
	free(recs);
out:
	return ret;
}

static int dup_opt_str(const char *s, char **out)
{
	int ret = 0;

	if (!s) {
		*out = NULL;
	} else {
		*out = strdup(s);
		if (!*out)
			ret = -ENOMEM;
	}

	return ret;
}

int rime_cask_outdated(const struct rime_paths *paths,
		       const char *const *recipe_paths, size_t n_recipes,
		       struct rime_outdated_entry **out_entries,
		       size_t *out_count,
		       char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_recipe *recs = NULL;
	size_t n_recs = 0;
	struct rime_db *db = NULL;
	struct rime_db_app *apps = NULL;
	size_t n_apps = 0;
	struct rime_outdated_entry *entries = NULL;
	size_t count = 0;
	size_t i;
	size_t j;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !out_entries || !out_count ||
	    (n_recipes > 0 && !recipe_paths)) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	*out_entries = NULL;
	*out_count = 0;

	if (n_recipes > 0) {
		ret = load_recipes_from_inputs(recipe_paths, n_recipes,
					       &recs, &n_recs, err, err_cap);
		if (ret < 0)
			goto out;
	}

	ret = rime_db_open(&db, paths->db_path, true);
	if (ret == -ENOENT) {
		ret = 0;
		goto out_free_recs;
	}
	if (ret < 0) {
		set_err(err, err_cap, "failed to open database '%s': %s",
			paths->db_path, strerror(-ret));
		goto out_free_recs;
	}

	ret = rime_db_list_apps(db, &apps, &n_apps);
	if (ret < 0)
		goto out_free;

	if (n_apps == 0)
		goto out_free;

	entries = calloc(n_apps, sizeof(*entries));
	if (!entries) {
		ret = -ENOMEM;
		goto out_free;
	}

	for (i = 0; i < n_apps; i++) {
		const struct rime_recipe *match_rec = NULL;
		struct rime_outdated_entry *e;
		struct rime_plist_info live = { 0 };
		struct stat st;
		const char *status = "up-to-date";

		if (n_recipes > 0) {
			for (j = 0; j < n_recs; j++) {
				if (recs[j].package.kind == RIME_RECIPE_CASK &&
				    strcmp(recs[j].package.name,
					   apps[i].token) == 0) {
					match_rec = &recs[j];
					break;
				}
			}
			if (!match_rec)
				continue;
		}

		e = &entries[count++];
		ret = dup_opt_str(apps[i].token, &e->token);
		if (ret == 0)
			ret = dup_opt_str(apps[i].install_type,
					  &e->install_type);
		if (ret == 0)
			ret = dup_opt_str(apps[i].target_path, &e->target_path);
		if (ret == 0)
			ret = dup_opt_str(apps[i].bundle_id, &e->bundle_id);
		if (ret == 0)
			ret = dup_opt_str(apps[i].upstream_version,
					  &e->installed_upstream_version);
		if (ret == 0 && match_rec)
			ret = dup_opt_str(match_rec->package.upstream_version,
					  &e->recipe_upstream_version);
		if (ret == 0)
			ret = dup_opt_str(apps[i].recorded_bundle_short_version,
					  &e->recorded_short_version);
		if (ret == 0)
			ret = dup_opt_str(apps[i].recorded_bundle_version,
					  &e->recorded_bundle_version);
		if (ret < 0)
			goto out_free;

		e->auto_updates = apps[i].auto_updates;

		if (strcmp(apps[i].install_type, "app") == 0) {
			if (lstat(apps[i].target_path, &st) < 0 ||
			    !S_ISDIR(st.st_mode)) {
				e->missing = true;
				status = "missing";
			} else if (rime_plist_read_app(apps[i].target_path,
						       &live, NULL, 0) == 0) {
				ret = dup_opt_str(live.short_version,
						  &e->live_short_version);
				if (ret == 0)
					ret = dup_opt_str(
						live.bundle_version,
						&e->live_bundle_version);
				if (ret < 0) {
					rime_plist_info_free(&live);
					goto out_free;
				}

				if (compare_plist_newer(
					live.short_version,
					live.bundle_version,
					apps[i].recorded_bundle_short_version,
					apps[i].recorded_bundle_version) > 0) {
					e->self_updated = true;
				}
			} else {
				e->missing = true;
				status = "corrupt-plist";
			}
			rime_plist_info_free(&live);
		}

		if (match_rec) {
			if (e->self_updated && e->live_short_version &&
			    rime_version_cmp(e->live_short_version,
					     match_rec->package.upstream_version) > 0) {
				e->downgrade_blocked = true;
			} else if (rime_version_cmp(
					   match_rec->package.upstream_version,
					   apps[i].upstream_version) > 0) {
				e->outdated = true;
			}
		}

		if (e->downgrade_blocked)
			status = "self-updated (downgrade blocked)";
		else if (e->self_updated)
			status = "self-updated (on-disk drift)";
		else if (e->outdated)
			status = "outdated";

		ret = dup_opt_str(status, &e->status);
		if (ret < 0)
			goto out_free;
	}

	*out_entries = entries;
	*out_count = count;
	entries = NULL;
	count = 0;

out_free:
	rime_outdated_entry_list_free(entries, count);
	rime_db_app_list_free(apps, n_apps);
	rime_db_close(db);
out_free_recs:
	for (i = 0; i < n_recs; i++)
		rime_recipe_free(&recs[i]);
	free(recs);
out:
	return ret;
}

void rime_outdated_entry_list_free(struct rime_outdated_entry *entries,
				   size_t count)
{
	size_t i;

	if (!entries)
		goto out;

	for (i = 0; i < count; i++) {
		free(entries[i].token);
		free(entries[i].install_type);
		free(entries[i].target_path);
		free(entries[i].bundle_id);
		free(entries[i].installed_upstream_version);
		free(entries[i].recipe_upstream_version);
		free(entries[i].recorded_short_version);
		free(entries[i].recorded_bundle_version);
		free(entries[i].live_short_version);
		free(entries[i].live_bundle_version);
		free(entries[i].status);
	}
	free(entries);
out:
	return;
}
