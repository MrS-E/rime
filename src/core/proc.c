#include "core/proc.h"

#include <AvailabilityMacros.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_MAX_CAPTURE	(4U * 1024U * 1024U)

extern char **environ;

struct capture_buf {
	char *data;
	size_t len;
	size_t cap;
	size_t limit;
};

void rime_env_list_init(struct rime_env_list *list)
{
	if (list)
		memset(list, 0, sizeof(*list));
}

void rime_env_list_free(struct rime_env_list *list)
{
	size_t i;

	if (!list)
		goto out;

	for (i = 0; i < list->count; i++)
		free(list->items[i]);

	free(list->items);
	memset(list, 0, sizeof(*list));
out:
	return;
}

static ssize_t env_find_index(const struct rime_env_list *list, const char *key,
			      size_t klen)
{
	ssize_t idx = -1;
	size_t i;

	for (i = 0; i < list->count; i++) {
		const char *entry = list->items[i];

		if (strncmp(entry, key, klen) == 0 && entry[klen] == '=') {
			idx = (ssize_t)i;
			break;
		}
	}

	return idx;
}

int rime_env_list_set(struct rime_env_list *list, const char *key,
		      const char *value)
{
	int ret = 0;
	size_t klen;
	size_t vlen;
	char *kv = NULL;
	ssize_t idx;

	if (!list || !key || key[0] == '\0' || strchr(key, '=') || !value) {
		ret = -EINVAL;
		goto out;
	}

	klen = strlen(key);
	vlen = strlen(value);
	kv = malloc(klen + 1 + vlen + 1);
	if (!kv) {
		ret = -ENOMEM;
		goto out;
	}

	memcpy(kv, key, klen);
	kv[klen] = '=';
	memcpy(kv + klen + 1, value, vlen + 1);

	idx = env_find_index(list, key, klen);
	if (idx >= 0) {
		free(list->items[idx]);
		list->items[idx] = kv;
		goto out;
	}

	if (list->count + 2 > list->cap) {
		size_t new_cap = list->cap == 0 ? 16 : list->cap * 2;
		char **new_items;

		while (new_cap < list->count + 2)
			new_cap *= 2;

		new_items = realloc(list->items, new_cap * sizeof(char *));
		if (!new_items) {
			ret = -ENOMEM;
			free(kv);
			goto out;
		}
		list->items = new_items;
		list->cap = new_cap;
	}

	list->items[list->count] = kv;
	list->count++;
	list->items[list->count] = NULL;
out:
	return ret;
}

int rime_env_list_unset(struct rime_env_list *list, const char *key)
{
	int ret = 0;
	size_t klen;
	ssize_t idx;

	if (!list || !key || key[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	klen = strlen(key);
	idx = env_find_index(list, key, klen);
	if (idx < 0)
		goto out;

	free(list->items[idx]);
	if ((size_t)idx + 1 < list->count) {
		memmove(&list->items[idx], &list->items[idx + 1],
			(list->count - (size_t)idx - 1) * sizeof(char *));
	}
	list->count--;
	list->items[list->count] = NULL;
out:
	return ret;
}

const char *const *rime_env_list_envp(const struct rime_env_list *list)
{
	static const char *const empty_env[] = { NULL };
	const char *const *res = empty_env;

	if (list && list->items)
		res = (const char *const *)list->items;

	return res;
}

static int set_cloexec_nonblock(int fd, bool nonblock)
{
	int ret = 0;
	int flags;

	if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
		ret = -errno;
		goto out;
	}

	if (nonblock) {
		flags = fcntl(fd, F_GETFL, 0);
		if (flags < 0) {
			ret = -errno;
			goto out;
		}
		if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
			ret = -errno;
	}
out:
	return ret;
}

static int create_pipe_pair(int fds[2], bool nonblock_parent_read)
{
	int ret = 0;

	if (pipe(fds) < 0) {
		ret = -errno;
		fds[0] = -1;
		fds[1] = -1;
		goto out;
	}

	ret = set_cloexec_nonblock(fds[0], nonblock_parent_read);
	if (ret < 0)
		goto out_close;

	ret = set_cloexec_nonblock(fds[1], !nonblock_parent_read);
	if (ret < 0)
		goto out_close;

	goto out;

out_close:
	close(fds[0]);
	close(fds[1]);
	fds[0] = -1;
	fds[1] = -1;
out:
	return ret;
}

static void close_fd_if_open(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static int capture_append(struct capture_buf *cb, const char *chunk,
			  size_t chunk_len)
{
	int ret = 0;
	size_t avail;
	size_t to_copy;

	if (cb->len >= cb->limit)
		goto out;

	avail = cb->limit - cb->len;
	to_copy = chunk_len < avail ? chunk_len : avail;

	if (cb->len + to_copy + 1 > cb->cap) {
		size_t new_cap = cb->cap == 0 ? 4096 : cb->cap * 2;
		char *new_data;

		while (new_cap < cb->len + to_copy + 1)
			new_cap *= 2;

		if (new_cap > cb->limit + 1)
			new_cap = cb->limit + 1;

		new_data = realloc(cb->data, new_cap);
		if (!new_data) {
			ret = -ENOMEM;
			goto out;
		}
		cb->data = new_data;
		cb->cap = new_cap;
	}

	memcpy(cb->data + cb->len, chunk, to_copy);
	cb->len += to_copy;
	cb->data[cb->len] = '\0';
out:
	return ret;
}

static int drain_fd_into(int fd, struct capture_buf *cb, bool *eof_out)
{
	int ret = 0;
	char tmp[8192];
	ssize_t n;

	*eof_out = false;
	for (;;) {
		n = read(fd, tmp, sizeof(tmp));
		if (n > 0) {
			ret = capture_append(cb, tmp, (size_t)n);
			if (ret < 0)
				goto out;
		} else if (n == 0) {
			*eof_out = true;
			break;
		} else if (errno == EINTR) {
			continue;
		} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			break;
		} else {
			ret = -errno;
			goto out;
		}
	}
out:
	return ret;
}

static int pump_io_do(int *in_wr, const char *stdin_data, size_t stdin_len,
		      int *out_rd, struct capture_buf *out_cb,
		      int *err_rd, struct capture_buf *err_cb)
{
	int ret = 0;
	size_t in_off = 0;

	while (*in_wr >= 0 || *out_rd >= 0 || *err_rd >= 0) {
		struct pollfd pfds[3];
		int nfds = 0;
		int idx_in = -1;
		int idx_out = -1;
		int idx_err = -1;
		int prc;

		if (*in_wr >= 0) {
			idx_in = nfds;
			pfds[nfds].fd = *in_wr;
			pfds[nfds].events = POLLOUT;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (*out_rd >= 0) {
			idx_out = nfds;
			pfds[nfds].fd = *out_rd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (*err_rd >= 0) {
			idx_err = nfds;
			pfds[nfds].fd = *err_rd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		prc = poll(pfds, (nfds_t)nfds, -1);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			goto out;
		}

		if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
			while (in_off < stdin_len) {
				ssize_t w = write(*in_wr, stdin_data + in_off,
						  stdin_len - in_off);
				if (w > 0) {
					in_off += (size_t)w;
				} else if (w < 0 && errno == EINTR) {
					continue;
				} else if (w < 0 && (errno == EAGAIN ||
						     errno == EWOULDBLOCK)) {
					break;
				} else if (w < 0 && errno == EPIPE) {
					in_off = stdin_len;
					break;
				} else {
					ret = w < 0 ? -errno : -EIO;
					goto out;
				}
			}
			if (in_off >= stdin_len)
				close_fd_if_open(in_wr);
		}

		if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
			bool eof = false;

			ret = drain_fd_into(*out_rd, out_cb, &eof);
			if (ret < 0)
				goto out;
			if (eof)
				close_fd_if_open(out_rd);
		}

		if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
			bool eof = false;

			ret = drain_fd_into(*err_rd, err_cb, &eof);
			if (ret < 0)
				goto out;
			if (eof)
				close_fd_if_open(err_rd);
		}
	}
out:
	return ret;
}

static int wait_child_do(pid_t pid, int *exit_code, int *term_signal)
{
	int ret = 0;
	int status = 0;
	pid_t w;

	for (;;) {
		w = waitpid(pid, &status, 0);
		if (w >= 0)
			break;
		if (errno != EINTR) {
			ret = -errno;
			goto out;
		}
	}

	if (WIFEXITED(status)) {
		*exit_code = WEXITSTATUS(status);
		*term_signal = 0;
	} else if (WIFSIGNALED(status)) {
		*exit_code = 128 + WTERMSIG(status);
		*term_signal = WTERMSIG(status);
	} else {
		*exit_code = -1;
		*term_signal = 0;
	}
out:
	return ret;
}

static int resolve_exec_in_envp(const char *cmd, const char *const *envp,
				char *out_path, size_t cap)
{
	int ret = -ENOENT;
	const char *path_val = NULL;
	const char *p;
	size_t i;

	for (i = 0; envp && envp[i] != NULL; i++) {
		if (strncmp(envp[i], "PATH=", 5) == 0) {
			path_val = envp[i] + 5;
			break;
		}
	}

	if (!path_val || path_val[0] == '\0')
		goto out;

	p = path_val;
	for (;;) {
		const char *colon = strchr(p, ':');
		size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
		char cand[PATH_MAX];
		struct stat st;
		int n;

		if (dir_len == 0)
			n = snprintf(cand, sizeof(cand), "./%s", cmd);
		else
			n = snprintf(cand, sizeof(cand), "%.*s/%s",
				     (int)dir_len, p, cmd);

		if (n > 0 && (size_t)n < sizeof(cand) &&
		    stat(cand, &st) == 0 && S_ISREG(st.st_mode) &&
		    access(cand, X_OK) == 0) {
			if ((size_t)n >= cap) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			memcpy(out_path, cand, (size_t)n + 1);
			ret = 0;
			goto out;
		}

		if (!colon)
			break;
		p = colon + 1;
	}
out:
	return ret;
}

int rime_proc_run(const struct rime_proc_opts *opts,
		  struct rime_proc_result *res)
{
	int ret = 0;
	int in_pipe[2] = { -1, -1 };
	int out_pipe[2] = { -1, -1 };
	int err_pipe[2] = { -1, -1 };
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t attr;
	bool fa_init = false;
	bool attr_init = false;
	bool has_stdin;
	int rc;
	pid_t pid = -1;
	bool spawned = false;
	struct sigaction sa_ign;
	struct sigaction sa_old;
	bool sig_saved = false;
	struct capture_buf out_cb = { 0 };
	struct capture_buf err_cb = { 0 };
	char *const *envp;

	if (!opts || !res || !opts->argv || !opts->argv[0]) {
		ret = -EINVAL;
		goto out;
	}

	memset(res, 0, sizeof(*res));
	res->exit_code = -1;

	out_cb.limit = opts->max_capture > 0 ? opts->max_capture : DEFAULT_MAX_CAPTURE;
	err_cb.limit = out_cb.limit;
	out_cb.data = calloc(1, 1);
	err_cb.data = calloc(1, 1);
	if (!out_cb.data || !err_cb.data) {
		ret = -ENOMEM;
		goto out_free;
	}
	out_cb.cap = 1;
	err_cb.cap = 1;

	has_stdin = opts->stdin_data != NULL && opts->stdin_len > 0;
	if (has_stdin) {
		ret = create_pipe_pair(in_pipe, false);
		if (ret < 0)
			goto out_free;
	}

	ret = create_pipe_pair(out_pipe, true);
	if (ret < 0)
		goto out_pipes;

	ret = create_pipe_pair(err_pipe, true);
	if (ret < 0)
		goto out_pipes;

	rc = posix_spawn_file_actions_init(&fa);
	if (rc != 0) {
		ret = -rc;
		goto out_pipes;
	}
	fa_init = true;

	if (has_stdin) {
		rc = posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
		if (rc == 0)
			rc = posix_spawn_file_actions_addclose(&fa, in_pipe[0]);
		if (rc == 0)
			rc = posix_spawn_file_actions_addclose(&fa, in_pipe[1]);
	} else {
		rc = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO,
						      "/dev/null", O_RDONLY, 0);
	}
	if (rc != 0) {
		ret = -rc;
		goto out_fa;
	}

	rc = posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
	if (rc == 0)
		rc = posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO);
	if (rc == 0)
		rc = posix_spawn_file_actions_addclose(&fa, out_pipe[0]);
	if (rc == 0)
		rc = posix_spawn_file_actions_addclose(&fa, out_pipe[1]);
	if (rc == 0)
		rc = posix_spawn_file_actions_addclose(&fa, err_pipe[0]);
	if (rc == 0)
		rc = posix_spawn_file_actions_addclose(&fa, err_pipe[1]);
	if (rc != 0) {
		ret = -rc;
		goto out_fa;
	}

	if (opts->cwd && opts->cwd[0] != '\0') {
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
		rc = posix_spawn_file_actions_addchdir(&fa, opts->cwd);
#else
		rc = posix_spawn_file_actions_addchdir_np(&fa, opts->cwd);
#endif
		if (rc != 0) {
			ret = -rc;
			goto out_fa;
		}
	}

	rc = posix_spawnattr_init(&attr);
	if (rc != 0) {
		ret = -rc;
		goto out_fa;
	}
	attr_init = true;

	rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
	if (rc != 0) {
		ret = -rc;
		goto out_attr;
	}

	envp = (char *const *)(opts->envp ? opts->envp : (const char *const *)environ);
	if (opts->use_path) {
		if (opts->envp && strchr(opts->argv[0], '/') == NULL) {
			char resolved_bin[PATH_MAX];

			ret = resolve_exec_in_envp(opts->argv[0], opts->envp,
						   resolved_bin,
						   sizeof(resolved_bin));
			if (ret < 0)
				goto out_attr;
			rc = posix_spawn(&pid, resolved_bin, &fa, &attr,
					 (char *const *)opts->argv, envp);
		} else {
			rc = posix_spawnp(&pid, opts->argv[0], &fa, &attr,
					  (char *const *)opts->argv, envp);
		}
	} else {
		rc = posix_spawn(&pid, opts->argv[0], &fa, &attr,
				 (char *const *)opts->argv, envp);
	}
	if (rc != 0) {
		ret = -rc;
		goto out_attr;
	}
	spawned = true;

	close_fd_if_open(&in_pipe[0]);
	close_fd_if_open(&out_pipe[1]);
	close_fd_if_open(&err_pipe[1]);

	memset(&sa_ign, 0, sizeof(sa_ign));
	sa_ign.sa_handler = SIG_IGN;
	if (sigaction(SIGPIPE, &sa_ign, &sa_old) == 0)
		sig_saved = true;

	ret = pump_io_do(&in_pipe[1], opts->stdin_data, opts->stdin_len,
			 &out_pipe[0], &out_cb, &err_pipe[0], &err_cb);

	if (sig_saved)
		(void)sigaction(SIGPIPE, &sa_old, NULL);

	close_fd_if_open(&in_pipe[1]);
	close_fd_if_open(&out_pipe[0]);
	close_fd_if_open(&err_pipe[0]);

	if (spawned) {
		int wret = wait_child_do(pid, &res->exit_code, &res->term_signal);

		if (ret == 0 && wret < 0)
			ret = wret;
	}

	if (ret == 0) {
		res->stdout_buf = out_cb.data;
		res->stdout_len = out_cb.len;
		res->stderr_buf = err_cb.data;
		res->stderr_len = err_cb.len;
		out_cb.data = NULL;
		err_cb.data = NULL;
	}

out_attr:
	if (attr_init)
		posix_spawnattr_destroy(&attr);
out_fa:
	if (fa_init)
		posix_spawn_file_actions_destroy(&fa);
out_pipes:
	close_fd_if_open(&in_pipe[0]);
	close_fd_if_open(&in_pipe[1]);
	close_fd_if_open(&out_pipe[0]);
	close_fd_if_open(&out_pipe[1]);
	close_fd_if_open(&err_pipe[0]);
	close_fd_if_open(&err_pipe[1]);
out_free:
	free(out_cb.data);
	free(err_cb.data);
out:
	return ret;
}

void rime_proc_result_free(struct rime_proc_result *res)
{
	if (!res)
		goto out;

	free(res->stdout_buf);
	free(res->stderr_buf);
	memset(res, 0, sizeof(*res));
	res->exit_code = -1;
out:
	return;
}
