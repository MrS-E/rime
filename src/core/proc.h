#ifndef RIME_CORE_PROC_H
#define RIME_CORE_PROC_H

#include <stdbool.h>
#include <stddef.h>

struct rime_env_list {
	char **items;
	size_t count;
	size_t cap;
};

struct rime_proc_opts {
	const char *const *argv;	/* NULL-terminated, argv[0] required */
	const char *const *envp;	/* NULL => inherit current environ */
	const char *cwd;		/* NULL => inherit cwd */
	const char *stdin_data;		/* optional stdin bytes */
	size_t stdin_len;
	bool use_path;			/* true => posix_spawnp */
	size_t max_capture;		/* 0 => default 4 MiB */
};

struct rime_proc_result {
	int exit_code;
	int term_signal;
	char *stdout_buf;
	size_t stdout_len;
	char *stderr_buf;
	size_t stderr_len;
};

void rime_env_list_init(struct rime_env_list *list);
void rime_env_list_free(struct rime_env_list *list);
int rime_env_list_set(struct rime_env_list *list, const char *key,
		      const char *value);
int rime_env_list_unset(struct rime_env_list *list, const char *key);
const char *const *rime_env_list_envp(const struct rime_env_list *list);

int rime_proc_run(const struct rime_proc_opts *opts,
		  struct rime_proc_result *res);
void rime_proc_result_free(struct rime_proc_result *res);

#endif /* RIME_CORE_PROC_H */
