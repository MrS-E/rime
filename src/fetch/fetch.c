#include "fetch/fetch.h"
#include "core/fs.h"
#include "core/hash.h"

#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool curl_global_ready;

static void set_err(char *err, size_t err_cap, const char *fmt, ...)
{
	va_list ap;

	if (err && err_cap > 0) {
		va_start(ap, fmt);
		vsnprintf(err, err_cap, fmt, ap);
		va_end(ap);
	}
}

static int normalize_sha256(const char *hex, char out[RIME_SHA256_HEX_LEN + 1])
{
	int ret = 0;
	size_t i;

	if (!hex || strlen(hex) != RIME_SHA256_HEX_LEN) {
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		if (!isxdigit((unsigned char)hex[i])) {
			ret = -EINVAL;
			goto out;
		}
		out[i] = (char)tolower((unsigned char)hex[i]);
	}
	out[RIME_SHA256_HEX_LEN] = '\0';
out:
	return ret;
}

static void extract_safe_filename(const char *url, char *out, size_t cap)
{
	const char *q;
	const char *end;
	const char *slash;
	size_t len;
	size_t i;
	size_t w = 0;

	if (!url || cap < 2) {
		if (cap > 0)
			out[0] = '\0';
		goto out;
	}

	end = url + strlen(url);
	q = strpbrk(url, "?#");
	if (q && q < end)
		end = q;

	while (end > url && end[-1] == '/')
		end--;

	slash = end;
	while (slash > url && slash[-1] != '/')
		slash--;

	len = (size_t)(end - slash);
	for (i = 0; i < len && w + 1 < cap; i++) {
		unsigned char c = (unsigned char)slash[i];

		if (isalnum(c) || c == '.' || c == '_' || c == '-')
			out[w++] = (char)c;
		else
			out[w++] = '_';
	}
	out[w] = '\0';

	if (w == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
		snprintf(out, cap, "source.bin");
out:
	return;
}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	FILE *fp = userdata;

	return fwrite(ptr, size, nmemb, fp);
}

struct mem_buf {
	char *data;
	size_t len;
	size_t cap;
};

static size_t write_mem_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	struct mem_buf *mb = userdata;
	size_t total = size * nmemb;
	size_t ret = 0;
	char *new_data;
	size_t new_cap;

	if (size != 0 && total / size != nmemb)
		goto out;
	if (total > (size_t)(64 * 1024 * 1024) - mb->len)
		goto out;

	if (mb->len + total + 1 > mb->cap) {
		new_cap = mb->cap == 0 ? 4096 : mb->cap * 2;
		while (new_cap < mb->len + total + 1)
			new_cap *= 2;
		new_data = realloc(mb->data, new_cap);
		if (!new_data)
			goto out;
		mb->data = new_data;
		mb->cap = new_cap;
	}

	memcpy(mb->data + mb->len, ptr, total);
	mb->len += total;
	mb->data[mb->len] = '\0';
	ret = total;
out:
	return ret;
}

int rime_fetch_url_to_buf(const char *url, char **out_buf, size_t *out_len,
			  char *err, size_t err_cap)
{
	int ret = 0;
	CURL *curl = NULL;
	CURLcode crc;
	struct mem_buf mb = { NULL, 0, 0 };
	char curl_err[CURL_ERROR_SIZE];
	long http_code = 0;

	if (!url || !out_buf) {
		ret = -EINVAL;
		goto out;
	}
	*out_buf = NULL;
	if (out_len)
		*out_len = 0;

	if (!curl_global_ready) {
		if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
			set_err(err, err_cap, "curl_global_init failed");
			ret = -EIO;
			goto out;
		}
		curl_global_ready = true;
	}

	curl = curl_easy_init();
	if (!curl) {
		set_err(err, err_cap, "curl_easy_init failed");
		ret = -ENOMEM;
		goto out;
	}

	curl_err[0] = '\0';
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "rime/0.1");
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_mem_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &mb);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_err);

	crc = curl_easy_perform(curl);
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	if (crc != CURLE_OK) {
		set_err(err, err_cap, "fetch %s failed (HTTP %ld): %s",
			url, http_code,
			curl_err[0] ? curl_err : curl_easy_strerror(crc));
		ret = -EIO;
		goto out_cleanup;
	}

	if (!mb.data) {
		mb.data = strdup("");
		if (!mb.data) {
			ret = -ENOMEM;
			goto out_cleanup;
		}
	}

	*out_buf = mb.data;
	if (out_len)
		*out_len = mb.len;
	mb.data = NULL;

out_cleanup:
	free(mb.data);
	curl_easy_cleanup(curl);
out:
	return ret;
}

static int download_to_file_do(const char *url, const char *tmp_path,
			       char *err, size_t err_cap)
{
	int ret = 0;
	CURL *curl = NULL;
	CURLcode crc;
	FILE *fp = NULL;
	char curl_err[CURL_ERROR_SIZE];

	if (!curl_global_ready) {
		crc = curl_global_init(CURL_GLOBAL_DEFAULT);
		if (crc != CURLE_OK) {
			set_err(err, err_cap, "curl_global_init failed: %s",
				curl_easy_strerror(crc));
			ret = -EIO;
			goto out;
		}
		curl_global_ready = true;
	}

	fp = fopen(tmp_path, "wb");
	if (!fp) {
		ret = -errno;
		set_err(err, err_cap, "cannot open temp file '%s': %s",
			tmp_path, strerror(-ret));
		goto out;
	}

	curl = curl_easy_init();
	if (!curl) {
		set_err(err, err_cap, "curl_easy_init failed");
		ret = -ENOMEM;
		goto out_close;
	}

	curl_err[0] = '\0';
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "rime/0.1.0");
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_err);

	crc = curl_easy_perform(curl);
	if (crc != CURLE_OK) {
		set_err(err, err_cap, "download failed for '%s': %s",
			url, curl_err[0] ? curl_err : curl_easy_strerror(crc));
		ret = (crc == CURLE_FILE_COULDNT_READ_FILE) ? -ENOENT : -EIO;
		goto out_cleanup;
	}

	if (fflush(fp) != 0) {
		ret = -errno;
		set_err(err, err_cap, "flush failed for '%s': %s",
			tmp_path, strerror(-ret));
	}

out_cleanup:
	curl_easy_cleanup(curl);
out_close:
	if (fclose(fp) != 0 && ret == 0) {
		ret = -errno;
		set_err(err, err_cap, "close failed for '%s': %s",
			tmp_path, strerror(-ret));
	}
out:
	return ret;
}

int rime_fetch_source(const struct rime_paths *paths, const char *url,
		      const char *expected_sha256,
		      char *out_path, size_t out_cap,
		      char *err, size_t err_cap)
{
	int ret = 0;
	char sha_lower[RIME_SHA256_HEX_LEN + 1];
	char safe_name[128];
	char dl_dir[PATH_MAX];
	char cache_path[PATH_MAX];
	char tmp_path[PATH_MAX];
	struct stat st;
	int fd = -1;
	int n;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!paths || !url || url[0] == '\0' || !expected_sha256 ||
	    !out_path || out_cap == 0) {
		set_err(err, err_cap, "invalid arguments to rime_fetch_source");
		ret = -EINVAL;
		goto out;
	}
	out_path[0] = '\0';

	if (normalize_sha256(expected_sha256, sha_lower) < 0) {
		set_err(err, err_cap, "invalid expected sha256 '%s'",
			expected_sha256);
		ret = -EINVAL;
		goto out;
	}

	n = snprintf(dl_dir, sizeof(dl_dir), "%s/downloads", paths->cache_dir);
	if (n < 0 || (size_t)n >= sizeof(dl_dir)) {
		set_err(err, err_cap, "download cache path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	ret = rime_fs_mkdir_p(dl_dir, 0755);
	if (ret < 0) {
		set_err(err, err_cap, "failed to create cache dir '%s': %s",
			dl_dir, strerror(-ret));
		goto out;
	}

	extract_safe_filename(url, safe_name, sizeof(safe_name));
	n = snprintf(cache_path, sizeof(cache_path), "%s/%s-%s",
		     dl_dir, sha_lower, safe_name);
	if (n < 0 || (size_t)n >= sizeof(cache_path)) {
		n = snprintf(cache_path, sizeof(cache_path), "%s/%s",
			     dl_dir, sha_lower);
		if (n < 0 || (size_t)n >= sizeof(cache_path)) {
			set_err(err, err_cap, "cache path too long");
			ret = -ENAMETOOLONG;
			goto out;
		}
	}

	if (strlen(cache_path) >= out_cap) {
		set_err(err, err_cap, "output path buffer too small");
		ret = -ENAMETOOLONG;
		goto out;
	}

	if (lstat(cache_path, &st) == 0) {
		if (S_ISREG(st.st_mode) &&
		    rime_sha256_verify_file(cache_path, sha_lower) == 0) {
			snprintf(out_path, out_cap, "%s", cache_path);
			goto out;
		}
		(void)unlink(cache_path);
	}

	n = snprintf(tmp_path, sizeof(tmp_path), "%s/.tmp-XXXXXX", dl_dir);
	if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
		set_err(err, err_cap, "temp download path too long");
		ret = -ENAMETOOLONG;
		goto out;
	}

	fd = mkstemp(tmp_path);
	if (fd < 0) {
		ret = -errno;
		set_err(err, err_cap, "mkstemp failed in '%s': %s",
			dl_dir, strerror(-ret));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = download_to_file_do(url, tmp_path, err, err_cap);
	if (ret < 0)
		goto out_unlink;

	ret = rime_sha256_verify_file(tmp_path, sha_lower);
	if (ret < 0) {
		char actual[RIME_SHA256_HEX_LEN + 1] = { 0 };

		(void)rime_sha256_file(tmp_path, actual);
		set_err(err, err_cap,
			"sha256 mismatch for '%s': expected %s, got %s",
			url, sha_lower, actual[0] ? actual : "<error>");
		ret = -EBADMSG;
		goto out_unlink;
	}

	if (rename(tmp_path, cache_path) < 0) {
		ret = -errno;
		set_err(err, err_cap, "failed to move download to cache: %s",
			strerror(-ret));
		goto out_unlink;
	}

	snprintf(out_path, out_cap, "%s", cache_path);
	goto out;

out_unlink:
	(void)unlink(tmp_path);
out:
	return ret;
}
