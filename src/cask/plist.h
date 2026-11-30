#ifndef RIME_CASK_PLIST_H
#define RIME_CASK_PLIST_H

#include <stddef.h>

struct rime_plist_info {
	char *bundle_id;
	char *short_version;
	char *bundle_version;
};

int rime_plist_read_app(const char *app_bundle_path,
			struct rime_plist_info *out,
			char *err, size_t err_cap);
void rime_plist_info_free(struct rime_plist_info *info);

int rime_plist_parse_hdiutil_attach(const char *plist_text, size_t len,
				    char ***out_mounts, size_t *out_count,
				    char *out_dev_entry, size_t dev_cap,
				    char *err, size_t err_cap);
void rime_plist_mount_list_free(char **mounts, size_t count);

int rime_plist_parse_pkgutil_info(const char *plist_text, size_t len,
				  char *out_volume, size_t vol_cap,
				  char *out_location, size_t loc_cap,
				  char *err, size_t err_cap);

#endif /* RIME_CASK_PLIST_H */
