#ifndef RIME_RECIPE_RECIPE_H
#define RIME_RECIPE_RECIPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum rime_recipe_kind {
	RIME_RECIPE_CLI = 0,
	RIME_RECIPE_CASK = 1,
};

enum rime_build_preset {
	RIME_BUILD_CARGO = 0,
	RIME_BUILD_CMAKE = 1,
	RIME_BUILD_MESON = 2,
	RIME_BUILD_MAKE = 3,
	RIME_BUILD_CUSTOM = 4,
};

enum rime_cask_install_type {
	RIME_CASK_APP = 0,
	RIME_CASK_PKG = 1,
};

struct rime_str_list {
	char **items;
	size_t count;
};

struct rime_recipe_package {
	char *name;
	enum rime_recipe_kind kind;
	char *upstream_version;
	int64_t revision;
	char *license;
	char *description;
	char *homepage;
};

struct rime_recipe_source {
	char *url;
	char *sha256;
	char *importer;
	char *origin_ref;
};

struct rime_recipe_deps {
	struct rime_str_list build;
	struct rime_str_list static_deps;
	struct rime_str_list dynamic;
};

struct rime_recipe_build {
	enum rime_build_preset preset;
	struct rime_str_list flags;
	char *pre_build;
	char *build;
	char *install;
};

struct rime_recipe_outputs {
	struct rime_str_list bins;
};

struct rime_recipe_cask {
	enum rime_cask_install_type install_type;
	char *artifact;
	bool auto_updates;
	struct rime_str_list pkgutil_ids;
	struct rime_str_list delete_paths;
	struct rime_str_list binaries;
	struct rime_str_list zap;
};

struct rime_recipe {
	struct rime_recipe_package package;
	struct rime_recipe_source source;
	union {
		struct {
			struct rime_recipe_deps deps;
			struct rime_recipe_build build;
			struct rime_recipe_outputs outputs;
		} cli;
		struct rime_recipe_cask cask;
	} u;
};

void rime_recipe_init(struct rime_recipe *recipe, enum rime_recipe_kind kind);
void rime_recipe_free(struct rime_recipe *recipe);

int rime_str_list_push(struct rime_str_list *list, const char *val);
void rime_str_list_free(struct rime_str_list *list);

int rime_recipe_validate(const struct rime_recipe *recipe,
			 char *err, size_t err_cap);

int rime_recipe_load_string(const char *toml_text, struct rime_recipe *out,
			    char *err, size_t err_cap);
int rime_recipe_load_file(const char *path, struct rime_recipe *out,
			  char *err, size_t err_cap);

int rime_recipe_serialize(const struct rime_recipe *recipe,
			  char **out_toml, size_t *out_len,
			  char *err, size_t err_cap);
int rime_recipe_write_file(const char *path, const struct rime_recipe *recipe,
			   char *err, size_t err_cap);

const char *rime_recipe_kind_str(enum rime_recipe_kind kind);
const char *rime_build_preset_str(enum rime_build_preset preset);
const char *rime_cask_install_type_str(enum rime_cask_install_type type);

#endif /* RIME_RECIPE_RECIPE_H */
