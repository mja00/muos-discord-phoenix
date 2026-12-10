// Finds arm64 ADRP + ADD/LDR pairs that address one of a set of slots, for phoenix_patch.py.
// The scan walks about 50 million instructions, which takes minutes in Python on the device.
//
// Usage: phoenix-refscan FILE CODE_OFFSET CODE_SIZE CODE_ADDRESS < slots
// stdin: one hexadecimal slot address per line. stdout: "start end target" in hexadecimal per match.

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

static int compare(const void *a, const void *b) {
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}

static uint32_t word(const uint8_t *p) {
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(int argc, char **argv) {
	if (argc != 5) {
		fprintf(stderr, "usage: %s FILE CODE_OFFSET CODE_SIZE CODE_ADDRESS < slots\n", argv[0]);
		return 2;
	}
	uint64_t offset = strtoull(argv[2], NULL, 0), size = strtoull(argv[3], NULL, 0);
	int64_t address = (int64_t)strtoull(argv[4], NULL, 0);

	size_t count = 0, capacity = 64;
	uint64_t *slots = malloc(capacity * sizeof *slots);
	char line[64];
	while (slots && fgets(line, sizeof line, stdin)) {
		if (count == capacity) slots = realloc(slots, (capacity *= 2) * sizeof *slots);
		if (slots) slots[count++] = strtoull(line, NULL, 16);
	}
	if (!slots) return perror("malloc"), 1;
	qsort(slots, count, sizeof *slots, compare);

	int fd = open(argv[1], O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0) return perror(argv[1]), 1;
	if (offset + size > (uint64_t)st.st_size || size < 8) return fprintf(stderr, "code range outside file\n"), 1;
	const uint8_t *file = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	if (file == MAP_FAILED) return perror("mmap"), 1;
	madvise((void *)file, st.st_size, MADV_SEQUENTIAL);
	const uint8_t *code = file + offset;

	for (uint64_t at = 0; at + 8 <= size; at += 4) {
		uint32_t adrp = word(code + at);
		if ((adrp & 0x9f000000u) != 0x90000000u) continue;
		// ADRP forms the page address. A nearby ADD or LDR supplies the offset.
		int64_t pc = address + (int64_t)at;
		int32_t immediate = (int32_t)(((adrp >> 5) & 0x7ffff) * 4 + ((adrp >> 29) & 3));
		int64_t page = pc - pc % 4096 + (int64_t)((immediate << 11) >> 11) * 4096;
		uint32_t reg = adrp & 31;
		uint64_t end = at + 16 < size - 4 ? at + 16 : size - 4;
		for (uint64_t next = at + 4; next <= end; next += 4) {
			uint32_t partner = word(code + next);
			if (((partner >> 5) & 31) != reg) continue;
			uint32_t displacement = (partner >> 10) & 0xfff, opcode = partner & 0xffc00000u;
			if (opcode != 0x91000000u && opcode != 0xf9400000u) continue;
			uint64_t target = (uint64_t)(page + (opcode == 0xf9400000u ? displacement * 8 : displacement));
			if (bsearch(&target, slots, count, sizeof *slots, compare)) {
				printf("%" PRIx64 " %" PRIx64 " %" PRIx64 "\n", (uint64_t)pc, (uint64_t)(address + next + 4), target);
				break;
			}
		}
	}
	return fflush(stdout) ? 1 : 0;
}
