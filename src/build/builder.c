#include "build/builder.h"
#include "core/fs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct str_buf {
	char *data;
	size_t len;
	size_t cap;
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

static int sb_append(struct str_buf *sb, const char *s)
{
	int ret = 0;
	size_t slen = strlen(s);

	if (sb->len + slen + 1 > sb->cap) {
		size_t next_cap = sb->cap == 0 ? 256 : sb->cap * 2;
		char *next;

		while (next_cap < sb->len + slen + 1)
			next_cap *= 2;

		next = realloc(sb->data, next_cap);
		if (!next) {
			ret = -ENOMEM;
			goto out;
		}
		sb->data = next;
		sb->cap = next_cap;
	}

	memcpy(sb->data + sb->len, s, slen + 1);
	sb->len += slen;
out:
	return ret;
}

static int sb_append_sep(struct str_buf *sb, const char *sep, const char *s)
{
	int ret = 0;

	if (sb->len > 0) {
		ret = sb_append(sb, sep);
		if (ret < 0)
			goto out;
	}
	ret = sb_append(sb, s);
out:
	return ret;
}

static bool dir_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int detect_sdk_root(char *out, size_t cap, char *err, size_t err_cap)
{
	int ret = 0;
	static const char *const argv[] = {
		"/usr/bin/xcrun", "--show-sdk-path", NULL
	};
	static const char *const envp[] = {
		"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL
	};
	struct rime_proc_opts opts = {
		.argv = argv,
		.envp = envp,
		.use_path = false,
		.max_capture = 8192,
	};
	struct rime_proc_result res = { 0 };
	size_t len;

	ret = rime_proc_run(&opts, &res);
	if (ret < 0) {
		set_err(err, err_cap, "failed to invoke xcrun: %s",
			strerror(-ret));
		goto out;
	}

	if (res.term_signal != 0 || res.exit_code != 0 || !res.stdout_buf) {
		set_err(err, err_cap, "xcrun --show-sdk-path failed: %s",
			(res.stderr_buf && res.stderr_buf[0]) ?
			res.stderr_buf : "unknown error");
		ret = -EIO;
		goto out_free;
	}

	len = res.stdout_len;
	while (len > 0 && (res.stdout_buf[len - 1] == '\n' ||
			   res.stdout_buf[len - 1] == '\r' ||
			   res.stdout_buf[len - 1] == ' ')) {
		len--;
	}

	if (len == 0 || len >= cap) {
		set_err(err, err_cap, "invalid SDKROOT from xcrun");
		ret = len == 0 ? -ENOENT : -ENAMETOOLONG;
		goto out_free;
	}

	memcpy(out, res.stdout_buf, len);
	out[len] = '\0';

out_free:
	rime_proc_result_free(&res);
out:
	return ret;
}

static void make_dep_env_key(const char *dep_name, char *out, size_t cap)
{
	size_t i;
	size_t pos = 0;
	int n;

	n = snprintf(out, cap, "RIME_DEPS_");
	if (n < 0 || (size_t)n >= cap) {
		if (cap > 0)
			out[0] = '\0';
		goto out;
	}
	pos = (size_t)n;

	for (i = 0; dep_name[i] != '\0' && pos + 1 < cap; i++) {
		unsigned char c = (unsigned char)dep_name[i];

		if (isalnum(c))
			out[pos++] = (char)toupper(c);
		else
			out[pos++] = '_';
	}
	out[pos] = '\0';
out:
	return;
}

int rime_build_prepare_env(const struct rime_build_opts *opts,
			   const char *work_dir,
			   struct rime_env_list *out_env,
			   char *err, size_t err_cap)
{
	int ret = 0;
	char sdkroot[PATH_MAX];
	char home_dir[PATH_MAX];
	char tmp_dir[PATH_MAX];
	struct str_buf path_buf = { 0 };
	struct str_buf pkgcfg_buf = { 0 };
	struct str_buf cmake_buf = { 0 };
	struct str_buf cppflags_buf = { 0 };
	struct str_buf ldflags_buf = { 0 };
	size_t i;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!opts || !opts->recipe || !opts->identity || !opts->staging_dir ||
	    !work_dir || !out_env) {
		set_err(err, err_cap, "invalid arguments to rime_build_prepare_env");
		ret = -EINVAL;
		goto out;
	}

	rime_env_list_init(out_env);

	ret = detect_sdk_root(sdkroot, sizeof(sdkroot), err, err_cap);
	if (ret < 0)
		goto out;

	n = snprintf(home_dir, sizeof(home_dir), "%s/home", work_dir);
	if (n < 0 || (size_t)n >= sizeof(home_dir)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	n = snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", work_dir);
	if (n < 0 || (size_t)n >= sizeof(tmp_dir)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = sb_append(&ldflags_buf, "-Wl,-headerpad_max_install_names");
	if (ret < 0)
		goto out_free;

	for (i = 0; i < opts->n_deps; i++) {
		const struct rime_build_dep *d = &opts->deps[i];
		char sub[PATH_MAX];
		char env_key[128];

		if (!d->name || !d->kind || !d->store_path)
			continue;

		n = snprintf(sub, sizeof(sub), "%s/bin", d->store_path);
		if (n > 0 && (size_t)n < sizeof(sub) && dir_exists(sub)) {
			ret = sb_append_sep(&path_buf, ":", sub);
			if (ret < 0)
				goto out_free;
		}

		make_dep_env_key(d->name, env_key, sizeof(env_key));
		if (env_key[0] != '\0') {
			ret = rime_env_list_set(out_env, env_key, d->store_path);
			if (ret < 0)
				goto out_free;
		}

		if (strcmp(d->kind, "static") == 0 ||
		    strcmp(d->kind, "dynamic") == 0) {
			char flag[PATH_MAX + 8];

			n = snprintf(sub, sizeof(sub), "%s/lib/pkgconfig",
				     d->store_path);
			if (n > 0 && (size_t)n < sizeof(sub) && dir_exists(sub)) {
				ret = sb_append_sep(&pkgcfg_buf, ":", sub);
				if (ret < 0)
					goto out_free;
			}

			ret = sb_append_sep(&cmake_buf, ";", d->store_path);
			if (ret < 0)
				goto out_free;

			n = snprintf(sub, sizeof(sub), "%s/include",
				     d->store_path);
			if (n > 0 && (size_t)n < sizeof(sub) && dir_exists(sub)) {
				snprintf(flag, sizeof(flag), "-I%s", sub);
				ret = sb_append_sep(&cppflags_buf, " ", flag);
				if (ret < 0)
					goto out_free;
			}

			n = snprintf(sub, sizeof(sub), "%s/lib",
				     d->store_path);
			if (n > 0 && (size_t)n < sizeof(sub) && dir_exists(sub)) {
				snprintf(flag, sizeof(flag), "-L%s", sub);
				ret = sb_append_sep(&ldflags_buf, " ", flag);
				if (ret < 0)
					goto out_free;
			}
		}
	}

	ret = sb_append_sep(&path_buf, ":", "/usr/bin:/bin:/usr/sbin:/sbin");
	if (ret < 0)
		goto out_free;

	ret = rime_env_list_set(out_env, "PATH", path_buf.data);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "SDKROOT", sdkroot);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "HOME", home_dir);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "TMPDIR", tmp_dir);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "TERM", "dumb");
	if (ret == 0)
		ret = rime_env_list_set(out_env, "LANG", "C");
	if (ret == 0)
		ret = rime_env_list_set(out_env, "LC_ALL", "C");
	if (ret == 0)
		ret = rime_env_list_set(out_env, "LDFLAGS", ldflags_buf.data);
	if (ret == 0 && cppflags_buf.len > 0)
		ret = rime_env_list_set(out_env, "CPPFLAGS", cppflags_buf.data);
	if (ret == 0 && pkgcfg_buf.len > 0)
		ret = rime_env_list_set(out_env, "PKG_CONFIG_PATH",
					pkgcfg_buf.data);
	if (ret == 0 && cmake_buf.len > 0)
		ret = rime_env_list_set(out_env, "CMAKE_PREFIX_PATH",
					cmake_buf.data);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "RIME_PREFIX",
					opts->staging_dir);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "RIME_FINAL_PREFIX",
					opts->identity->store_path);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "RIME_STORE_ID",
					opts->identity->store_id);
	if (ret == 0)
		ret = rime_env_list_set(out_env, "RIME_ARCH", rime_host_arch());
	if (ret < 0)
		set_err(err, err_cap, "out of memory building environment");

out_free:
	free(path_buf.data);
	free(pkgcfg_buf.data);
	free(cmake_buf.data);
	free(cppflags_buf.data);
	free(ldflags_buf.data);
	if (ret < 0)
		rime_env_list_free(out_env);
out:
	return ret;
}

static int run_in_build_env(const char *const *argv, bool use_path,
			    const char *cwd, const struct rime_env_list *env,
			    const char *label, char *err, size_t err_cap)
{
	int ret = 0;
	struct rime_proc_opts popts = {
		.argv = argv,
		.envp = rime_env_list_envp(env),
		.cwd = cwd,
		.use_path = use_path,
		.max_capture = 1024U * 1024U,
	};
	struct rime_proc_result res = { 0 };

	ret = rime_proc_run(&popts, &res);
	if (ret < 0) {
		set_err(err, err_cap, "%s failed to spawn '%s': %s",
			label, argv[0], strerror(-ret));
		goto out;
	}

	if (res.term_signal != 0 || res.exit_code != 0) {
		const char *diag = (res.stderr_buf && res.stderr_buf[0]) ?
				   res.stderr_buf :
				   ((res.stdout_buf && res.stdout_buf[0]) ?
				    res.stdout_buf : "no output");
		set_err(err, err_cap, "%s failed (exit=%d sig=%d): %s",
			label, res.exit_code, res.term_signal, diag);
		ret = -EIO;
	}

	rime_proc_result_free(&res);
out:
	return ret;
}

static int run_shell_phase(const char *script, const char *cwd,
			   const struct rime_env_list *env, const char *phase,
			   char *err, size_t err_cap)
{
	const char *const argv[] = {
		"/bin/sh", "-eu", "-c", script, NULL
	};

	return run_in_build_env(argv, false, cwd, env, phase, err, err_cap);
}

static int extract_archive_do(const char *archive_path, const char *src_dir,
			      char *err, size_t err_cap)
{
	int ret = 0;
	const char *const argv[] = {
		"/usr/bin/tar", "-xf", archive_path, "-C", src_dir, NULL
	};
	static const char *const envp[] = {
		"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL
	};
	struct rime_proc_opts popts = {
		.argv = argv,
		.envp = envp,
		.use_path = false,
		.max_capture = 256U * 1024U,
	};
	struct rime_proc_result res = { 0 };

	ret = rime_proc_run(&popts, &res);
	if (ret < 0) {
		set_err(err, err_cap, "failed to invoke tar: %s",
			strerror(-ret));
		goto out;
	}

	if (res.term_signal != 0 || res.exit_code != 0) {
		set_err(err, err_cap, "tar extraction failed (exit=%d): %s",
			res.exit_code,
			(res.stderr_buf && res.stderr_buf[0]) ?
			res.stderr_buf : "unknown error");
		ret = -EIO;
	}

	rime_proc_result_free(&res);
out:
	return ret;
}

static int resolve_build_cwd(const char *src_dir, char *out_cwd, size_t cap,
			     char *err, size_t err_cap)
{
	int ret = 0;
	DIR *dir = NULL;
	struct dirent *ent;
	char only_entry[PATH_MAX] = { 0 };
	size_t count = 0;
	bool only_is_dir = false;
	int n;

	dir = opendir(src_dir);
	if (!dir) {
		ret = -errno;
		set_err(err, err_cap, "opendir failed on '%s': %s",
			src_dir, strerror(-ret));
		goto out;
	}

	for (;;) {
		char full[PATH_MAX];
		struct stat st;

		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno != 0)
				ret = -errno;
			break;
		}
		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0 ||
		    strcmp(ent->d_name, "__MACOSX") == 0)
			continue;

		count++;
		if (count == 1) {
			n = snprintf(full, sizeof(full), "%s/%s",
				     src_dir, ent->d_name);
			if (n < 0 || (size_t)n >= sizeof(full)) {
				ret = -ENAMETOOLONG;
				break;
			}
			if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
				only_is_dir = true;
				snprintf(only_entry, sizeof(only_entry), "%s",
					 full);
			}
		}
	}

	closedir(dir);
	if (ret < 0) {
		set_err(err, err_cap, "failed scanning extracted source dir");
		goto out;
	}

	if (count == 1 && only_is_dir) {
		if (strlen(only_entry) >= cap) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		snprintf(out_cwd, cap, "%s", only_entry);
	} else {
		if (strlen(src_dir) >= cap) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		snprintf(out_cwd, cap, "%s", src_dir);
	}
out:
	return ret;
}

static int run_cmake_preset(const struct rime_build_opts *opts,
			    const char *cwd, const struct rime_env_list *env,
			    char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe_build *bld = &opts->recipe->u.cli.build;
	char prefix_arg[PATH_MAX + 32];
	char name_dir_arg[PATH_MAX + 32];
	const char **cfg_argv = NULL;
	size_t idx = 0;
	size_t i;

	snprintf(prefix_arg, sizeof(prefix_arg),
		 "-DCMAKE_INSTALL_PREFIX=%s", opts->staging_dir);
	snprintf(name_dir_arg, sizeof(name_dir_arg),
		 "-DCMAKE_INSTALL_NAME_DIR=%s/lib",
		 opts->identity->store_path);

	cfg_argv = calloc(8 + bld->flags.count, sizeof(*cfg_argv));
	if (!cfg_argv) {
		ret = -ENOMEM;
		goto out;
	}
	idx = 0;
	cfg_argv[idx++] = "cmake";
	cfg_argv[idx++] = "-S";
	cfg_argv[idx++] = ".";
	cfg_argv[idx++] = "-B";
	cfg_argv[idx++] = "_rime_build";
	cfg_argv[idx++] = prefix_arg;
	cfg_argv[idx++] = name_dir_arg;
	for (i = 0; i < bld->flags.count; i++)
		cfg_argv[idx++] = bld->flags.items[i];
	cfg_argv[idx] = NULL;

	ret = run_in_build_env(cfg_argv, true, cwd, env, "cmake configure",
			       err, err_cap);
	free(cfg_argv);
	if (ret < 0)
		goto out;

	{
		const char *const build_argv[] = {
			"cmake", "--build", "_rime_build", "-j", NULL
		};

		ret = run_in_build_env(build_argv, true, cwd, env,
				       "cmake build", err, err_cap);
		if (ret < 0)
			goto out;
	}

	if (!bld->install) {
		const char *const inst_argv[] = {
			"cmake", "--install", "_rime_build", NULL
		};

		ret = run_in_build_env(inst_argv, true, cwd, env,
				       "cmake install", err, err_cap);
	}
out:
	return ret;
}

static int run_cargo_preset(const struct rime_build_opts *opts,
			    const char *cwd, const struct rime_env_list *env,
			    char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe_build *bld = &opts->recipe->u.cli.build;
	const char **argv = NULL;
	size_t idx = 0;
	size_t i;

	argv = calloc(8 + bld->flags.count, sizeof(*argv));
	if (!argv) {
		ret = -ENOMEM;
		goto out;
	}

	if (bld->install) {
		argv[idx++] = "cargo";
		argv[idx++] = "build";
		argv[idx++] = "--release";
		for (i = 0; i < bld->flags.count; i++)
			argv[idx++] = bld->flags.items[i];
		argv[idx] = NULL;
	} else {
		argv[idx++] = "cargo";
		argv[idx++] = "install";
		argv[idx++] = "--path";
		argv[idx++] = ".";
		argv[idx++] = "--root";
		argv[idx++] = opts->staging_dir;
		argv[idx++] = "--no-track";
		for (i = 0; i < bld->flags.count; i++)
			argv[idx++] = bld->flags.items[i];
		argv[idx] = NULL;
	}

	ret = run_in_build_env(argv, true, cwd, env, "cargo build",
			       err, err_cap);
	free(argv);
out:
	return ret;
}

static int run_meson_preset(const struct rime_build_opts *opts,
			    const char *cwd, const struct rime_env_list *env,
			    char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe_build *bld = &opts->recipe->u.cli.build;
	char prefix_arg[PATH_MAX + 16];
	const char **argv = NULL;
	size_t idx = 0;
	size_t i;

	snprintf(prefix_arg, sizeof(prefix_arg), "--prefix=%s",
		 opts->staging_dir);

	argv = calloc(5 + bld->flags.count, sizeof(*argv));
	if (!argv) {
		ret = -ENOMEM;
		goto out;
	}
	argv[idx++] = "meson";
	argv[idx++] = "setup";
	argv[idx++] = "_rime_build";
	argv[idx++] = prefix_arg;
	for (i = 0; i < bld->flags.count; i++)
		argv[idx++] = bld->flags.items[i];
	argv[idx] = NULL;

	ret = run_in_build_env(argv, true, cwd, env, "meson setup",
			       err, err_cap);
	free(argv);
	if (ret < 0)
		goto out;

	{
		const char *const comp_argv[] = {
			"meson", "compile", "-C", "_rime_build", NULL
		};

		ret = run_in_build_env(comp_argv, true, cwd, env,
				       "meson compile", err, err_cap);
		if (ret < 0)
			goto out;
	}

	if (!bld->install) {
		const char *const inst_argv[] = {
			"meson", "install", "-C", "_rime_build", NULL
		};

		ret = run_in_build_env(inst_argv, true, cwd, env,
				       "meson install", err, err_cap);
	}
out:
	return ret;
}

static int run_make_preset(const struct rime_build_opts *opts,
			   const char *cwd, const struct rime_env_list *env,
			   char *err, size_t err_cap)
{
	int ret = 0;
	const struct rime_recipe_build *bld = &opts->recipe->u.cli.build;
	char prefix_arg[PATH_MAX + 16];
	char cfg_path[PATH_MAX];
	char mk_path[PATH_MAX];
	struct stat st;
	bool has_makefile = false;
	bool used_configure = false;
	const char **argv = NULL;
	size_t idx = 0;
	size_t i;

	snprintf(mk_path, sizeof(mk_path), "%s/Makefile", cwd);
	if (stat(mk_path, &st) == 0 && S_ISREG(st.st_mode))
		has_makefile = true;
	if (!has_makefile) {
		snprintf(mk_path, sizeof(mk_path), "%s/makefile", cwd);
		if (stat(mk_path, &st) == 0 && S_ISREG(st.st_mode))
			has_makefile = true;
	}
	if (!has_makefile) {
		snprintf(mk_path, sizeof(mk_path), "%s/GNUmakefile", cwd);
		if (stat(mk_path, &st) == 0 && S_ISREG(st.st_mode)) {
			snprintf(cfg_path, sizeof(cfg_path), "%s/configure", cwd);
			if (stat(cfg_path, &st) != 0 || !S_ISREG(st.st_mode))
				has_makefile = true;
		}
	}

	if (!has_makefile) {
		snprintf(cfg_path, sizeof(cfg_path), "%s/configure", cwd);
		if (stat(cfg_path, &st) == 0 && S_ISREG(st.st_mode)) {
			char cfg_prefix[PATH_MAX + 16];
			const char *cfg_argv[3];

			snprintf(cfg_prefix, sizeof(cfg_prefix), "--prefix=%s",
				 opts->staging_dir);
			cfg_argv[0] = "./configure";
			cfg_argv[1] = cfg_prefix;
			cfg_argv[2] = NULL;

			ret = run_in_build_env(cfg_argv, true, cwd, env,
					       "configure", err, err_cap);
			if (ret < 0)
				goto out;
			used_configure = true;
		}
	}

	snprintf(prefix_arg, sizeof(prefix_arg), "PREFIX=%s",
		 opts->staging_dir);

	argv = calloc(4 + bld->flags.count, sizeof(*argv));
	if (!argv) {
		ret = -ENOMEM;
		goto out;
	}
	argv[idx++] = "make";
	if (!used_configure)
		argv[idx++] = prefix_arg;
	for (i = 0; i < bld->flags.count; i++)
		argv[idx++] = bld->flags.items[i];
	argv[idx] = NULL;

	ret = run_in_build_env(argv, true, cwd, env, "make build",
			       err, err_cap);
	free(argv);
	if (ret < 0)
		goto out;

	if (!bld->install) {
		const char *inst_argv[4];
		size_t inst_idx = 0;

		inst_argv[inst_idx++] = "make";
		if (!used_configure)
			inst_argv[inst_idx++] = prefix_arg;
		inst_argv[inst_idx++] = "install";
		inst_argv[inst_idx] = NULL;

		ret = run_in_build_env(inst_argv, true, cwd, env,
				       "make install", err, err_cap);
	}
out:
	return ret;
}

int rime_build_cli_package(const struct rime_build_opts *opts,
			   char *err, size_t err_cap)
{
	int ret = 0;
	char work_base[PATH_MAX];
	char work_dir[PATH_MAX];
	char src_dir[PATH_MAX];
	char home_dir[PATH_MAX];
	char tmp_dir[PATH_MAX];
	char build_cwd[PATH_MAX];
	struct rime_env_list env;
	bool work_created = false;
	bool env_init = false;
	const struct rime_recipe_build *bld;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!opts || !opts->recipe || !opts->paths || !opts->identity ||
	    !opts->archive_path || !opts->staging_dir) {
		set_err(err, err_cap, "invalid arguments to rime_build_cli_package");
		ret = -EINVAL;
		goto out;
	}

	if (opts->recipe->package.kind != RIME_RECIPE_CLI) {
		set_err(err, err_cap, "builder supports only cli recipes");
		ret = -EINVAL;
		goto out;
	}

	n = snprintf(work_base, sizeof(work_base), "%s/work",
		     opts->paths->cache_dir);
	if (n < 0 || (size_t)n >= sizeof(work_base)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdir_p(work_base, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create work dir '%s': %s",
			work_base, strerror(-ret));
		goto out;
	}

	n = snprintf(work_dir, sizeof(work_dir), "%s/rime-bld-XXXXXX",
		     work_base);
	if (n < 0 || (size_t)n >= sizeof(work_dir)) {
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdtemp(work_dir);
	if (ret < 0) {
		set_err(err, err_cap, "mkdtemp failed in '%s': %s",
			work_base, strerror(-ret));
		goto out;
	}
	work_created = true;

	snprintf(src_dir, sizeof(src_dir), "%s/src", work_dir);
	snprintf(home_dir, sizeof(home_dir), "%s/home", work_dir);
	snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", work_dir);

	ret = rime_fs_mkdir_p(src_dir, 0755);
	if (ret == 0)
		ret = rime_fs_mkdir_p(home_dir, 0755);
	if (ret == 0)
		ret = rime_fs_mkdir_p(tmp_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to prepare work subdirs: %s",
			strerror(-ret));
		goto out_cleanup;
	}

	ret = extract_archive_do(opts->archive_path, src_dir, err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = resolve_build_cwd(src_dir, build_cwd, sizeof(build_cwd),
				err, err_cap);
	if (ret < 0)
		goto out_cleanup;

	ret = rime_build_prepare_env(opts, work_dir, &env, err, err_cap);
	if (ret < 0)
		goto out_cleanup;
	env_init = true;

	bld = &opts->recipe->u.cli.build;

	if (bld->pre_build && bld->pre_build[0] != '\0') {
		ret = run_shell_phase(bld->pre_build, build_cwd, &env,
				      "pre_build", err, err_cap);
		if (ret < 0)
			goto out_cleanup;
	}

	if (bld->build && bld->build[0] != '\0') {
		ret = run_shell_phase(bld->build, build_cwd, &env,
				      "build", err, err_cap);
		if (ret < 0)
			goto out_cleanup;
	} else {
		switch (bld->preset) {
		case RIME_BUILD_CMAKE:
			ret = run_cmake_preset(opts, build_cwd, &env,
					       err, err_cap);
			break;
		case RIME_BUILD_CARGO:
			ret = run_cargo_preset(opts, build_cwd, &env,
					       err, err_cap);
			break;
		case RIME_BUILD_MESON:
			ret = run_meson_preset(opts, build_cwd, &env,
					       err, err_cap);
			break;
		case RIME_BUILD_MAKE:
			ret = run_make_preset(opts, build_cwd, &env,
					      err, err_cap);
			break;
		case RIME_BUILD_CUSTOM:
			break;
		}
		if (ret < 0)
			goto out_cleanup;
	}

	if (bld->install && bld->install[0] != '\0') {
		ret = run_shell_phase(bld->install, build_cwd, &env,
				      "install", err, err_cap);
	}

out_cleanup:
	if (env_init)
		rime_env_list_free(&env);
	if (work_created)
		(void)rime_fs_rm_rf(work_dir);
out:
	return ret;
}
