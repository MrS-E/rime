#ifndef RIME_MACHO_MACHO_H
#define RIME_MACHO_MACHO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum rime_macho_dep_kind {
	RIME_MACHO_DEP_LOAD = 0,	/* LC_LOAD_DYLIB */
	RIME_MACHO_DEP_WEAK = 1,	/* LC_LOAD_WEAK_DYLIB */
	RIME_MACHO_DEP_REEXPORT = 2,	/* LC_REEXPORT_DYLIB */
	RIME_MACHO_DEP_LAZY = 3,	/* LC_LAZY_LOAD_DYLIB */
	RIME_MACHO_DEP_UPWARD = 4,	/* LC_LOAD_UPWARD_DYLIB */
};

struct rime_macho_dep {
	enum rime_macho_dep_kind kind;
	char *name;
};

struct rime_macho_slice {
	int32_t cputype;
	int32_t cpusubtype;
	uint32_t filetype;
	bool is_64;
	char *id_dylib;			/* NULL if no LC_ID_DYLIB */
	struct rime_macho_dep *deps;
	size_t n_deps;
	char **rpaths;
	size_t n_rpaths;
};

struct rime_macho_info {
	bool is_fat;
	struct rime_macho_slice *slices;
	size_t n_slices;
};

int rime_macho_is_macho(const char *path, bool *out_is_macho);
int rime_macho_inspect(const char *path, struct rime_macho_info *out);
void rime_macho_info_free(struct rime_macho_info *info);
const char *rime_macho_dep_kind_str(enum rime_macho_dep_kind kind);

#endif /* RIME_MACHO_MACHO_H */
