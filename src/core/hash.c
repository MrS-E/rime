#include "core/hash.h"

#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define HASH_IO_CHUNK_SIZE	65536

static void digest_to_hex(const unsigned char digest[RIME_SHA256_DIGEST_LEN],
			  char hex_out[RIME_SHA256_HEX_LEN + 1])
{
	static const char hex_chars[] = "0123456789abcdef";
	size_t i;

	for (i = 0; i < RIME_SHA256_DIGEST_LEN; i++) {
		hex_out[i * 2] = hex_chars[(digest[i] >> 4) & 0x0f];
		hex_out[i * 2 + 1] = hex_chars[digest[i] & 0x0f];
	}
	hex_out[RIME_SHA256_HEX_LEN] = '\0';
}

int rime_sha256_buf(const void *data, size_t len,
		    char hex_out[RIME_SHA256_HEX_LEN + 1])
{
	int ret = 0;
	CC_SHA256_CTX ctx;
	unsigned char digest[RIME_SHA256_DIGEST_LEN];
	const unsigned char *ptr = data;
	size_t remaining = len;

	if (!hex_out || (!data && len > 0)) {
		ret = -EINVAL;
		goto out;
	}

	CC_SHA256_Init(&ctx);
	while (remaining > 0) {
		CC_LONG chunk = remaining > (size_t)UINT32_MAX ?
				UINT32_MAX : (CC_LONG)remaining;

		CC_SHA256_Update(&ctx, ptr, chunk);
		ptr += chunk;
		remaining -= chunk;
	}
	CC_SHA256_Final(digest, &ctx);
	digest_to_hex(digest, hex_out);
out:
	return ret;
}

static int sha256_fd_do(int fd, char hex_out[RIME_SHA256_HEX_LEN + 1])
{
	int ret = 0;
	CC_SHA256_CTX ctx;
	unsigned char buf[HASH_IO_CHUNK_SIZE];
	unsigned char digest[RIME_SHA256_DIGEST_LEN];
	ssize_t n;

	CC_SHA256_Init(&ctx);
	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n > 0) {
			CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
		} else if (n == 0) {
			break;
		} else if (errno != EINTR) {
			ret = -errno;
			goto out;
		}
	}

	CC_SHA256_Final(digest, &ctx);
	digest_to_hex(digest, hex_out);
out:
	return ret;
}

int rime_sha256_file(const char *path,
		     char hex_out[RIME_SHA256_HEX_LEN + 1])
{
	int ret = 0;
	int fd = -1;

	if (!path || !hex_out) {
		ret = -EINVAL;
		goto out;
	}

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	ret = sha256_fd_do(fd, hex_out);
	close(fd);
out:
	return ret;
}

int rime_sha256_verify_file(const char *path, const char *expected_hex)
{
	int ret = 0;
	char actual[RIME_SHA256_HEX_LEN + 1];
	size_t i;

	if (!path || !expected_hex) {
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		unsigned char c = (unsigned char)expected_hex[i];

		if (c == '\0' || !isxdigit(c)) {
			ret = -EINVAL;
			goto out;
		}
	}
	if (expected_hex[RIME_SHA256_HEX_LEN] != '\0') {
		ret = -EINVAL;
		goto out;
	}

	ret = rime_sha256_file(path, actual);
	if (ret < 0)
		goto out;

	for (i = 0; i < RIME_SHA256_HEX_LEN; i++) {
		unsigned char a = (unsigned char)actual[i];
		unsigned char b = (unsigned char)tolower((unsigned char)expected_hex[i]);

		if (a != b) {
			ret = -EBADMSG;
			goto out;
		}
	}
out:
	return ret;
}
