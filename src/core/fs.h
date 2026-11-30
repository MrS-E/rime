#ifndef RIME_CORE_FS_H
#define RIME_CORE_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

int rime_fs_mkdir_p(const char *path, mode_t mode);
int rime_fs_mkdir_parent(const char *file_path, mode_t mode);
int rime_fs_rm_rf(const char *path);
int rime_fs_symlink_atomic(const char *target, const char *link_path);
int rime_fs_mkdtemp(char *tmpl);
int rime_fs_exists(const char *path, bool *out_exists);
int rime_fs_read_file(const char *path, char **out_buf, size_t *out_len);
int rime_fs_write_file_atomic(const char *path, const void *data, size_t len,
			      mode_t mode);
int rime_fs_validate_contained_symlink(const char *root_dir,
				       const char *rel_path,
				       bool require_reg_target,
				       char *err, size_t err_cap);

#endif /* RIME_CORE_FS_H */
