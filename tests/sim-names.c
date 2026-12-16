/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Host test (runs on any architecture) of dyld3/shared-cache/dyld_sim_names.h.
 * The call that replaces dyld_sim's install name call is checked against an
 * independent decoder of MOVZ, MOVK and BLR written from the Arm Architecture
 * Reference Manual for A-profile (DDI 0487), and run by a tiny interpreter:
 * x16 must end up holding the hook's address and BLR must call through it.
 * BL targets are checked too, and the memo table for hits, misses, values not yet published, rejected values and a
 * full probe window.
 *
 * Given the path of a dyld_sim, its segments are laid out as useSimulatorDyld
 * maps them (vmaddr-relative, file bytes then zero fill), and matchesPath,
 * Loader::header and Header::installName must be found and pass the guard; a
 * changed instruction must make the guard fail.
 *
 * On arm64 Linux (natively or under qemu-aarch64) the test also runs dyld_sim's
 * own JustInTimeLoader::matchesPath on fake loaders and dylib headers before
 * and after the call site is replaced: every answer must be the same, cache
 * dylibs must reach the original installName once, others every time.
 *
 * cc -I dyld3/shared-cache tests/sim-names.c -o t && ./t [path/to/dyld_sim]
 * aarch64-linux-gnu-gcc -static -ffixed-x18 -I dyld3/shared-cache tests/sim-names.c -o t && qemu-aarch64 ./t dyld_sim
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dyld_sim_names.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

/* ---- decoder from DDI 0487: C6.2.226 MOVZ, C6.2.225 MOVK, C6.2.35 BLR ---- */
static int run_call(const uint32_t* insns, size_t count, uint64_t* called)
{
	uint64_t x[32] = { 0 };
	for ( size_t i = 0; i < count; ++i ) {
		uint32_t insn = insns[i];
		uint32_t rd = insn & 31, hw = (insn >> 21) & 3, imm16 = (insn >> 5) & 0xffff;
		if ( (insn >> 23) == 0x1a5 ) {                 /* MOVZ, 64-bit: sf=1 opc=10 100101 */
			x[rd] = (uint64_t)imm16 << (16 * hw);
		}
		else if ( (insn >> 23) == 0x1e5 ) {            /* MOVK, 64-bit: sf=1 opc=11 100101 */
			uint64_t mask = 0xffffull << (16 * hw);
			x[rd] = (x[rd] & ~mask) | ((uint64_t)imm16 << (16 * hw));
		}
		else if ( (insn & 0xfffffc1fu) == 0xd63f0000u ) { /* BLR Xn */
			*called = x[(insn >> 5) & 31];
			return i == count - 1 && ((insn >> 5) & 31) == 16;
		}
		else {
			return 0;
		}
		if ( rd != 16 )
			return 0; /* only IP0 may be written */
	}
	return 0;
}

static void test_encoding(void)
{
	uint64_t targets[] = { 0x4, 0x1000, 0x7ffff7a3c120ull, 0xffffffffffffull & ~3ull, 0x123456789abcull };
	for ( size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i ) {
		uint32_t w[4];
		uint64_t called = 0;
		CHECK(dyld_sim_encode_call(w, targets[i]));
		CHECK(run_call(w, 4, &called));
		CHECK(called == targets[i]);
	}
	uint32_t w[4];
	CHECK(!dyld_sim_encode_call(w, 0));
	CHECK(!dyld_sim_encode_call(w, 1ull << 48));
	CHECK(!dyld_sim_encode_call(w, 0x1002));
}

static void test_bl(void)
{
	CHECK(dyld_sim_bl_target(0x1000, 0x97ffffff) == 0xffc);   /* bl .-4 */
	CHECK(dyld_sim_bl_target(0x1000, 0x96000000) == (uintptr_t)0x1000 - 0x8000000);
	CHECK(dyld_sim_bl_target(0x1000, 0x14000001) == 0);       /* b, not bl */
}

static struct dyld_sim_name_slot table[DYLD_SIM_NAME_SLOTS];

static void test_memo(void)
{
	const char* s;
	uint64_t n;
	static const char name[] = "/System/Library/Frameworks/UIKit.framework/UIKit";
	memset(table, 0, sizeof(table));
	CHECK(!dyld_sim_name_get(table, 0x1c0004000, &s, &n));
	dyld_sim_name_put(table, 0x1c0004000, name, strlen(name));
	CHECK(dyld_sim_name_get(table, 0x1c0004000, &s, &n) && s == name && n == strlen(name));
	CHECK(!dyld_sim_name_get(table, 0x1c0008000, &s, &n));
	/* a second put of the same header keeps the first value */
	dyld_sim_name_put(table, 0x1c0004000, "/x", 2);
	CHECK(dyld_sim_name_get(table, 0x1c0004000, &s, &n) && s == name);
	/* rejected values are not stored */
	dyld_sim_name_put(table, 0x1c000c000, (const char*)(uintptr_t)(1ull << 48), 3);
	CHECK(!dyld_sim_name_get(table, 0x1c000c000, &s, &n));
	dyld_sim_name_put(table, 0x1c0010000, name, 1u << 16);
	CHECK(!dyld_sim_name_get(table, 0x1c0010000, &s, &n));
	dyld_sim_name_put(table, 0, name, 3);
	/* empty names (length 0) are values too */
	dyld_sim_name_put(table, 0x1c0014000, "", 0);
	CHECK(dyld_sim_name_get(table, 0x1c0014000, &s, &n) && n == 0 && s[0] == 0);

	/* a claimed key whose value is not published yet reads as a miss */
	memset(table, 0, sizeof(table));
	size_t h = dyld_sim_name_hash(0x1c0020000);
	table[h].mh = 0x1c0020000;
	CHECK(!dyld_sim_name_get(table, 0x1c0020000, &s, &n));

	/* headers that share a hash fill the probe window; past it, puts are dropped */
	memset(table, 0, sizeof(table));
	uintptr_t same[DYLD_SIM_NAME_PROBES + 2];
	size_t found = 0, want = dyld_sim_name_hash(0x1c0000000);
	for ( uintptr_t mh = 0x1c0000000; found < sizeof(same) / sizeof(same[0]); mh += 0x1000 )
		if ( dyld_sim_name_hash(mh) == want )
			same[found++] = mh;
	for ( size_t i = 0; i < found; ++i )
		dyld_sim_name_put(table, same[i], name, i);
	for ( size_t i = 0; i < found; ++i ) {
		int hit = dyld_sim_name_get(table, same[i], &s, &n);
		if ( i < DYLD_SIM_NAME_PROBES )
			CHECK(hit && n == i);
		else
			CHECK(!hit);
	}

	/* the whole cache (1774 dylibs, 4 KiB-aligned headers) fits without drops */
	memset(table, 0, sizeof(table));
	size_t stored = 0;
	for ( uintptr_t i = 0; i < 1774; ++i )
		dyld_sim_name_put(table, 0x1c0000000 + i * 0x2b000, name, i & 0xfff);
	for ( uintptr_t i = 0; i < 1774; ++i )
		stored += dyld_sim_name_get(table, 0x1c0000000 + i * 0x2b000, &s, &n) && n == (i & 0xfff);
	CHECK(stored == 1774);

	uint8_t hdr[32] = { 0 };
	uint32_t magic = DYLD_SIM_MH_MAGIC_64, flags = DYLD_SIM_MH_DYLIB_IN_CACHE | 0x85;
	memcpy(hdr, &magic, 4);
	memcpy(hdr + 24, &flags, 4);
	CHECK(dyld_sim_header_in_cache(hdr));
	flags = 0x85;
	memcpy(hdr + 24, &flags, 4);
	CHECK(!dyld_sim_header_in_cache(hdr));
	CHECK(!dyld_sim_header_in_cache(NULL));
}

/* lay out dyld_sim as useSimulatorDyld maps it */
static uint8_t* map_like_dyld(const char* path, uint64_t* preferred, size_t* mapped)
{
	FILE* f = fopen(path, "rb");
	if ( f == NULL )
		return NULL;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* file = malloc(size);
	if ( fread(file, 1, size, f) != (size_t)size ) {
		fclose(f);
		return NULL;
	}
	fclose(f);
	uint32_t ncmds;
	memcpy(&ncmds, file + 16, 4);
	uint64_t lo = UINT64_MAX, hi = 0;
	const uint8_t* cmd = file + 32;
	for ( uint32_t i = 0; i < ncmds; ++i ) {
		uint32_t c, cs;
		memcpy(&c, cmd, 4);
		memcpy(&cs, cmd + 4, 4);
		if ( c == DYLD_SIM_LC_SEGMENT_64 ) {
			uint64_t vmaddr, vmsize;
			memcpy(&vmaddr, cmd + 24, 8);
			memcpy(&vmsize, cmd + 32, 8);
			if ( vmaddr < lo ) lo = vmaddr;
			if ( vmaddr + vmsize > hi ) hi = vmaddr + vmsize;
		}
		cmd += cs;
	}
	uint8_t* image = calloc(1, hi - lo);
	cmd = file + 32;
	for ( uint32_t i = 0; i < ncmds; ++i ) {
		uint32_t c, cs;
		memcpy(&c, cmd, 4);
		memcpy(&cs, cmd + 4, 4);
		if ( c == DYLD_SIM_LC_SEGMENT_64 ) {
			uint64_t vmaddr, fileoff, filesize;
			memcpy(&vmaddr, cmd + 24, 8);
			memcpy(&fileoff, cmd + 40, 8);
			memcpy(&filesize, cmd + 48, 8);
			memcpy(image + (vmaddr - lo), file + fileoff, filesize);
		}
		cmd += cs;
	}
	free(file);
	*preferred = lo;
	*mapped = hi - lo;
	return image;
}

static void test_dyld_sim(const char* path)
{
	uint64_t preferred;
	size_t mapped;
	uint8_t* image = map_like_dyld(path, &preferred, &mapped);
	CHECK(image != NULL);
	if ( image == NULL )
		return;
	uintptr_t base = (uintptr_t)image, header = 0, name = 0;
	uintptr_t fn = dyld_sim_find_matches_path(base, preferred, &header, &name);
	CHECK(fn != 0);
	printf("dyld_sim: matchesPath +0x%lx, Loader::header +0x%lx, Header::installName +0x%lx (%zu bytes mapped)\n",
	       (unsigned long)(fn - base), (unsigned long)(header - base), (unsigned long)(name - base), mapped);
	CHECK(dyld_sim_find_symbol(base, preferred, "__ZNK6mach_o6Header11installNameEv") == name);
	CHECK(dyld_sim_find_symbol(base, preferred, "__ZNK5dyld46Loader6headerERKNS_12RuntimeStateE") == header);
	CHECK(dyld_sim_find_symbol(base, preferred, "__ZNK5dyld416JustInTimeLoader11matchesPath") == 0); /* prefix only */

	/* the patched call site */
	uint32_t w[4];
	uint64_t called = 0;
	CHECK(dyld_sim_encode_call(w, 0x7ffff7a3c120ull));
	memcpy((void*)(fn + DYLD_SIM_MATCHES_PATH_HEADER_BL), w, sizeof(w));
	CHECK(run_call((const uint32_t*)(fn + DYLD_SIM_MATCHES_PATH_HEADER_BL), 4, &called) && called == 0x7ffff7a3c120ull);
	/* a patched (or otherwise changed) matchesPath no longer passes the guard */
	CHECK(dyld_sim_find_matches_path(base, preferred, &header, &name) == 0);
	free(image);
}


#if defined(__aarch64__) && defined(__linux__)
#include <sys/mman.h>

/* ---- dyld_sim's own matchesPath on fake JustInTimeLoaders ---------------- */
static struct dyld_sim_name_slot run_table[DYLD_SIM_NAME_SLOTS];
static dyld_sim_loader_header_fn run_header;
static dyld_sim_install_name_fn run_name;
static unsigned long original_calls;

static struct dyld_sim_cstring counting_name(const struct dyld_sim_header_span* h)
{
	original_calls++;
	return run_name(h);
}

static struct dyld_sim_cstring run_hook(const void* loader, const void* state)
{
	return dyld_sim_install_name(run_table, run_header, counting_name, loader, state);
}

typedef int (*matches_path_fn)(const void* loader, const void* state, const char* path);

/* mach_header_64 + LC_ID_DYLIB, as a dylib's header looks to dyld_sim */
static void make_dylib(uint8_t* p, const char* installName, int inCache)
{
	uint32_t nameLen = (uint32_t)strlen(installName) + 1;
	uint32_t cmdsize = (24 + nameLen + 7) & ~7u;
	uint32_t h[8] = { DYLD_SIM_MH_MAGIC_64, 0x0100000c, 0, 6 /* MH_DYLIB */, 1, cmdsize,
	                  0x00100085u | (inCache ? DYLD_SIM_MH_DYLIB_IN_CACHE : 0), 0 };
	uint32_t c[6] = { 0xd /* LC_ID_DYLIB */, cmdsize, 24, 2, 0x10000, 0x10000 };
	memset(p, 0, 32 + cmdsize);
	memcpy(p, h, 32);
	memcpy(p + 32, c, 24);
	memcpy(p + 32 + 24, installName, nameLen);
}

/* JustInTimeLoader: magic "l4yd" at 0, mapped header at 0x20, path offset in
   the low 16 bits of the word at 0x28 and altInstallName in its bit 20, pd at 0x68 */
static void make_loader(uint8_t* p, const void* mh, const char* path, int alt)
{
	uint32_t magic = 0x6c347964;
	uint64_t word = 0x80 | (alt ? (1ull << 20) : 0), pd = 0;
	memset(p, 0, 0x180);
	memcpy(p, &magic, 4);
	memcpy(p + 0x20, &mh, 8);
	memcpy(p + 0x28, &word, 8);
	memcpy(p + 0x68, &pd, 8);
	strcpy((char*)p + 0x80, path);
}

static void test_run(const char* path)
{
	uint64_t preferred;
	size_t mapped;
	uint8_t* image = map_like_dyld(path, &preferred, &mapped);
	if ( image == NULL )
		return;
	uint8_t* code = mmap(NULL, mapped, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(code != MAP_FAILED);
	if ( code == MAP_FAILED )
		return;
	memcpy(code, image, mapped);
	free(image);
	uintptr_t base = (uintptr_t)code, header = 0, name = 0;
	uintptr_t fn = dyld_sim_find_matches_path(base, preferred, &header, &name);
	CHECK(fn != 0);
	if ( fn == 0 )
		return;
	run_header = (dyld_sim_loader_header_fn)header;
	run_name = (dyld_sim_install_name_fn)name;

	static const char root[] = "/Volumes/SystemRoot/opt/isim/RuntimeRoot";
	static const char* names[3] = { "/usr/lib/libobjc.A.dylib", "/System/Library/Frameworks/UIKit.framework/UIKit",
	                                "/usr/lib/libdisk.dylib" };
	static uint8_t dylibs[3][256], loaders[4][0x180];
	char paths[4][256];
	make_dylib(dylibs[0], names[0], 1);
	make_dylib(dylibs[1], names[1], 1);
	make_dylib(dylibs[2], names[2], 0);
	for ( int i = 0; i < 3; ++i ) {
		snprintf(paths[i], sizeof(paths[i]), "%s%s", root, names[i]);
		make_loader(loaders[i], dylibs[i], paths[i], 1);
	}
	/* a loader whose path is its install name (altInstallName clear) */
	snprintf(paths[3], sizeof(paths[3]), "%s", names[0]);
	make_loader(loaders[3], dylibs[0], paths[3], 0);
	const char* queries[] = { paths[0], paths[1], paths[2], names[0], names[1], names[2], "/usr/lib/libobjc.A.dylibX", "",
	                          "/usr/lib/libobjc.A.dyli", root };
	const size_t nq = sizeof(queries) / sizeof(queries[0]);
	const int alt[4] = { 1, 1, 1, 0 };
	const char* inst[4] = { names[0], names[1], names[2], names[0] };
	int before[4][16];
	matches_path_fn matches = (matches_path_fn)fn;
	int state = 0;
	for ( int l = 0; l < 4; ++l )
		for ( size_t q = 0; q < nq; ++q ) {
			int expected = strcmp(queries[q], paths[l]) == 0 || (alt[l] && strcmp(queries[q], inst[l]) == 0);
			before[l][q] = matches(loaders[l], &state, queries[q]) & 1;
			CHECK(before[l][q] == expected);
		}

	CHECK(dyld_sim_patch_matches_path(fn, (uint64_t)(uintptr_t)&run_hook));
	__builtin___clear_cache((char*)fn, (char*)fn + 0x60);
	for ( int round = 0; round < 3; ++round ) {
		original_calls = 0;
		for ( int l = 0; l < 4; ++l )
			for ( size_t q = 0; q < nq; ++q )
				CHECK((matches(loaders[l], &state, queries[q]) & 1) == before[l][q]);
		/* altInstallName loaders reach the install name for every query that is not
		   their path: cache dylibs only in round 0, the disk dylib every round */
		unsigned long diskCalls = nq - 1;
		if ( round == 0 )
			CHECK(original_calls == 2 + diskCalls);
		else
			CHECK(original_calls == diskCalls);
	}
	printf("dyld_sim matchesPath ran under the hook: %zu queries x 4 loaders x 3 rounds agree\n", nq);
	munmap(code, mapped);
}
#endif

int main(int argc, char** argv)
{
	test_encoding();
	test_bl();
	test_memo();
	if ( argc > 1 ) {
		test_dyld_sim(argv[1]);
#if defined(__aarch64__) && defined(__linux__)
		test_run(argv[1]);
#endif
	}
	printf("%s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
