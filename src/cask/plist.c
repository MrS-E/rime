#include "cask/plist.h"
#include "core/fs.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static int cfstring_dup_utf8(CFStringRef str, char **out)
{
	int ret = 0;
	const char *fast;
	CFIndex len;
	CFIndex max_sz;
	char *buf = NULL;

	*out = NULL;
	if (!str || CFGetTypeID(str) != CFStringGetTypeID()) {
		ret = -EINVAL;
		goto out;
	}

	fast = CFStringGetCStringPtr(str, kCFStringEncodingUTF8);
	if (fast) {
		*out = strdup(fast);
		if (!*out)
			ret = -ENOMEM;
		goto out;
	}

	len = CFStringGetLength(str);
	max_sz = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8);
	if (max_sz < 0) {
		ret = -EINVAL;
		goto out;
	}

	buf = malloc((size_t)max_sz + 1);
	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}

	if (!CFStringGetCString(str, buf, max_sz + 1, kCFStringEncodingUTF8)) {
		free(buf);
		ret = -EINVAL;
		goto out;
	}

	*out = buf;
out:
	return ret;
}

static int read_optional_dict_str(CFDictionaryRef dict, CFStringRef key,
				  char **out, char *err, size_t err_cap,
				  const char *key_name)
{
	int ret = 0;
	CFTypeRef val;

	*out = NULL;
	val = CFDictionaryGetValue(dict, key);
	if (!val)
		goto out;

	if (CFGetTypeID(val) != CFStringGetTypeID()) {
		set_err(err, err_cap, "%s in Info.plist is not a string",
			key_name);
		ret = -EINVAL;
		goto out;
	}

	ret = cfstring_dup_utf8((CFStringRef)val, out);
	if (ret < 0)
		set_err(err, err_cap, "failed decoding %s from Info.plist",
			key_name);
out:
	return ret;
}

static int parse_info_plist_bytes_do(const char *buf, size_t len,
				     struct rime_plist_info *out,
				     char *err, size_t err_cap)
{
	int ret = 0;
	CFDataRef data = NULL;
	CFPropertyListRef plist = NULL;
	CFErrorRef cf_err = NULL;
	CFDictionaryRef dict;
	struct rime_plist_info info = { 0 };

	if (len > (size_t)LONG_MAX) {
		set_err(err, err_cap, "Info.plist exceeds maximum size");
		ret = -EFBIG;
		goto out;
	}

	data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,
					   (const UInt8 *)buf, (CFIndex)len,
					   kCFAllocatorNull);
	if (!data) {
		set_err(err, err_cap, "out of memory creating CFData");
		ret = -ENOMEM;
		goto out;
	}

	plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
					     kCFPropertyListImmutable,
					     NULL, &cf_err);
	if (!plist) {
		set_err(err, err_cap, "failed to parse Info.plist");
		ret = -EINVAL;
		goto out_cf;
	}

	if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		set_err(err, err_cap, "Info.plist root is not a dictionary");
		ret = -EINVAL;
		goto out_cf;
	}

	dict = (CFDictionaryRef)plist;

	ret = read_optional_dict_str(dict, CFSTR("CFBundleIdentifier"),
				     &info.bundle_id, err, err_cap,
				     "CFBundleIdentifier");
	if (ret < 0)
		goto out_free;

	if (!info.bundle_id || info.bundle_id[0] == '\0') {
		set_err(err, err_cap,
			"Info.plist is missing required CFBundleIdentifier");
		ret = -EINVAL;
		goto out_free;
	}

	ret = read_optional_dict_str(dict, CFSTR("CFBundleShortVersionString"),
				     &info.short_version, err, err_cap,
				     "CFBundleShortVersionString");
	if (ret < 0)
		goto out_free;

	ret = read_optional_dict_str(dict, CFSTR("CFBundleVersion"),
				     &info.bundle_version, err, err_cap,
				     "CFBundleVersion");
	if (ret < 0)
		goto out_free;

	*out = info;
	memset(&info, 0, sizeof(info));

out_free:
	rime_plist_info_free(&info);
out_cf:
	if (cf_err)
		CFRelease(cf_err);
	if (plist)
		CFRelease(plist);
	if (data)
		CFRelease(data);
out:
	return ret;
}

int rime_plist_read_app(const char *app_bundle_path,
			struct rime_plist_info *out,
			char *err, size_t err_cap)
{
	int ret = 0;
	char plist_path[PATH_MAX];
	char *buf = NULL;
	size_t len = 0;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!app_bundle_path || app_bundle_path[0] == '\0' || !out) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	memset(out, 0, sizeof(*out));

	ret = rime_fs_validate_contained_symlink(app_bundle_path,
						 "Contents/Info.plist",
						 true, err, err_cap);
	if (ret < 0)
		goto out;

	n = snprintf(plist_path, sizeof(plist_path), "%s/Contents/Info.plist",
		     app_bundle_path);
	if (n < 0 || (size_t)n >= sizeof(plist_path)) {
		set_err(err, err_cap, "Info.plist path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_read_file(plist_path, &buf, &len);
	if (ret < 0) {
		set_err(err, err_cap, "failed to read '%s': %s",
			plist_path, strerror(-ret));
		goto out;
	}

	ret = parse_info_plist_bytes_do(buf, len, out, err, err_cap);
	free(buf);
out:
	return ret;
}

void rime_plist_info_free(struct rime_plist_info *info)
{
	if (!info)
		goto out;

	free(info->bundle_id);
	free(info->short_version);
	free(info->bundle_version);
	memset(info, 0, sizeof(*info));
out:
	return;
}

static const char *find_plist_start(const char *text, size_t len)
{
	const char *xml = NULL;
	const char *p;

	if (!text || len == 0)
		goto out;

	for (p = text; (size_t)(p - text) < len; p++) {
		size_t rem = len - (size_t)(p - text);

		if (rem >= 5 && memcmp(p, "<?xml", 5) == 0) {
			xml = p;
			break;
		}
		if (rem >= 6 && memcmp(p, "<plist", 6) == 0) {
			xml = p;
			break;
		}
	}
out:
	return xml;
}

int rime_plist_parse_hdiutil_attach(const char *plist_text, size_t len,
				    char ***out_mounts, size_t *out_count,
				    char *out_dev_entry, size_t dev_cap,
				    char *err, size_t err_cap)
{
	int ret = 0;
	const char *xml_start;
	size_t xml_len;
	CFDataRef data = NULL;
	CFPropertyListRef plist = NULL;
	CFErrorRef cf_err = NULL;
	CFDictionaryRef dict;
	CFTypeRef entities_ref;
	CFArrayRef entities;
	CFIndex n_entities;
	CFIndex i;
	char **mounts = NULL;
	size_t count = 0;
	size_t cap = 0;
	bool dev_set = false;

	if (err && err_cap > 0)
		err[0] = '\0';
	if (out_dev_entry && dev_cap > 0)
		out_dev_entry[0] = '\0';

	if (!plist_text || !out_mounts || !out_count) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}
	*out_mounts = NULL;
	*out_count = 0;

	xml_start = find_plist_start(plist_text, len);
	if (!xml_start) {
		set_err(err, err_cap,
			"hdiutil attach output did not contain XML plist");
		ret = -EINVAL;
		goto out;
	}
	xml_len = len - (size_t)(xml_start - plist_text);
	if (xml_len > (size_t)LONG_MAX) {
		ret = -EFBIG;
		goto out;
	}

	data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,
					   (const UInt8 *)xml_start,
					   (CFIndex)xml_len,
					   kCFAllocatorNull);
	if (!data) {
		ret = -ENOMEM;
		goto out;
	}

	plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
					     kCFPropertyListImmutable,
					     NULL, &cf_err);
	if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		set_err(err, err_cap, "failed to parse hdiutil attach plist");
		ret = -EINVAL;
		goto out_cf;
	}

	dict = (CFDictionaryRef)plist;
	entities_ref = CFDictionaryGetValue(dict, CFSTR("system-entities"));
	if (!entities_ref ||
	    CFGetTypeID(entities_ref) != CFArrayGetTypeID()) {
		set_err(err, err_cap,
			"hdiutil plist missing system-entities array");
		ret = -EINVAL;
		goto out_cf;
	}

	entities = (CFArrayRef)entities_ref;
	n_entities = CFArrayGetCount(entities);
	for (i = 0; i < n_entities; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(entities, i);
		CFDictionaryRef ed;
		CFTypeRef mp_ref;
		CFTypeRef dev_ref;
		char *mp_str = NULL;

		if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID())
			continue;
		ed = (CFDictionaryRef)item;

		if (out_dev_entry && dev_cap > 0 && !dev_set) {
			dev_ref = CFDictionaryGetValue(ed, CFSTR("dev-entry"));
			if (dev_ref &&
			    CFGetTypeID(dev_ref) == CFStringGetTypeID()) {
				char *dev_str = NULL;

				if (cfstring_dup_utf8((CFStringRef)dev_ref,
						      &dev_str) == 0 &&
				    dev_str && dev_str[0] != '\0') {
					snprintf(out_dev_entry, dev_cap,
						 "%s", dev_str);
					dev_set = true;
				}
				free(dev_str);
			}
		}

		mp_ref = CFDictionaryGetValue(ed, CFSTR("mount-point"));
		if (!mp_ref)
			continue;
		if (CFGetTypeID(mp_ref) != CFStringGetTypeID())
			continue;

		ret = cfstring_dup_utf8((CFStringRef)mp_ref, &mp_str);
		if (ret < 0)
			goto out_free;
		if (mp_str[0] == '\0') {
			free(mp_str);
			continue;
		}

		if (count == cap) {
			size_t next_cap = cap == 0 ? 4 : cap * 2;
			char **next = realloc(mounts,
					      next_cap * sizeof(*next));

			if (!next) {
				free(mp_str);
				ret = -ENOMEM;
				goto out_free;
			}
			mounts = next;
			cap = next_cap;
		}
		mounts[count++] = mp_str;
	}

	if (count == 0) {
		set_err(err, err_cap,
			"hdiutil attach did not mount any volume");
		ret = -ENOENT;
		goto out_free;
	}

	*out_mounts = mounts;
	*out_count = count;
	mounts = NULL;
	count = 0;

out_free:
	rime_plist_mount_list_free(mounts, count);
out_cf:
	if (cf_err)
		CFRelease(cf_err);
	if (plist)
		CFRelease(plist);
	if (data)
		CFRelease(data);
out:
	return ret;
}

void rime_plist_mount_list_free(char **mounts, size_t count)
{
	size_t i;

	if (!mounts)
		goto out;

	for (i = 0; i < count; i++)
		free(mounts[i]);
	free(mounts);
out:
	return;
}

int rime_plist_parse_pkgutil_info(const char *plist_text, size_t len,
				  char *out_volume, size_t vol_cap,
				  char *out_location, size_t loc_cap,
				  char *err, size_t err_cap)
{
	int ret = 0;
	const char *xml_start;
	size_t xml_len;
	CFDataRef data = NULL;
	CFPropertyListRef plist = NULL;
	CFErrorRef cf_err = NULL;
	CFDictionaryRef dict;
	char *vol = NULL;
	char *loc = NULL;

	if (err && err_cap > 0)
		err[0] = '\0';
	if (out_volume && vol_cap > 0)
		out_volume[0] = '\0';
	if (out_location && loc_cap > 0)
		out_location[0] = '\0';

	if (!plist_text || !out_volume || vol_cap == 0 ||
	    !out_location || loc_cap == 0) {
		set_err(err, err_cap, "invalid arguments");
		ret = -EINVAL;
		goto out;
	}

	xml_start = find_plist_start(plist_text, len);
	if (!xml_start) {
		set_err(err, err_cap,
			"pkgutil --pkg-info-plist output did not contain XML plist");
		ret = -EINVAL;
		goto out;
	}
	xml_len = len - (size_t)(xml_start - plist_text);
	if (xml_len > (size_t)LONG_MAX) {
		ret = -EFBIG;
		goto out;
	}

	data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,
					   (const UInt8 *)xml_start,
					   (CFIndex)xml_len,
					   kCFAllocatorNull);
	if (!data) {
		ret = -ENOMEM;
		goto out;
	}

	plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
					     kCFPropertyListImmutable,
					     NULL, &cf_err);
	if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		set_err(err, err_cap, "failed to parse pkgutil info plist");
		ret = -EINVAL;
		goto out_cf;
	}

	dict = (CFDictionaryRef)plist;

	ret = read_optional_dict_str(dict, CFSTR("volume"),
				     &vol, err, err_cap, "volume");
	if (ret < 0)
		goto out_free;
	if (!vol || vol[0] == '\0') {
		set_err(err, err_cap, "pkgutil plist missing volume");
		ret = -EINVAL;
		goto out_free;
	}

	ret = read_optional_dict_str(dict, CFSTR("install-location"),
				     &loc, err, err_cap, "install-location");
	if (ret < 0)
		goto out_free;

	if (strlen(vol) >= vol_cap) {
		ret = -ENAMETOOLONG;
		goto out_free;
	}
	strcpy(out_volume, vol);

	if (loc) {
		if (strlen(loc) >= loc_cap) {
			ret = -ENAMETOOLONG;
			goto out_free;
		}
		strcpy(out_location, loc);
	}

out_free:
	free(vol);
	free(loc);
out_cf:
	if (cf_err)
		CFRelease(cf_err);
	if (plist)
		CFRelease(plist);
	if (data)
		CFRelease(data);
out:
	return ret;
}
