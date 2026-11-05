/* Rewrite one ruleset5 STR5 store from MAP5 version 5 to version 6.
 * Input is read only. The entity section is copied unchanged.
 * This program is not linked into the daemons.
 *
 * usage: map5_5_to_map5_6 [--help] [--version] input output
 */

#include "map/map.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TOOL_VERSION "1"
#define MAP5_V5 5u
#define MAP5_V5_HDR 48u

_Static_assert(sizeof(struct proto_store5_hdr) == 16u, "store header");
_Static_assert(sizeof(struct proto_store5_section) == 24u, "store section");
_Static_assert(sizeof(struct proto_map5_chunk) == 32u, "map5 header");
_Static_assert(sizeof(struct proto_map5_cell) == 16u, "map5 cell");
_Static_assert(offsetof(struct proto_map5_chunk, generation) == 8u, "generation");
_Static_assert(offsetof(struct proto_map5_chunk, cell_count) == 20u, "cell count");

static const char *progname(const char *argv0)
{
	const char *slash;

	if (argv0 == NULL || argv0[0] == '\0')
		return "map5_5_to_map5_6";
	slash = strrchr(argv0, '/');
	if (slash == NULL || slash[1] == '\0')
		return argv0;
	return slash + 1;
}

static void usage(FILE *fp, const char *name)
{
	fprintf(fp,
		"usage: %s [--help] [--version] input output\n"
		"\n"
		"Rewrite a ruleset5 STR5 store from MAP5 version 5 to MAP5 version 6.\n"
		"The entity section is copied unchanged. input is left as it is.\n"
		"chunk_x, chunk_y, shard_id, and valid_through_unix_ns are dropped.\n",
		name);
}

static int read_file(const char *path, unsigned char **out, size_t *n)
{
	int fd;
	struct stat st;
	unsigned char *buf;
	size_t got;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0) {
		close(fd);
		return -1;
	}
	if (!S_ISREG(st.st_mode) || st.st_size < 0) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	if ((uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
		close(fd);
		errno = EFBIG;
		return -1;
	}
	buf = malloc((size_t)st.st_size);
	if (buf == NULL && st.st_size != 0) {
		close(fd);
		return -1;
	}
	got = 0;
	while (got < (size_t)st.st_size) {
		ssize_t nread = read(fd, buf + got, (size_t)st.st_size - got);

		if (nread < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return -1;
		}
		if (nread == 0)
			break;
		got += (size_t)nread;
	}
	close(fd);
	if (got != (size_t)st.st_size) {
		free(buf);
		errno = EIO;
		return -1;
	}
	*out = buf;
	*n = got;
	return 0;
}

static int write_file(const char *path, const unsigned char *buf, size_t n)
{
	int fd;
	size_t got;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	got = 0;
	while (got < n) {
		ssize_t wrote = write(fd, buf + got, n - got);

		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			unlink(path);
			return -1;
		}
		if (wrote == 0) {
			close(fd);
			unlink(path);
			errno = EIO;
			return -1;
		}
		got += (size_t)wrote;
	}
	if (fsync(fd) != 0) {
		close(fd);
		unlink(path);
		return -1;
	}
	if (close(fd) != 0) {
		unlink(path);
		return -1;
	}
	return 0;
}

static int same_file(const char *in, const char *out)
{
	char rin[PATH_MAX];
	char rout[PATH_MAX];

	if (strcmp(in, out) == 0)
		return 1;
	if (realpath(in, rin) == NULL)
		return 0;
	if (realpath(out, rout) == NULL)
		return 0;
	return strcmp(rin, rout) == 0;
}

static int ranges_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
	if (an == 0 || bn == 0)
		return 0;
	if (a <= b)
		return a + an > b;
	return b + bn > a;
}

static const char *split_store(const unsigned char *file, size_t n,
			       const unsigned char **cells, size_t *cells_n,
			       const unsigned char **ents, size_t *ents_n)
{
	struct proto_store5_hdr hdr;
	struct proto_store5_section sec[2];
	uint64_t off[2];
	uint64_t len[2];
	size_t dir;
	size_t p;
	unsigned i;
	int seen_cells = 0;
	int seen_ents = 0;

	if (n < sizeof hdr)
		return "short file";
	memcpy(&hdr, file, sizeof hdr);
	if (hdr.magic != PROTO_STORE5_MAGIC || hdr.version != PROTO_STORE5_VERSION)
		return "not an STR5 version 1 store";
	if (hdr.section_count != 2 || hdr.flags != 0 || hdr.reserved != 0)
		return "bad store directory";
	dir = sizeof hdr + sizeof sec;
	if (n < dir)
		return "short file";
	memcpy(sec, file + sizeof hdr, sizeof sec);
	for (i = 0; i < 2u; i++) {
		if (sec[i].reserved0 != 0 || sec[i].reserved1 != 0)
			return "bad store directory";
		if ((sec[i].offset & 7u) != 0 || sec[i].offset < dir)
			return "bad section offset";
		if (sec[i].length > n || sec[i].offset > (uint64_t)n - sec[i].length)
			return "section extends past the file";
		if (sec[i].type == (uint16_t)PROTO_STORE5_CELLS) {
			if (seen_cells)
				return "duplicate cells section";
			seen_cells = 1;
			*cells = file + (size_t)sec[i].offset;
			*cells_n = (size_t)sec[i].length;
		} else if (sec[i].type == (uint16_t)PROTO_STORE5_ENTITIES) {
			if (seen_ents)
				return "duplicate entity section";
			seen_ents = 1;
			*ents = file + (size_t)sec[i].offset;
			*ents_n = (size_t)sec[i].length;
		} else {
			return "unknown section";
		}
		off[i] = sec[i].offset;
		len[i] = sec[i].length;
	}
	if (!seen_cells || !seen_ents)
		return "missing section";
	if (ranges_overlap(off[0], len[0], off[1], len[1]))
		return "sections overlap";
	for (p = dir; p < n; p++) {
		int inside = 0;

		for (i = 0; i < 2u; i++) {
			if ((uint64_t)p >= off[i] && (uint64_t)p < off[i] + len[i])
				inside = 1;
		}
		if (!inside && file[p] != 0)
			return "nonzero gap";
	}
	return NULL;
}

static const char *convert(const unsigned char *file, size_t n,
			   unsigned char **out, size_t *out_n)
{
	const unsigned char *cells;
	const unsigned char *ents;
	const char *why;
	size_t cells_n;
	size_t ents_n;
	size_t payload;
	size_t new_cells_n;
	size_t ent_off;
	size_t total;
	uint32_t magic;
	uint16_t version;
	uint32_t flags;
	uint32_t cell_count;
	uint32_t objects_reserved;
	uint64_t generation;
	struct proto_obj5_chunk obj;
	struct proto_map5_chunk map;
	struct proto_store5_hdr hdr;
	struct proto_store5_section sec[2];
	unsigned char *buf;

	*out = NULL;
	*out_n = 0;
	cells_n = 0;
	ents_n = 0;
	why = split_store(file, n, &cells, &cells_n, &ents, &ents_n);
	if (why != NULL)
		return why;
	if (cells_n < MAP5_V5_HDR)
		return "short cells section";
	memcpy(&magic, cells, 4);
	memcpy(&version, cells + 4, 2);
	if (magic != PROTO_MAP5_MAGIC)
		return "cells section is not MAP5";
	if (version != MAP5_V5)
		return "cells section is not MAP5 version 5";
	memcpy(&flags, cells + 20, 4);
	memcpy(&generation, cells + 24, 8);
	memcpy(&cell_count, cells + 32, 4);
	memcpy(&objects_reserved, cells + 36, 4);
	if (objects_reserved != 0)
		return "cells count word is not zero";
	payload = (size_t)cell_count * sizeof(struct proto_map5_cell);
	if (cells_n != MAP5_V5_HDR + payload)
		return "cells section length does not match its header";
	if (ents_n < sizeof obj)
		return "short entity section";
	memcpy(&obj, ents, sizeof obj);
	if (obj.magic != PROTO_OBJ5_MAGIC || obj.version != PROTO_OBJ5_VERSION)
		return "entity section is not OBJ5 version 5";
	new_cells_n = sizeof map + payload;
	if (new_cells_n > SIZE_MAX - 64u)
		return "store too large";
	ent_off = 64u + new_cells_n;
	ent_off = (ent_off + 7u) & ~(size_t)7u;
	if (ents_n > SIZE_MAX - ent_off)
		return "store too large";
	total = ent_off + ents_n;
	buf = calloc(1, total == 0 ? 1 : total);
	if (buf == NULL)
		return "out of memory";
	memset(&hdr, 0, sizeof hdr);
	memset(sec, 0, sizeof sec);
	memset(&map, 0, sizeof map);
	hdr.magic = PROTO_STORE5_MAGIC;
	hdr.version = (uint16_t)PROTO_STORE5_VERSION;
	hdr.section_count = 2;
	sec[0].type = (uint16_t)PROTO_STORE5_CELLS;
	sec[0].offset = 64;
	sec[0].length = new_cells_n;
	sec[1].type = (uint16_t)PROTO_STORE5_ENTITIES;
	sec[1].offset = ent_off;
	sec[1].length = ents_n;
	map.magic = PROTO_MAP5_MAGIC;
	map.version = (uint16_t)PROTO_MAP5_VERSION;
	map.generation = generation;
	map.flags = flags;
	map.cell_count = cell_count;
	memcpy(buf, &hdr, sizeof hdr);
	memcpy(buf + sizeof hdr, sec, sizeof sec);
	memcpy(buf + 64, &map, sizeof map);
	memcpy(buf + 64 + sizeof map, cells + MAP5_V5_HDR, payload);
	memcpy(buf + ent_off, ents, ents_n);
	*out = buf;
	*out_n = total;
	return NULL;
}

int main(int argc, char **argv)
{
	const char *name;
	const char *in = NULL;
	const char *out = NULL;
	const char *why;
	unsigned char *file = NULL;
	unsigned char *rewritten = NULL;
	size_t n = 0;
	size_t out_n = 0;
	int i;

	name = progname(argc > 0 ? argv[0] : NULL);
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0) {
			usage(stdout, name);
			return 0;
		}
		if (strcmp(argv[i], "--version") == 0) {
			printf("%s %s\n", name, TOOL_VERSION);
			return 0;
		}
		if (strncmp(argv[i], "--", 2) == 0) {
			fprintf(stderr, "%s: unknown option %s\n", name, argv[i]);
			usage(stderr, name);
			return 1;
		}
		if (in == NULL)
			in = argv[i];
		else if (out == NULL)
			out = argv[i];
		else {
			fprintf(stderr, "%s: too many arguments\n", name);
			usage(stderr, name);
			return 1;
		}
	}
	if (in == NULL || out == NULL) {
		usage(stderr, name);
		return 1;
	}
	if (same_file(in, out)) {
		fprintf(stderr, "%s: input and output are the same file\n", name);
		return 1;
	}
	if (read_file(in, &file, &n) != 0) {
		fprintf(stderr, "%s: %s: %s\n", name, in, strerror(errno));
		return 1;
	}
	why = convert(file, n, &rewritten, &out_n);
	free(file);
	if (why != NULL) {
		fprintf(stderr, "%s: %s: %s\n", name, in, why);
		return 1;
	}
	if (write_file(out, rewritten, out_n) != 0) {
		fprintf(stderr, "%s: %s: %s\n", name, out, strerror(errno));
		free(rewritten);
		return 1;
	}
	free(rewritten);
	return 0;
}
