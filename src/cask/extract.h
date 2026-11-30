#ifndef RIME_CASK_EXTRACT_H
#define RIME_CASK_EXTRACT_H

#include "core/scope.h"
#include "recipe/recipe.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

struct rime_cask_stage {
	char work_dir[PATH_MAX];
	char extract_dir[PATH_MAX];
	char mnt_root[PATH_MAX];
	char artifact_path[PATH_MAX];
	char **mount_points;
	size_t mount_count;
	char dev_entry[256];
	bool is_dmg;
};

int rime_cask_stage_archive(const struct rime_paths *paths,
			    const char *archive_path,
			    const char *artifact_rel,
			    enum rime_cask_install_type install_type,
			    struct rime_cask_stage *out,
			    char *err, size_t err_cap);
void rime_cask_stage_cleanup(struct rime_cask_stage *stage);

#endif /* RIME_CASK_EXTRACT_H */
