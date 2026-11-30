#include "core/fs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int ensure_dir_one(const char *path, mode_t mode)
{
	int ret = 0;
	struct stat st;

	if (mkdir(path, mode) == 0)
		goto out;

	if (errno != EEXIST) {
		ret = -errno;
		goto out;
	}

	if (stat(path, &st) < 0) {
		ret = -errno;
		goto out;
	}

	if (!S_ISDIR(st.st_mode))
		ret = -ENOTDIR;
out:
	return ret;
}

int rime_fs_mkdir_p(const char *path, mode_t mode)
{
	int ret = 0;
	char buf[PATH_MAX];
	size_t len;
	char *p;

	if (!path || path[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	len = strlen(path);
	if (len >= sizeof(buf)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	memcpy(buf, path, len + 1);
	while (len > 1 && buf[len - 1] == '/') {
		buf[len - 1] = '\0';
		len--;
	}

	for (p = buf + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			ret = ensure_dir_one(buf, mode);
			if (ret < 0)
				goto out;
			*p = '/';
		}
	}

	ret = ensure_dir_one(buf, mode);
out:
	return ret;
}

int rime_fs_mkdir_parent(const char *file_path, mode_t mode)
{
	int ret = 0;
	char parent[PATH_MAX];
	const char *slash;
	size_t len;

	if (!file_path || file_path[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	slash = strrchr(file_path, '/');
	if (!slash || slash == file_path)
		goto out;

	len = (size_t)(slash - file_path);
	if (len >= sizeof(parent)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	memcpy(parent, file_path, len);
	parent[len] = '\0';
	ret = rime_fs_mkdir_p(parent, mode);
out:
	return ret;
}

static int rm_rf_dir_do(const char *path, mode_t orig_mode)
{
	int ret = 0;
	DIR *dir = NULL;
	struct dirent *ent;
	char child[PATH_MAX];
	int n;

	if ((orig_mode & (S_IWUSR | S_IXUSR)) != (S_IWUSR | S_IXUSR))
		(void)chmod(path, (orig_mode & 07777) | S_IWUSR | S_IXUSR);

	dir = opendir(path);
	if (!dir) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno != 0)
				ret = -errno;
			break;
		}

		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

		if (strcmp(path, "/") == 0)
			n = snprintf(child, sizeof(child), "/%s", ent->d_name);
		else
			n = snprintf(child, sizeof(child), "%s/%s",
				     path, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(child)) {
			ret = -ENAMETOOLONG;
			goto out_close;
		}

		ret = rime_fs_rm_rf(child);
		if (ret < 0)
			goto out_close;
	}

out_close:
	if (closedir(dir) < 0 && ret == 0)
		ret = -errno;

	if (ret == 0 && rmdir(path) < 0)
		ret = -errno;
out:
	return ret;
}

static bool is_lexical_root(const char *path)
{
	const char *p;
	bool is_root = false;

	if (path && path[0] == '/') {
		is_root = true;
		for (p = path; *p != '\0'; p++) {
			if (*p != '/') {
				is_root = false;
				break;
			}
		}
	}

	return is_root;
}

int rime_fs_rm_rf(const char *path)
{
	int ret = 0;
	struct stat st;

	if (!path || path[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	if (is_lexical_root(path)) {
		ret = -EPERM;
		goto out;
	}

	if (lstat(path, &st) < 0) {
		if (errno != ENOENT)
			ret = -errno;
		goto out;
	}

	if (S_ISDIR(st.st_mode)) {
		char resolved[PATH_MAX];

		if (realpath(path, resolved) && strcmp(resolved, "/") == 0) {
			ret = -EPERM;
			goto out;
		}
		ret = rm_rf_dir_do(path, st.st_mode);
	} else {
		if (unlink(path) < 0)
			ret = -errno;
	}
out:
	return ret;
}

int rime_fs_symlink_atomic(const char *target, const char *link_path)
{
	static unsigned long tmp_seq;
	int ret = 0;
	char parent[PATH_MAX];
	char tmp_path[PATH_MAX];
	const char *slash;
	int n;
	int attempt;
	bool created = false;

	if (!target || target[0] == '\0' || !link_path || link_path[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	ret = rime_fs_mkdir_parent(link_path, 0755);
	if (ret < 0)
		goto out;

	slash = strrchr(link_path, '/');
	if (!slash) {
		strcpy(parent, ".");
	} else if (slash == link_path) {
		strcpy(parent, "/");
	} else {
		size_t plen = (size_t)(slash - link_path);

		if (plen >= sizeof(parent)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		memcpy(parent, link_path, plen);
		parent[plen] = '\0';
	}

	for (attempt = 0; attempt < 16; attempt++) {
		tmp_seq++;
		if (strcmp(parent, "/") == 0)
			n = snprintf(tmp_path, sizeof(tmp_path),
				     "/.rime-lnk-%ld-%lu",
				     (long)getpid(), tmp_seq);
		else
			n = snprintf(tmp_path, sizeof(tmp_path),
				     "%s/.rime-lnk-%ld-%lu",
				     parent, (long)getpid(), tmp_seq);

		if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
			ret = -ENAMETOOLONG;
			goto out;
		}

		if (symlink(target, tmp_path) == 0) {
			created = true;
			break;
		}
		if (errno != EEXIST) {
			ret = -errno;
			goto out;
		}
	}

	if (!created) {
		ret = -EEXIST;
		goto out;
	}

	if (rename(tmp_path, link_path) < 0) {
		ret = -errno;
		(void)unlink(tmp_path);
	}
out:
	return ret;
}

int rime_fs_mkdtemp(char *tmpl)
{
	int ret = 0;

	if (!tmpl) {
		ret = -EINVAL;
		goto out;
	}

	if (!mkdtemp(tmpl))
		ret = -errno;
out:
	return ret;
}

int rime_fs_exists(const char *path, bool *out_exists)
{
	int ret = 0;
	struct stat st;

	if (!path || !out_exists) {
		ret = -EINVAL;
		goto out;
	}

	if (lstat(path, &st) == 0) {
		*out_exists = true;
	} else if (errno == ENOENT) {
		*out_exists = false;
	} else {
		*out_exists = false;
		ret = -errno;
	}
out:
	return ret;
}

static int read_fd_all_do(int fd, size_t hint_size, char **out_buf,
			  size_t *out_len)
{
	int ret = 0;
	size_t cap = hint_size > 0 ? hint_size + 1 : 4096;
	size_t len = 0;
	char *buf = malloc(cap);
	ssize_t n;

	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}

	for (;;) {
		if (len + 1 >= cap) {
			size_t next_cap = cap * 2;
			char *next_buf;

			if (next_cap < cap) {
				ret = -EOVERFLOW;
				goto out_free;
			}
			next_buf = realloc(buf, next_cap);
			if (!next_buf) {
				ret = -ENOMEM;
				goto out_free;
			}
			buf = next_buf;
			cap = next_cap;
		}

		n = read(fd, buf + len, cap - len - 1);
		if (n > 0) {
			len += (size_t)n;
		} else if (n == 0) {
			break;
		} else if (errno != EINTR) {
			ret = -errno;
			goto out_free;
		}
	}

	buf[len] = '\0';
	*out_buf = buf;
	if (out_len)
		*out_len = len;
	goto out;

out_free:
	free(buf);
out:
	return ret;
}

int rime_fs_read_file(const char *path, char **out_buf, size_t *out_len)
{
	int ret = 0;
	int fd = -1;
	struct stat st;
	size_t hint = 0;

	if (!path || !out_buf) {
		ret = -EINVAL;
		goto out;
	}

	*out_buf = NULL;
	if (out_len)
		*out_len = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	if (fstat(fd, &st) == 0 && st.st_size > 0)
		hint = (size_t)st.st_size;

	ret = read_fd_all_do(fd, hint, out_buf, out_len);
	close(fd);
out:
	return ret;
}

static int write_all_do(int fd, const void *data, size_t len)
{
	int ret = 0;
	const unsigned char *ptr = data;
	size_t off = 0;
	ssize_t n;

	while (off < len) {
		n = write(fd, ptr + off, len - off);
		if (n > 0) {
			off += (size_t)n;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			ret = n < 0 ? -errno : -EIO;
			break;
		}
	}

	return ret;
}

int rime_fs_write_file_atomic(const char *path, const void *data, size_t len,
			      mode_t mode)
{
	int ret = 0;
	char parent[PATH_MAX];
	char tmp_path[PATH_MAX];
	const char *slash;
	int fd = -1;
	int n;

	if (!path || path[0] == '\0' || (!data && len > 0)) {
		ret = -EINVAL;
		goto out;
	}

	ret = rime_fs_mkdir_parent(path, 0755);
	if (ret < 0)
		goto out;

	slash = strrchr(path, '/');
	if (!slash) {
		strcpy(parent, ".");
	} else if (slash == path) {
		strcpy(parent, "/");
	} else {
		size_t plen = (size_t)(slash - path);

		if (plen >= sizeof(parent)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		memcpy(parent, path, plen);
		parent[plen] = '\0';
	}

	if (strcmp(parent, "/") == 0)
		n = snprintf(tmp_path, sizeof(tmp_path), "/.rime-tmp-XXXXXX");
	else
		n = snprintf(tmp_path, sizeof(tmp_path), "%s/.rime-tmp-XXXXXX",
			     parent);
	if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	fd = mkstemp(tmp_path);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	ret = write_all_do(fd, data, len);
	if (ret < 0)
		goto out_unlink;

	if (fchmod(fd, mode) < 0) {
		ret = -errno;
		goto out_unlink;
	}

	if (close(fd) < 0) {
		fd = -1;
		ret = -errno;
		goto out_unlink;
	}
	fd = -1;

	if (rename(tmp_path, path) < 0) {
		ret = -errno;
		goto out_unlink;
	}

	goto out;

out_unlink:
	if (fd >= 0)
		close(fd);
	(void)unlink(tmp_path);
out:
	return ret;
}

static void set_fs_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

int rime_fs_validate_contained_symlink(const char *root_dir,
				       const char *rel_path,
				       bool require_reg_target,
				       char *err, size_t err_cap)
{
	int ret = 0;
	char rem[PATH_MAX * 2];
	char next_rem[PATH_MAX * 2];
	char cur_rel[PATH_MAX];
	size_t seg_starts[128];
	size_t depth = 0;
	size_t cur_len = 0;
	size_t pos = 0;
	int hops = 0;
	int n;

	if (!root_dir || root_dir[0] == '\0' || !rel_path || rel_path[0] == '\0') {
		set_fs_err(err, err_cap, "invalid path for containment check");
		ret = -EINVAL;
		goto out;
	}

	if (rel_path[0] == '/') {
		set_fs_err(err, err_cap,
			   "relative path must not be absolute: '%s'", rel_path);
		ret = -EINVAL;
		goto out;
	}

	if (strlen(rel_path) >= sizeof(rem)) {
		set_fs_err(err, err_cap, "path too long: '%s'", rel_path);
		ret = -ENAMETOOLONG;
		goto out;
	}

	strcpy(rem, rel_path);
	cur_rel[0] = '\0';

	while (rem[pos] != '\0') {
		const char *seg;
		size_t seg_len;
		char check_path[PATH_MAX];
		struct stat st;

		while (rem[pos] == '/')
			pos++;
		if (rem[pos] == '\0')
			break;

		seg = rem + pos;
		seg_len = 0;
		while (seg[seg_len] != '\0' && seg[seg_len] != '/')
			seg_len++;
		pos += seg_len;

		if (seg_len == 1 && seg[0] == '.')
			continue;

		if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') {
			if (depth == 0) {
				set_fs_err(err, err_cap,
					   "symlink '%s' escapes package root",
					   rel_path);
				ret = -EPERM;
				goto out;
			}
			depth--;
			cur_len = seg_starts[depth];
			cur_rel[cur_len] = '\0';
			continue;
		}

		if (depth >= 128) {
			set_fs_err(err, err_cap,
				   "path depth exceeded for '%s'", rel_path);
			ret = -ENAMETOOLONG;
			goto out;
		}

		seg_starts[depth] = cur_len;
		if (cur_len == 0) {
			if (seg_len >= sizeof(cur_rel)) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			memcpy(cur_rel, seg, seg_len);
			cur_len = seg_len;
		} else {
			if (cur_len + 1 + seg_len >= sizeof(cur_rel)) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			cur_rel[cur_len] = '/';
			memcpy(cur_rel + cur_len + 1, seg, seg_len);
			cur_len += 1 + seg_len;
		}
		cur_rel[cur_len] = '\0';
		depth++;

		n = snprintf(check_path, sizeof(check_path), "%s/%s",
			     root_dir, cur_rel);
		if (n < 0 || (size_t)n >= sizeof(check_path)) {
			ret = -ENAMETOOLONG;
			goto out;
		}

		if (lstat(check_path, &st) == 0) {
			if (S_ISLNK(st.st_mode)) {
				char target[PATH_MAX];
				ssize_t rlen;
				const char *rest;

				hops++;
				if (hops > 40) {
					set_fs_err(err, err_cap,
						   "symlink loop resolving '%s'",
						   rel_path);
					ret = -ELOOP;
					goto out;
				}

				rlen = readlink(check_path, target,
						sizeof(target) - 1);
				if (rlen <= 0) {
					ret = rlen < 0 ? -errno : -EPERM;
					set_fs_err(err, err_cap,
						   "failed reading symlink '%s': %s",
						   cur_rel, strerror(-ret));
					goto out;
				}
				target[rlen] = '\0';

				if (target[0] == '/') {
					set_fs_err(err, err_cap,
						   "disallowed absolute symlink '%s' -> '%s'",
						   cur_rel, target);
					ret = -EPERM;
					goto out;
				}

				depth--;
				cur_len = seg_starts[depth];
				cur_rel[cur_len] = '\0';

				rest = rem + pos;
				while (*rest == '/')
					rest++;
				if (*rest != '\0')
					n = snprintf(next_rem, sizeof(next_rem),
						     "%s/%s", target, rest);
				else
					n = snprintf(next_rem, sizeof(next_rem),
						     "%s", target);
				if (n < 0 || (size_t)n >= sizeof(next_rem)) {
					ret = -ENAMETOOLONG;
					goto out;
				}
				strcpy(rem, next_rem);
				pos = 0;
			}
		} else if (errno != ENOENT && errno != ENOTDIR) {
			ret = -errno;
			set_fs_err(err, err_cap, "lstat failed for '%s': %s",
				   check_path, strerror(-ret));
			goto out;
		}
	}

	if (require_reg_target) {
		char final_path[PATH_MAX];
		struct stat fst;

		if (depth == 0) {
			set_fs_err(err, err_cap,
				   "declared output binary '%s' resolves to package root directory",
				   rel_path);
			ret = -EINVAL;
			goto out;
		}

		n = snprintf(final_path, sizeof(final_path), "%s/%s",
			     root_dir, cur_rel);
		if (n < 0 || (size_t)n >= sizeof(final_path)) {
			ret = -ENAMETOOLONG;
			goto out;
		}

		if (lstat(final_path, &fst) < 0) {
			ret = -errno;
			set_fs_err(err, err_cap,
				   "declared output binary '%s' missing or dangling",
				   rel_path);
			goto out;
		}
		if (!S_ISREG(fst.st_mode)) {
			set_fs_err(err, err_cap,
				   "declared output binary '%s' does not resolve to a regular file",
				   rel_path);
			ret = -EINVAL;
			goto out;
		}
	}
out:
	return ret;
}
