#include "macho/macho.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_MACHO_FILE_SIZE	(512U * 1024U * 1024U)
#define MAX_FAT_ARCH_COUNT	64U

static uint32_t read_u32(uint32_t v, bool swap)
{
	return swap ? OSSwapInt32(v) : v;
}

static uint32_t read_be32(uint32_t raw)
{
	return ntohl(raw);
}

static uint64_t read_be64(uint64_t raw)
{
	return OSSwapBigToHostInt64(raw);
}

static bool is_thin_magic(uint32_t magic, bool *is_64, bool *swap)
{
	bool ok = true;

	switch (magic) {
	case MH_MAGIC_64:
		*is_64 = true;
		*swap = false;
		break;
	case MH_CIGAM_64:
		*is_64 = true;
		*swap = true;
		break;
	case MH_MAGIC:
		*is_64 = false;
		*swap = false;
		break;
	case MH_CIGAM:
		*is_64 = false;
		*swap = true;
		break;
	default:
		ok = false;
		break;
	}

	return ok;
}

static bool is_fat_magic(uint32_t magic, bool *is_fat64)
{
	bool ok = false;

	if (magic == FAT_MAGIC || magic == FAT_CIGAM) {
		*is_fat64 = false;
		ok = true;
	} else if (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64) {
		*is_fat64 = true;
		ok = true;
	}

	return ok;
}

static int read_file_bytes_do(const char *path, uint8_t **out_buf,
			      size_t *out_len)
{
	int ret = 0;
	int fd = -1;
	struct stat st;
	uint8_t *buf = NULL;
	size_t size;
	size_t off = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	if (fstat(fd, &st) < 0) {
		ret = -errno;
		goto out_close;
	}

	if (!S_ISREG(st.st_mode)) {
		ret = -EINVAL;
		goto out_close;
	}

	if (st.st_size < 0 || (uint64_t)st.st_size > MAX_MACHO_FILE_SIZE) {
		ret = -EFBIG;
		goto out_close;
	}

	size = (size_t)st.st_size;
	if (size == 0) {
		ret = -EBADMSG;
		goto out_close;
	}

	buf = malloc(size);
	if (!buf) {
		ret = -ENOMEM;
		goto out_close;
	}

	while (off < size) {
		ssize_t n = read(fd, buf + off, size - off);

		if (n > 0) {
			off += (size_t)n;
		} else if (n == 0) {
			ret = -EIO;
			goto out_free;
		} else if (errno != EINTR) {
			ret = -errno;
			goto out_free;
		}
	}

	*out_buf = buf;
	*out_len = size;
	buf = NULL;

out_free:
	free(buf);
out_close:
	close(fd);
out:
	return ret;
}

static int dup_lc_str(const uint8_t *cmd_ptr, uint32_t cmdsize,
		      uint32_t str_off, char **out_str)
{
	int ret = 0;
	size_t max_len;
	size_t slen;
	const char *s;
	char *copy;

	if (str_off >= cmdsize) {
		ret = -EBADMSG;
		goto out;
	}

	s = (const char *)(cmd_ptr + str_off);
	max_len = (size_t)(cmdsize - str_off);
	slen = strnlen(s, max_len);
	if (slen == max_len) {
		ret = -EBADMSG;
		goto out;
	}

	copy = malloc(slen + 1);
	if (!copy) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(copy, s, slen);
	copy[slen] = '\0';
	*out_str = copy;
out:
	return ret;
}

static int slice_add_dep(struct rime_macho_slice *slice,
			 enum rime_macho_dep_kind kind, char *name)
{
	int ret = 0;
	struct rime_macho_dep *next;

	next = realloc(slice->deps,
		       (slice->n_deps + 1) * sizeof(*next));
	if (!next) {
		ret = -ENOMEM;
		goto out;
	}
	slice->deps = next;
	slice->deps[slice->n_deps].kind = kind;
	slice->deps[slice->n_deps].name = name;
	slice->n_deps++;
out:
	return ret;
}

static int slice_add_rpath(struct rime_macho_slice *slice, char *rpath)
{
	int ret = 0;
	char **next;

	next = realloc(slice->rpaths,
		       (slice->n_rpaths + 1) * sizeof(*next));
	if (!next) {
		ret = -ENOMEM;
		goto out;
	}
	slice->rpaths = next;
	slice->rpaths[slice->n_rpaths] = rpath;
	slice->n_rpaths++;
out:
	return ret;
}

static void free_slice_do(struct rime_macho_slice *slice)
{
	size_t i;

	free(slice->id_dylib);
	for (i = 0; i < slice->n_deps; i++)
		free(slice->deps[i].name);
	free(slice->deps);
	for (i = 0; i < slice->n_rpaths; i++)
		free(slice->rpaths[i]);
	free(slice->rpaths);
	memset(slice, 0, sizeof(*slice));
}

static bool map_dep_cmd(uint32_t cmd, enum rime_macho_dep_kind *out_kind)
{
	bool ok = true;

	switch (cmd) {
	case LC_LOAD_DYLIB:
		*out_kind = RIME_MACHO_DEP_LOAD;
		break;
	case LC_LOAD_WEAK_DYLIB:
		*out_kind = RIME_MACHO_DEP_WEAK;
		break;
	case LC_REEXPORT_DYLIB:
		*out_kind = RIME_MACHO_DEP_REEXPORT;
		break;
	case LC_LAZY_LOAD_DYLIB:
		*out_kind = RIME_MACHO_DEP_LAZY;
		break;
	case LC_LOAD_UPWARD_DYLIB:
		*out_kind = RIME_MACHO_DEP_UPWARD;
		break;
	default:
		ok = false;
		break;
	}

	return ok;
}

static int extract_dylib_name(const uint8_t *cmd_ptr, uint32_t cmd,
			      uint32_t cmdsize, bool swap, char **out_name)
{
	int ret = 0;
	uint32_t name_off;

	if (cmdsize < sizeof(struct dylib_command)) {
		ret = -EBADMSG;
		goto out;
	}

	if ((cmd == LC_LOAD_DYLIB || cmd == LC_LOAD_WEAK_DYLIB) &&
	    cmdsize >= sizeof(struct dylib_use_command)) {
		struct dylib_use_command duc;

		memcpy(&duc, cmd_ptr, sizeof(duc));
		if (read_u32(duc.marker, swap) == DYLIB_USE_MARKER) {
			name_off = read_u32(duc.nameoff, swap);
			ret = dup_lc_str(cmd_ptr, cmdsize, name_off, out_name);
			goto out;
		}
	}

	{
		struct dylib_command dc;

		memcpy(&dc, cmd_ptr, sizeof(dc));
		name_off = read_u32(dc.dylib.name.offset, swap);
		ret = dup_lc_str(cmd_ptr, cmdsize, name_off, out_name);
	}
out:
	return ret;
}

static int parse_slice_do(const uint8_t *buf, size_t slice_size,
			  struct rime_macho_slice *slice)
{
	int ret = 0;
	uint32_t magic;
	bool is_64 = false;
	bool swap = false;
	size_t hdr_size;
	uint32_t ncmds;
	uint32_t sizeofcmds;
	size_t cmd_end;
	size_t off;
	uint32_t i;

	memset(slice, 0, sizeof(*slice));

	if (slice_size < sizeof(uint32_t)) {
		ret = -EBADMSG;
		goto out;
	}

	memcpy(&magic, buf, sizeof(magic));
	if (!is_thin_magic(magic, &is_64, &swap)) {
		ret = -EBADMSG;
		goto out;
	}

	hdr_size = is_64 ? sizeof(struct mach_header_64) :
			   sizeof(struct mach_header);
	if (slice_size < hdr_size) {
		ret = -EBADMSG;
		goto out;
	}

	slice->is_64 = is_64;
	if (is_64) {
		struct mach_header_64 mh;

		memcpy(&mh, buf, sizeof(mh));
		slice->cputype = (int32_t)read_u32((uint32_t)mh.cputype, swap);
		slice->cpusubtype = (int32_t)read_u32((uint32_t)mh.cpusubtype,
						      swap);
		slice->filetype = read_u32(mh.filetype, swap);
		ncmds = read_u32(mh.ncmds, swap);
		sizeofcmds = read_u32(mh.sizeofcmds, swap);
	} else {
		struct mach_header mh;

		memcpy(&mh, buf, sizeof(mh));
		slice->cputype = (int32_t)read_u32((uint32_t)mh.cputype, swap);
		slice->cpusubtype = (int32_t)read_u32((uint32_t)mh.cpusubtype,
						      swap);
		slice->filetype = read_u32(mh.filetype, swap);
		ncmds = read_u32(mh.ncmds, swap);
		sizeofcmds = read_u32(mh.sizeofcmds, swap);
	}

	if ((size_t)sizeofcmds > slice_size - hdr_size) {
		ret = -EBADMSG;
		goto out;
	}

	cmd_end = hdr_size + (size_t)sizeofcmds;
	off = hdr_size;

	for (i = 0; i < ncmds; i++) {
		struct load_command lc;
		uint32_t cmd;
		uint32_t cmdsize;
		enum rime_macho_dep_kind dep_kind;

		if (off + sizeof(lc) > cmd_end) {
			ret = -EBADMSG;
			goto out_free;
		}
		memcpy(&lc, buf + off, sizeof(lc));
		cmd = read_u32(lc.cmd, swap);
		cmdsize = read_u32(lc.cmdsize, swap);

		if (cmdsize < sizeof(lc) || cmdsize > cmd_end - off) {
			ret = -EBADMSG;
			goto out_free;
		}

		if (cmd == LC_ID_DYLIB) {
			char *id = NULL;

			ret = extract_dylib_name(buf + off, cmd, cmdsize, swap,
						 &id);
			if (ret < 0)
				goto out_free;
			free(slice->id_dylib);
			slice->id_dylib = id;
		} else if (map_dep_cmd(cmd, &dep_kind)) {
			char *name = NULL;

			ret = extract_dylib_name(buf + off, cmd, cmdsize, swap,
						 &name);
			if (ret < 0)
				goto out_free;
			ret = slice_add_dep(slice, dep_kind, name);
			if (ret < 0) {
				free(name);
				goto out_free;
			}
		} else if (cmd == LC_RPATH) {
			struct rpath_command rc;
			char *rpath = NULL;
			uint32_t path_off;

			if (cmdsize < sizeof(rc)) {
				ret = -EBADMSG;
				goto out_free;
			}
			memcpy(&rc, buf + off, sizeof(rc));
			path_off = read_u32(rc.path.offset, swap);
			ret = dup_lc_str(buf + off, cmdsize, path_off, &rpath);
			if (ret < 0)
				goto out_free;
			ret = slice_add_rpath(slice, rpath);
			if (ret < 0) {
				free(rpath);
				goto out_free;
			}
		}

		off += cmdsize;
	}

	goto out;

out_free:
	free_slice_do(slice);
out:
	return ret;
}

static int parse_fat_do(const uint8_t *buf, size_t file_size, bool is_fat64,
			struct rime_macho_info *out)
{
	int ret = 0;
	struct fat_header fh;
	uint32_t nfat;
	size_t arch_size;
	size_t table_bytes;
	uint32_t i;

	if (file_size < sizeof(fh)) {
		ret = -EBADMSG;
		goto out;
	}

	memcpy(&fh, buf, sizeof(fh));
	nfat = read_be32(fh.nfat_arch);
	if (nfat == 0 || nfat > MAX_FAT_ARCH_COUNT) {
		ret = -EBADMSG;
		goto out;
	}

	arch_size = is_fat64 ? sizeof(struct fat_arch_64) :
			       sizeof(struct fat_arch);
	table_bytes = (size_t)nfat * arch_size;
	if (table_bytes > file_size - sizeof(fh)) {
		ret = -EBADMSG;
		goto out;
	}

	out->is_fat = true;
	out->slices = calloc(nfat, sizeof(*out->slices));
	if (!out->slices) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < nfat; i++) {
		uint64_t slice_off;
		uint64_t slice_len;
		const uint8_t *ent = buf + sizeof(fh) + (size_t)i * arch_size;

		if (is_fat64) {
			struct fat_arch_64 fa64;

			memcpy(&fa64, ent, sizeof(fa64));
			slice_off = read_be64(fa64.offset);
			slice_len = read_be64(fa64.size);
		} else {
			struct fat_arch fa32;

			memcpy(&fa32, ent, sizeof(fa32));
			slice_off = read_be32(fa32.offset);
			slice_len = read_be32(fa32.size);
		}

		if (slice_off > file_size || slice_len > file_size - slice_off) {
			ret = -EBADMSG;
			goto out_free;
		}

		ret = parse_slice_do(buf + slice_off, (size_t)slice_len,
				     &out->slices[out->n_slices]);
		if (ret < 0)
			goto out_free;
		out->n_slices++;
	}

	goto out;

out_free:
	rime_macho_info_free(out);
out:
	return ret;
}

int rime_macho_is_macho(const char *path, bool *out_is_macho)
{
	int ret = 0;
	int fd = -1;
	struct stat st;
	uint8_t hdr[16];
	ssize_t n;
	uint32_t magic;
	bool is_64 = false;
	bool swap = false;
	bool is_fat64 = false;

	if (!path || !out_is_macho) {
		ret = -EINVAL;
		goto out;
	}

	*out_is_macho = false;
	if (lstat(path, &st) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size < sizeof(uint32_t))
		goto out;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	n = read(fd, hdr, sizeof(hdr));
	close(fd);
	if (n < (ssize_t)sizeof(uint32_t))
		goto out;

	memcpy(&magic, hdr, sizeof(magic));
	if (is_thin_magic(magic, &is_64, &swap)) {
		*out_is_macho = true;
		goto out;
	}

	if (is_fat_magic(magic, &is_fat64) && n >= (ssize_t)sizeof(struct fat_header)) {
		struct fat_header fh;
		uint32_t nfat;
		size_t arch_size = is_fat64 ? sizeof(struct fat_arch_64) :
					      sizeof(struct fat_arch);

		memcpy(&fh, hdr, sizeof(fh));
		nfat = read_be32(fh.nfat_arch);
		if (nfat > 0 && nfat <= MAX_FAT_ARCH_COUNT &&
		    (uint64_t)st.st_size >= sizeof(fh) + (uint64_t)nfat * arch_size) {
			struct rime_macho_info info = { 0 };

			if (rime_macho_inspect(path, &info) == 0) {
				*out_is_macho = true;
				rime_macho_info_free(&info);
			}
		}
	}
out:
	return ret;
}

int rime_macho_inspect(const char *path, struct rime_macho_info *out)
{
	int ret = 0;
	uint8_t *buf = NULL;
	size_t len = 0;
	uint32_t magic;
	bool is_64 = false;
	bool swap = false;
	bool is_fat64 = false;

	if (!path || !out) {
		ret = -EINVAL;
		goto out;
	}

	memset(out, 0, sizeof(*out));
	ret = read_file_bytes_do(path, &buf, &len);
	if (ret < 0)
		goto out;

	if (len < sizeof(magic)) {
		ret = -EBADMSG;
		goto out_free;
	}

	memcpy(&magic, buf, sizeof(magic));
	if (is_fat_magic(magic, &is_fat64)) {
		ret = parse_fat_do(buf, len, is_fat64, out);
	} else if (is_thin_magic(magic, &is_64, &swap)) {
		out->is_fat = false;
		out->slices = calloc(1, sizeof(*out->slices));
		if (!out->slices) {
			ret = -ENOMEM;
			goto out_free;
		}
		ret = parse_slice_do(buf, len, &out->slices[0]);
		if (ret < 0) {
			free(out->slices);
			out->slices = NULL;
			goto out_free;
		}
		out->n_slices = 1;
	} else {
		ret = -EBADMSG;
	}

out_free:
	free(buf);
out:
	return ret;
}

void rime_macho_info_free(struct rime_macho_info *info)
{
	size_t i;

	if (!info)
		goto out;

	for (i = 0; i < info->n_slices; i++)
		free_slice_do(&info->slices[i]);

	free(info->slices);
	memset(info, 0, sizeof(*info));
out:
	return;
}

const char *rime_macho_dep_kind_str(enum rime_macho_dep_kind kind)
{
	const char *s = "unknown";

	switch (kind) {
	case RIME_MACHO_DEP_LOAD:
		s = "load";
		break;
	case RIME_MACHO_DEP_WEAK:
		s = "weak";
		break;
	case RIME_MACHO_DEP_REEXPORT:
		s = "reexport";
		break;
	case RIME_MACHO_DEP_LAZY:
		s = "lazy";
		break;
	case RIME_MACHO_DEP_UPWARD:
		s = "upward";
		break;
	}

	return s;
}
