/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Host test (runs on any 64-bit architecture) of
 * dyld3/shared-cache/dyld_sim_overrides.h. Without a dyld_sim it checks only
 * the words the header writes.
 *
 * dyld4::APIs::dyld_shared_cache_some_image_overridden() of the known dyld_sim
 * build is run, before and after the patch, by a small interpreter of the A64
 * instructions it uses, written from the Arm Architecture Reference Manual for
 * A-profile (DDI 0487) independently of the header's encoder. For overridden
 * cache dylib counts 0..6, 1000 and 0xffffffff, with and without
 * DYLD_PRINT_APIS, the original must return count != 0 and the patched function
 * count > 3, the logged value must equal the result, and the stack pointer and
 * callee-saved registers must be restored.
 *
 * Given the path of a dyld_sim, its segments are laid out as useSimulatorDyld
 * maps them (vmaddr-relative, file bytes then zero fill); the function must be
 * found and pass the guard, the patch must change exactly the four compare
 * words, and a changed instruction in either guarded function must make the
 * guard fail.
 *
 * cc -I dyld3/shared-cache tests/sim-overrides.c -o t && ./t [path/to/dyld_sim]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dyld_sim_overrides.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

/* ---- interpreter, from DDI 0487 (C6.2: ADD/SUB/SUBS immediate, STP/LDP, LDR/STR/LDRB unsigned offset,
 *      B.cond, CSINC, ADRP, BL, RET) ---- */
struct cpu {
	uint64_t x[31];
	uint64_t sp;
	int n, z, c, v;
	int logCalls;
	uint64_t loggedValue;
};

static uint64_t sext(uint64_t v, int bits)
{
	uint64_t m = 1ull << (bits - 1);
	return (v ^ m) - m;
}

/* Register read/write where encoding 31 is SP (spMode) or the zero register. */
static uint64_t rd_reg(struct cpu* s, unsigned r, int spMode)
{
	if ( r == 31 )
		return spMode ? s->sp : 0;
	return s->x[r];
}

static void wr_reg(struct cpu* s, unsigned r, uint64_t v, int spMode)
{
	if ( r == 31 ) {
		if ( spMode )
			s->sp = v;
		return;
	}
	s->x[r] = v;
}

static int cond_holds(const struct cpu* s, unsigned cond)
{
	int r;
	switch ( cond >> 1 ) {
		case 0: r = s->z; break;                       /* EQ/NE */
		case 1: r = s->c; break;                       /* CS/CC */
		case 2: r = s->n; break;                       /* MI/PL */
		case 3: r = s->v; break;                       /* VS/VC */
		case 4: r = s->c && !s->z; break;              /* HI/LS */
		case 5: r = s->n == s->v; break;               /* GE/LT */
		case 6: r = s->n == s->v && !s->z; break;      /* GT/LE */
		default: r = 1; break;                         /* AL */
	}
	if ( (cond & 1) && cond != 15 )
		r = !r;
	return r;
}

/* Runs code (count words, loaded at pc0) until RET. Returns 0 on an instruction it does not know. */
static int run(struct cpu* s, const uint32_t* code, size_t count, uint64_t pc0)
{
	size_t i = 0;
	for ( int steps = 0; steps < 1000; ++steps ) {
		if ( i >= count )
			return 0;
		uint32_t insn = code[i];
		uint64_t pc = pc0 + 4 * i;
		unsigned rd = insn & 31, rn = (insn >> 5) & 31;
		if ( insn == 0xd65f03c0u ) {                                     /* RET (x30) */
			return 1;
		}
		else if ( (insn & 0x7f800000u) == 0x11000000u || (insn & 0x7f800000u) == 0x51000000u
		          || (insn & 0x7f800000u) == 0x71000000u ) {             /* ADD/SUB/SUBS immediate */
			int sf = insn >> 31, sub = (insn >> 30) & 1, setflags = (insn >> 29) & 1;
			uint64_t imm = (insn >> 10) & 0xfff;
			if ( (insn >> 22) & 1 )
				imm <<= 12;
			uint64_t a = rd_reg(s, rn, 1);
			uint64_t mask = sf ? ~0ull : 0xffffffffull;
			a &= mask;
			uint64_t res = (sub ? a - imm : a + imm) & mask;
			if ( setflags ) {
				int bits = sf ? 64 : 32;
				s->n = (int)((res >> (bits - 1)) & 1);
				s->z = res == 0;
				s->c = sub ? (a >= imm) : (res < a);
				uint64_t sa = sext(a, bits), sr = sext(res, bits);
				s->v = sub ? ((int64_t)sa < 0) != ((int64_t)sr < 0) && ((int64_t)sa < 0) : 0;
				wr_reg(s, rd, res, 0);
			}
			else {
				wr_reg(s, rd, res, 1);
			}
		}
		else if ( (insn & 0xfe000000u) == 0xa8000000u && ((insn >> 23) & 3) != 0 ) { /* STP/LDP 64-bit */
			int load = (insn >> 22) & 1;
			unsigned idx = (insn >> 23) & 3;  /* 1 post, 2 offset, 3 pre */
			int64_t off = (int64_t)sext((insn >> 15) & 0x7f, 7) * 8;
			unsigned rt2 = (insn >> 10) & 31;
			uint64_t base = rd_reg(s, rn, 1);
			uint64_t addr = idx == 1 ? base : base + off;
			uint64_t* m = (uint64_t*)(uintptr_t)addr;
			if ( load ) {
				wr_reg(s, rd, m[0], 0);
				wr_reg(s, rt2, m[1], 0);
			}
			else {
				m[0] = rd_reg(s, rd, 0);
				m[1] = rd_reg(s, rt2, 0);
			}
			if ( idx != 2 )
				wr_reg(s, rn, base + off, 1);
		}
		else if ( (insn & 0xffc00000u) == 0xb9400000u || (insn & 0xffc00000u) == 0xf9400000u
		          || (insn & 0xffc00000u) == 0x39400000u || (insn & 0xffc00000u) == 0xf9000000u
		          || (insn & 0xffc00000u) == 0xb9000000u ) {           /* LDR/STR/LDRB unsigned offset */
			unsigned size = insn >> 30;  /* 0 byte, 2 word, 3 doubleword */
			int load = (insn >> 22) & 1;
			uint64_t addr = rd_reg(s, rn, 1) + (((insn >> 10) & 0xfff) << size);
			void* m = (void*)(uintptr_t)addr;
			if ( load ) {
				uint64_t v = 0;
				memcpy(&v, m, 1u << size);
				wr_reg(s, rd, v, 0);
			}
			else {
				uint64_t v = rd_reg(s, rd, 0);
				memcpy(m, &v, 1u << size);
			}
		}
		else if ( (insn & 0xff000010u) == 0x54000000u ) {                /* B.cond */
			if ( cond_holds(s, insn & 15) ) {
				i += (size_t)(int64_t)sext((insn >> 5) & 0x7ffff, 19);
				continue;
			}
		}
		else if ( (insn & 0x7fe00c00u) == 0x1a800400u ) {                /* CSINC */
			unsigned rm = (insn >> 16) & 31, cond = (insn >> 12) & 15;
			uint64_t mask = (insn >> 31) ? ~0ull : 0xffffffffull;
			uint64_t v = cond_holds(s, cond) ? rd_reg(s, rn, 0) : rd_reg(s, rm, 0) + 1;
			wr_reg(s, rd, v & mask, 0);
		}
		else if ( (insn & 0x9f000000u) == 0x90000000u ) {                /* ADRP */
			uint64_t imm = (((insn >> 5) & 0x7ffff) << 2) | ((insn >> 29) & 3);
			wr_reg(s, rd, (pc & ~0xfffull) + (sext(imm, 21) << 12), 0);
		}
		else if ( (insn & 0xfc000000u) == 0x94000000u ) {                /* BL: the API's log call */
			s->logCalls++;
			s->loggedValue = *(uint64_t*)(uintptr_t)s->sp; /* the variadic %d argument at [sp] */
			s->x[30] = pc + 4;
		}
		else {
			printf("  unknown instruction %08x at +%#zx\n", insn, 4 * i);
			return 0;
		}
		++i;
	}
	return 0;
}

/* Fake RuntimeState: the count at +0x418, &config at +0x8; config.log.apis at +0x1a4. */
static int call_api(const uint32_t* code, size_t count, uint64_t pc0, uint32_t overridden, int logApis, uint64_t* logged, int* logCalls)
{
	static uint8_t state[0x420], config[0x200], stack[0x400];
	memset(state, 0, sizeof(state));
	memset(config, 0, sizeof(config));
	uint64_t configPtr = (uint64_t)(uintptr_t)config;
	memcpy(state + 0x8, &configPtr, 8);
	memcpy(state + 0x418, &overridden, 4);
	config[0x1a4] = (uint8_t)logApis;
	struct cpu s;
	memset(&s, 0, sizeof(s));
	for ( int r = 0; r < 31; ++r )
		s.x[r] = 0x1111111111111111ull * (uint64_t)(r % 15 + 1);
	s.x[0] = (uint64_t)(uintptr_t)state;
	s.sp = (uint64_t)(uintptr_t)(stack + sizeof(stack) - 0x40);
	struct cpu before = s;
	if ( !run(&s, code, count, pc0) )
		return -1;
	CHECK(s.sp == before.sp);
	for ( int r = 19; r <= 30; ++r )
		CHECK(s.x[r] == before.x[r]);
	*logged = s.loggedValue;
	*logCalls = s.logCalls;
	return (int)(s.x[0] & 0xffffffffu);
}

static void check_semantics(const uint32_t* original, const uint32_t* patched, size_t count, uint64_t pc0)
{
	static const uint32_t counts[] = { 0, 1, 2, 3, 4, 5, 6, 1000, 0xffffffffu };
	for ( size_t k = 0; k < sizeof(counts) / sizeof(counts[0]); ++k ) {
		for ( int logApis = 0; logApis <= 1; ++logApis ) {
			uint64_t logged = ~0ull;
			int logCalls = -1;
			int o = call_api(original, count, pc0, counts[k], logApis, &logged, &logCalls);
			CHECK(o == (counts[k] != 0));
			CHECK(logCalls == logApis);
			if ( logApis )
				CHECK(logged == (uint64_t)(counts[k] != 0));
			int p = call_api(patched, count, pc0, counts[k], logApis, &logged, &logCalls);
			CHECK(p == (counts[k] > DYLD_SIM_OVR_HOST_LIBSYSTEM_COUNT));
			CHECK(logCalls == logApis);
			if ( logApis )
				CHECK(logged == (uint64_t)p);
		}
	}
}

/* ---- dyld_sim laid out as useSimulatorDyld maps it ---- */
static uint8_t* map_dyld_sim(const char* path, size_t* mappedSize, uint64_t* preferred)
{
	FILE* f = fopen(path, "rb");
	if ( f == NULL )
		return NULL;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* file = malloc((size_t)len);
	if ( file == NULL || fread(file, 1, (size_t)len, f) != (size_t)len ) {
		fclose(f);
		free(file);
		return NULL;
	}
	fclose(f);
	uint32_t magic, ncmds;
	memcpy(&magic, file, 4);
	memcpy(&ncmds, file + 16, 4);
	if ( magic != DYLD_SIM_OVR_MH_MAGIC_64 ) {
		free(file);
		return NULL;
	}
	uint64_t lo = ~0ull, hi = 0;
	const uint8_t* cmd = file + 32;
	for ( uint32_t i = 0; i < ncmds; ++i ) {
		uint32_t c, size;
		memcpy(&c, cmd, 4);
		memcpy(&size, cmd + 4, 4);
		if ( c == DYLD_SIM_OVR_LC_SEGMENT_64 ) {
			uint64_t vmaddr, vmsize;
			memcpy(&vmaddr, cmd + 24, 8);
			memcpy(&vmsize, cmd + 32, 8);
			if ( vmaddr < lo )
				lo = vmaddr;
			if ( vmaddr + vmsize > hi )
				hi = vmaddr + vmsize;
		}
		cmd += size;
	}
	uint8_t* image = calloc(1, (size_t)(hi - lo));
	cmd = file + 32;
	for ( uint32_t i = 0; i < ncmds; ++i ) {
		uint32_t c, size;
		memcpy(&c, cmd, 4);
		memcpy(&size, cmd + 4, 4);
		if ( c == DYLD_SIM_OVR_LC_SEGMENT_64 ) {
			uint64_t vmaddr, fileoff, filesize;
			memcpy(&vmaddr, cmd + 24, 8);
			memcpy(&fileoff, cmd + 40, 8);
			memcpy(&filesize, cmd + 48, 8);
			memcpy(image + (vmaddr - lo), file + fileoff, (size_t)filesize);
		}
		cmd += size;
	}
	free(file);
	*mappedSize = (size_t)(hi - lo);
	*preferred = lo;
	return image;
}

static void check_dyld_sim(const char* path)
{
	size_t size;
	uint64_t preferred;
	uint8_t* image = map_dyld_sim(path, &size, &preferred);
	CHECK(image != NULL);
	if ( image == NULL )
		return;
	uintptr_t load = (uintptr_t)image;
	uintptr_t fn = dyld_sim_ovr_find_api(load, preferred);
	CHECK(fn != 0);
	if ( fn == 0 ) {
		free(image);
		return;
	}
	printf("  dyld_shared_cache_some_image_overridden at +%#lx\n", (unsigned long)(fn - load));
	CHECK(dyld_sim_ovr_find_symbol(load, preferred, "__ZN5dyld44APIs_no_such_symbolEv") == 0);
	const size_t N = dyld_sim_ovr_api_1378.count;
	uint32_t original[64], patched[64];
	CHECK(N <= 64);
	memcpy(original, (const void*)fn, N * 4);
	dyld_sim_ovr_patch_api(fn);
	memcpy(patched, (const void*)fn, N * 4);
	int changed = 0;
	for ( size_t i = 0; i < N; ++i ) {
		if ( original[i] != patched[i] ) {
			changed++;
			CHECK(4 * i == DYLD_SIM_OVR_LOG_CMP || 4 * i == DYLD_SIM_OVR_LOG_CSET
			      || 4 * i == DYLD_SIM_OVR_RESULT_CMP || 4 * i == DYLD_SIM_OVR_RESULT_CSET);
		}
	}
	CHECK(changed == 4);
	/* The patched function no longer passes the guard, so it is never patched twice. */
	CHECK(dyld_sim_ovr_find_api(load, preferred) == 0);
	check_semantics(original, patched, N, fn);
	memcpy((void*)fn, original, N * 4);
	CHECK(dyld_sim_ovr_find_api(load, preferred) == fn);

	/* A changed instruction in either guarded function fails the guard. */
	uint32_t* w = (uint32_t*)fn;
	w[4] ^= 0x400;                      /* the count is read from another offset */
	CHECK(dyld_sim_ovr_find_api(load, preferred) == 0);
	w[4] ^= 0x400;
	uintptr_t inc = dyld_sim_ovr_find_symbol(load, preferred, dyld_sim_ovr_count_symbol);
	CHECK(inc != 0);
	if ( inc != 0 ) {
		uint32_t* iw = (uint32_t*)inc;
		iw[7] ^= 0x400;                 /* the count is written to another offset */
		CHECK(dyld_sim_ovr_find_api(load, preferred) == 0);
		iw[7] ^= 0x400;
	}
	CHECK(dyld_sim_ovr_find_api(load, preferred) == fn);
	free(image);
}

int main(int argc, char** argv)
{
	/* What the header writes, and where. */
	uint32_t code[64];
	memset(code, 0, sizeof(code));
	dyld_sim_ovr_patch_api((uintptr_t)code);
	CHECK(code[DYLD_SIM_OVR_LOG_CMP / 4] == 0x71000e7fu);      /* cmp w19, #3 */
	CHECK(code[DYLD_SIM_OVR_LOG_CSET / 4] == 0x1a9f97e8u);     /* cset w8, hi */
	CHECK(code[DYLD_SIM_OVR_RESULT_CMP / 4] == 0x71000e7fu);   /* cmp w19, #3 */
	CHECK(code[DYLD_SIM_OVR_RESULT_CSET / 4] == 0x1a9f97e0u);  /* cset w0, hi */
	size_t written = 0;
	for ( size_t i = 0; i < 64; ++i )
		written += code[i] != 0;
	CHECK(written == 4);

	if ( argc > 1 )
		check_dyld_sim(argv[1]);
	else
		printf("  no dyld_sim given: the function was not run\n");

	printf(failures ? "sim-overrides: %d failure(s)\n" : "sim-overrides: ok\n", failures);
	return failures != 0;
}
