#include "cask/extract.h"
#include "cask/plist.h"
#include "core/fs.h"
#include "core/proc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum archive_fmt {
	FMT_UNKNOWN = 0,
	FMT_DMG,
	FMT_ZIP,
	FMT_TAR,
	FMT_PKG,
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

static bool ends_with_ci(const char *s, const char *suffix)
{
	bool match = false;
	size_t slen;
	size_t suflen;
	size_t i;

	if (!s || !suffix)
		goto out;

	slen = strlen(s);
	suflen = strlen(suffix);
	if (slen < suflen)
		goto out;

	match = true;
	for (i = 0; i < suflen; i++) {
		unsigned char a = (unsigned char)s[slen - suflen + i];
		unsigned char b = (unsigned char)suffix[i];

		if (tolower(a) != tolower(b)) {
			match = false;
			break;
		}
	}
out:
	return match;
}

static enum archive_fmt detect_archive_fmt_magic(const char *path)
{
	enum archive_fmt fmt = FMT_UNKNOWN;
	int fd = -1;
	unsigned char hdr[265];
	ssize_t n;
	struct stat st;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		goto out;

	n = read(fd, hdr, sizeof(hdr));
	if (n >= 4) {
		if (hdr[0] == 'P' && hdr[1] == 'K' &&
		    (hdr[2] == 0x03 || hdr[2] == 0x05) &&
		    (hdr[3] == 0x04 || hdr[3] == 0x06)) {
			fmt = FMT_ZIP;
			goto out_close;
		}
		if (memcmp(hdr, "xar!", 4) == 0) {
			fmt = FMT_PKG;
			goto out_close;
		}
		if ((hdr[0] == 0x1f && hdr[1] == 0x8b) ||
		    memcmp(hdr, "BZh", 3) == 0 ||
		    (n >= 6 && memcmp(hdr, "\xfd\x37\x7a\x58\x5a\x00", 6) == 0)) {
			fmt = FMT_TAR;
			goto out_close;
		}
	}
	if (n >= 262 && memcmp(hdr + 257, "ustar", 5) == 0) {
		fmt = FMT_TAR;
		goto out_close;
	}

	if (fstat(fd, &st) == 0 && st.st_size >= 512) {
		unsigned char koly[4];

		if (lseek(fd, st.st_size - 512, SEEK_SET) >= 0 &&
		    read(fd, koly, 4) == 4 &&
		    memcmp(koly, "koly", 4) == 0) {
			fmt = FMT_DMG;
			goto out_close;
		}
	}

out_close:
	close(fd);
out:
	return fmt;
}

static enum archive_fmt detect_archive_fmt(const char *path)
{
	enum archive_fmt fmt = FMT_UNKNOWN;

	if (ends_with_ci(path, ".dmg"))
		fmt = FMT_DMG;
	else if (ends_with_ci(path, ".zip"))
		fmt = FMT_ZIP;
	else if (ends_with_ci(path, ".tar.gz") ||
		 ends_with_ci(path, ".tgz") ||
		 ends_with_ci(path, ".tar.bz2") ||
		 ends_with_ci(path, ".tbz2") ||
		 ends_with_ci(path, ".tar.xz") ||
		 ends_with_ci(path, ".txz") ||
		 ends_with_ci(path, ".tar"))
		fmt = FMT_TAR;
	else if (ends_with_ci(path, ".pkg"))
		fmt = FMT_PKG;
	else
		fmt = detect_archive_fmt_magic(path);

	return fmt;
}

static int validate_tree_walk_do(const char *root_dir, const char *rel_dir,
				 bool check_hardlinks,
				 char *err, size_t err_cap)
{
	int ret = 0;
	char cur_dir[PATH_MAX];
	DIR *dir = NULL;
	struct dirent *ent;
	int n;

	if (rel_dir[0] == '\0')
		n = snprintf(cur_dir, sizeof(cur_dir), "%s", root_dir);
	else
		n = snprintf(cur_dir, sizeof(cur_dir), "%s/%s",
			     root_dir, rel_dir);
	if (n < 0 || (size_t)n >= sizeof(cur_dir)) {
		set_err(err, err_cap, "path too long in extracted bundle");
		ret = -ENAMETOOLONG;
		goto out;
	}

	dir = opendir(cur_dir);
	if (!dir) {
		ret = -errno;
		set_err(err, err_cap, "failed to open directory '%s': %s",
			cur_dir, strerror(-ret));
		goto out;
	}

	for (;;) {
		char child_rel[PATH_MAX];
		char child_abs[PATH_MAX];
		struct stat st;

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

		if (rel_dir[0] == '\0')
			n = snprintf(child_rel, sizeof(child_rel), "%s",
				     ent->d_name);
		else
			n = snprintf(child_rel, sizeof(child_rel), "%s/%s",
				     rel_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(child_rel)) {
			set_err(err, err_cap,
				"path too long in extracted bundle");
			ret = -ENAMETOOLONG;
			break;
		}

		n = snprintf(child_abs, sizeof(child_abs), "%s/%s",
			     root_dir, child_rel);
		if (n < 0 || (size_t)n >= sizeof(child_abs)) {
			set_err(err, err_cap,
				"path too long in extracted bundle");
			ret = -ENAMETOOLONG;
			break;
		}

		if (lstat(child_abs, &st) < 0) {
			ret = -errno;
			set_err(err, err_cap, "lstat failed for '%s': %s",
				child_abs, strerror(-ret));
			break;
		}

		if (S_ISLNK(st.st_mode)) {
			ret = rime_fs_validate_contained_symlink(root_dir,
								 child_rel,
								 false,
								 err, err_cap);
			if (ret < 0)
				break;
		} else if (S_ISDIR(st.st_mode)) {
			ret = validate_tree_walk_do(root_dir, child_rel,
						    check_hardlinks,
						    err, err_cap);
			if (ret < 0)
				break;
		} else if (S_ISREG(st.st_mode)) {
			if (check_hardlinks && st.st_nlink > 1) {
				set_err(err, err_cap,
					"refusing hardlinked extracted file '%s' (nlink=%u)",
					child_rel, (unsigned)st.st_nlink);
				ret = -EXDEV;
				break;
			}
		} else {
			set_err(err, err_cap,
				"refusing special file '%s' in extracted bundle",
				child_rel);
			ret = -EPERM;
			break;
		}
	}

	closedir(dir);
out:
	return ret;
}

static int run_tool(const char *const *argv, const char *stdin_data,
		    size_t stdin_len, struct rime_proc_result *res,
		    const char *tool_name, char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_proc_opts opts;

	memset(&opts, 0, sizeof(opts));
	opts.argv = argv;
	opts.stdin_data = stdin_data;
	opts.stdin_len = stdin_len;
	opts.use_path = false;

	ret = rime_proc_run(&opts, res);
	if (ret < 0) {
		set_err(err, err_cap, "failed to run %s: %s",
			tool_name, strerror(-ret));
		goto out;
	}

	if (res->exit_code != 0) {
		const char *msg = (res->stderr_buf && res->stderr_buf[0]) ?
				  res->stderr_buf : res->stdout_buf;

		set_err(err, err_cap, "%s exited with status %d%s%s",
			tool_name, res->exit_code,
			(msg && msg[0]) ? ": " : "",
			(msg && msg[0]) ? msg : "");
		ret = -EIO;
	}
out:
	return ret;
}

static int check_artifact_candidate(const char *cand_path,
				    enum rime_cask_install_type install_type,
				    bool *out_found, char *err, size_t err_cap)
{
	int ret = 0;
	struct stat st;

	*out_found = false;
	if (lstat(cand_path, &st) < 0) {
		if (errno != ENOENT && errno != ENOTDIR) {
			ret = -errno;
			set_err(err, err_cap, "lstat failed for '%s': %s",
				cand_path, strerror(-ret));
		}
		goto out;
	}

	if (S_ISLNK(st.st_mode)) {
		set_err(err, err_cap,
			"cask artifact '%s' must not be a symlink", cand_path);
		ret = -EPERM;
		goto out;
	}

	if (install_type == RIME_CASK_APP) {
		if (!S_ISDIR(st.st_mode)) {
			set_err(err, err_cap,
				"app artifact '%s' is not a directory bundle",
				cand_path);
			ret = -ENOTDIR;
			goto out;
		}
	} else {
		if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
			set_err(err, err_cap,
				"pkg artifact '%s' has invalid file type",
				cand_path);
			ret = -EINVAL;
			goto out;
		}
	}

	*out_found = true;
out:
	return ret;
}

static int locate_artifact_in_root(const char *root_dir,
				   const char *artifact_rel,
				   enum rime_cask_install_type install_type,
				   bool check_hardlinks,
				   char *out_path, size_t out_cap,
				   bool *out_found,
				   char *err, size_t err_cap)
{
	int ret = 0;
	char cand[PATH_MAX];
	int n;
	bool found = false;
	DIR *dir = NULL;
	struct dirent *ent;
	size_t hits = 0;

	*out_found = false;

	ret = rime_fs_validate_contained_symlink(root_dir, artifact_rel,
						 false, err, err_cap);
	if (ret < 0)
		goto out;

	n = snprintf(cand, sizeof(cand), "%s/%s", root_dir, artifact_rel);
	if (n < 0 || (size_t)n >= sizeof(cand)) {
		set_err(err, err_cap, "artifact path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = check_artifact_candidate(cand, install_type, &found,
				       err, err_cap);
	if (ret < 0)
		goto out;

	if (found) {
		if (strlen(cand) >= out_cap) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		strcpy(out_path, cand);
		*out_found = true;
		goto validate;
	}

	/* Allow 1-level wrapper directory when artifact_rel has no '/' */
	if (strchr(artifact_rel, '/') != NULL)
		goto out;

	dir = opendir(root_dir);
	if (!dir) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		char sub_dir[PATH_MAX];
		struct stat dst;
		bool sub_found = false;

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

		n = snprintf(sub_dir, sizeof(sub_dir), "%s/%s",
			     root_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof(sub_dir))
			continue;

		if (lstat(sub_dir, &dst) < 0 || !S_ISDIR(dst.st_mode))
			continue;

		n = snprintf(cand, sizeof(cand), "%s/%s",
			     sub_dir, artifact_rel);
		if (n < 0 || (size_t)n >= sizeof(cand))
			continue;

		ret = check_artifact_candidate(cand, install_type, &sub_found,
					       err, err_cap);
		if (ret < 0)
			break;
		if (sub_found) {
			hits++;
			if (hits > 1) {
				set_err(err, err_cap,
					"multiple '%s' artifacts found in archive",
					artifact_rel);
				ret = -EINVAL;
				break;
			}
			if (strlen(cand) >= out_cap) {
				ret = -ENAMETOOLONG;
				break;
			}
			strcpy(out_path, cand);
			*out_found = true;
		}
	}

	closedir(dir);
	if (ret < 0 || !*out_found)
		goto out;

validate:
	{
		struct stat ast;

		if (lstat(out_path, &ast) == 0 && S_ISDIR(ast.st_mode))
			ret = validate_tree_walk_do(out_path, "",
						    check_hardlinks,
						    err, err_cap);
	}
out:
	return ret;
}

static int stage_dmg_do(const char *archive_path, const char *artifact_rel,
			enum rime_cask_install_type install_type,
			struct rime_cask_stage *stage,
			char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_proc_result res = { 0 };
	const char *const argv[] = {
		"/usr/bin/hdiutil", "attach",
		"-nobrowse", "-readonly", "-plist",
		"-mountrandom", stage->mnt_root,
		archive_path, NULL
	};
	size_t i;
	bool found = false;

	stage->is_dmg = true;
	ret = run_tool(argv, "Y\n", 2, &res, "hdiutil attach", err, err_cap);
	if (ret < 0)
		goto out_res;

	ret = rime_plist_parse_hdiutil_attach(res.stdout_buf, res.stdout_len,
					      &stage->mount_points,
					      &stage->mount_count,
					      stage->dev_entry,
					      sizeof(stage->dev_entry),
					      err, err_cap);
	if (ret < 0)
		goto out_res;

	for (i = 0; i < stage->mount_count; i++) {
		ret = locate_artifact_in_root(stage->mount_points[i],
					      artifact_rel, install_type,
					      false, stage->artifact_path,
					      sizeof(stage->artifact_path),
					      &found, err, err_cap);
		if (ret < 0)
			goto out_res;
		if (found)
			break;
	}

	if (!found) {
		set_err(err, err_cap,
			"artifact '%s' not found in mounted DMG", artifact_rel);
		ret = -ENOENT;
	}

out_res:
	rime_proc_result_free(&res);
	return ret;
}

static int stage_raw_pkg_do(const char *archive_path, const char *artifact_rel,
			    struct rime_cask_stage *stage,
			    char *err, size_t err_cap)
{
	int ret = 0;
	const char *slash = strrchr(artifact_rel, '/');
	const char *base = slash ? slash + 1 : artifact_rel;
	char dest[PATH_MAX];
	struct rime_proc_result res = { 0 };
	int n;

	n = snprintf(dest, sizeof(dest), "%s/%s", stage->extract_dir, base);
	if (n < 0 || (size_t)n >= sizeof(dest)) {
		set_err(err, err_cap, "staged pkg path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	{
		const char *const argv[] = {
			"/usr/bin/ditto", archive_path, dest, NULL
		};

		ret = run_tool(argv, NULL, 0, &res, "ditto", err, err_cap);
		rime_proc_result_free(&res);
		if (ret < 0)
			goto out;
	}

	if (strlen(dest) >= sizeof(stage->artifact_path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	strcpy(stage->artifact_path, dest);
out:
	return ret;
}

static int stage_archive_extract_do(const char *archive_path,
				    enum archive_fmt fmt,
				    const char *artifact_rel,
				    enum rime_cask_install_type install_type,
				    struct rime_cask_stage *stage,
				    char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_proc_result res = { 0 };
	bool found = false;

	if (fmt == FMT_ZIP) {
		const char *const argv[] = {
			"/usr/bin/ditto", "-x", "-k",
			archive_path, stage->extract_dir, NULL
		};

		ret = run_tool(argv, NULL, 0, &res, "ditto", err, err_cap);
		rime_proc_result_free(&res);
		if (ret < 0)
			goto out;
	} else {
		const char *const argv[] = {
			"/usr/bin/tar", "-xf", archive_path,
			"-C", stage->extract_dir, NULL
		};

		ret = run_tool(argv, NULL, 0, &res, "tar", err, err_cap);
		rime_proc_result_free(&res);
		if (ret < 0)
			goto out;
	}

	ret = validate_tree_walk_do(stage->extract_dir, "", true, err, err_cap);
	if (ret < 0)
		goto out;

	ret = locate_artifact_in_root(stage->extract_dir, artifact_rel,
				      install_type, true,
				      stage->artifact_path,
				      sizeof(stage->artifact_path),
				      &found, err, err_cap);
	if (ret < 0)
		goto out;

	if (!found) {
		set_err(err, err_cap,
			"artifact '%s' not found in extracted archive",
			artifact_rel);
		ret = -ENOENT;
	}
out:
	return ret;
}

int rime_cask_stage_archive(const struct rime_paths *paths,
			    const char *archive_path,
			    const char *artifact_rel,
			    enum rime_cask_install_type install_type,
			    struct rime_cask_stage *out,
			    char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_cask_stage stg;
	enum archive_fmt fmt;
	char work_parent[PATH_MAX];
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !archive_path || archive_path[0] == '\0' ||
	    !artifact_rel || artifact_rel[0] == '\0' || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	memset(&stg, 0, sizeof(stg));
	memset(out, 0, sizeof(*out));

	fmt = detect_archive_fmt(archive_path);
	if (fmt == FMT_UNKNOWN) {
		set_err(err, err_cap,
			"unsupported cask archive format '%s'", archive_path);
		ret = -EINVAL;
		goto out;
	}

	if (fmt == FMT_PKG && install_type != RIME_CASK_PKG) {
		set_err(err, err_cap,
			"archive is a .pkg installer but recipe install_type is not pkg");
		ret = -EINVAL;
		goto out;
	}

	n = snprintf(work_parent, sizeof(work_parent), "%s/work",
		     paths->cache_dir);
	if (n < 0 || (size_t)n >= sizeof(work_parent)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdir_p(work_parent, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create '%s': %s",
			work_parent, strerror(-ret));
		goto out;
	}

	n = snprintf(stg.work_dir, sizeof(stg.work_dir),
		     "%s/rime-cask-XXXXXX", work_parent);
	if (n < 0 || (size_t)n >= sizeof(stg.work_dir)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(stg.work_dir);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create temp dir: %s",
			strerror(-ret));
		stg.work_dir[0] = '\0';
		goto out;
	}

	n = snprintf(stg.extract_dir, sizeof(stg.extract_dir),
		     "%s/extract", stg.work_dir);
	if (n < 0 || (size_t)n >= sizeof(stg.extract_dir)) {
		ret = -ENAMETOOLONG;
		goto out_clean;
	}
	n = snprintf(stg.mnt_root, sizeof(stg.mnt_root),
		     "%s/mnt", stg.work_dir);
	if (n < 0 || (size_t)n >= sizeof(stg.mnt_root)) {
		ret = -ENAMETOOLONG;
		goto out_clean;
	}

	ret = rime_fs_mkdir_p(stg.extract_dir, 0755);
	if (ret == 0)
		ret = rime_fs_mkdir_p(stg.mnt_root, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to prepare staging dirs: %s",
			strerror(-ret));
		goto out_clean;
	}

	if (fmt == FMT_DMG) {
		ret = stage_dmg_do(archive_path, artifact_rel, install_type,
				   &stg, err, err_cap);
	} else if (fmt == FMT_PKG) {
		ret = stage_raw_pkg_do(archive_path, artifact_rel,
				       &stg, err, err_cap);
	} else {
		ret = stage_archive_extract_do(archive_path, fmt, artifact_rel,
					       install_type, &stg,
					       err, err_cap);
	}
	if (ret < 0)
		goto out_clean;

	*out = stg;
	memset(&stg, 0, sizeof(stg));
out_clean:
	rime_cask_stage_cleanup(&stg);
out:
	return ret;
}

static int detach_target_do(const char *target, bool force)
{
	int ret = 0;
	struct rime_proc_opts opts;
	struct rime_proc_result res = { 0 };
	const char *argv_norm[4];
	const char *argv_force[5];

	memset(&opts, 0, sizeof(opts));
	if (force) {
		argv_force[0] = "/usr/bin/hdiutil";
		argv_force[1] = "detach";
		argv_force[2] = "-force";
		argv_force[3] = target;
		argv_force[4] = NULL;
		opts.argv = argv_force;
	} else {
		argv_norm[0] = "/usr/bin/hdiutil";
		argv_norm[1] = "detach";
		argv_norm[2] = target;
		argv_norm[3] = NULL;
		opts.argv = argv_norm;
	}

	ret = rime_proc_run(&opts, &res);
	if (ret == 0 && res.exit_code != 0)
		ret = -EIO;
	rime_proc_result_free(&res);
	return ret;
}

void rime_cask_stage_cleanup(struct rime_cask_stage *stage)
{
	size_t i;
	bool any_failed = false;

	if (!stage)
		goto out;

	for (i = 0; i < stage->mount_count; i++) {
		if (!stage->mount_points[i])
			continue;
		if (detach_target_do(stage->mount_points[i], false) < 0) {
			if (detach_target_do(stage->mount_points[i], true) < 0)
				any_failed = true;
		}
	}

	if (stage->is_dmg && stage->mnt_root[0] != '\0' &&
	    (stage->mount_count == 0 || any_failed)) {
		DIR *mdir = opendir(stage->mnt_root);

		if (mdir) {
			struct dirent *ent;

			while ((ent = readdir(mdir)) != NULL) {
				char child[PATH_MAX];
				int n;

				if (strcmp(ent->d_name, ".") == 0 ||
				    strcmp(ent->d_name, "..") == 0)
					continue;
				n = snprintf(child, sizeof(child), "%s/%s",
					     stage->mnt_root, ent->d_name);
				if (n < 0 || (size_t)n >= sizeof(child))
					continue;
				if (detach_target_do(child, false) < 0)
					(void)detach_target_do(child, true);
			}
			closedir(mdir);
		}
	}

	if ((any_failed || stage->mount_count == 0) &&
	    stage->dev_entry[0] != '\0')
		(void)detach_target_do(stage->dev_entry, true);

	rime_plist_mount_list_free(stage->mount_points, stage->mount_count);
	stage->mount_points = NULL;
	stage->mount_count = 0;

	if (stage->work_dir[0] != '\0')
		(void)rime_fs_rm_rf(stage->work_dir);

	memset(stage, 0, sizeof(*stage));
out:
	return;
}
