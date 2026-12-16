/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * @APPLE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * @APPLE_LICENSE_HEADER_END@
 */

/*
 * Install names of shared cache dylibs, memoized for dyld_sim's path matching.
 *
 * dyld_sim never uses PrebuiltLoaders (SUPPORT_PREBUILTLOADERS excludes the
 * simulator), so every image gets a JustInTimeLoader. With a B&I simulator
 * cache (dylibsExpectedOnDisk = 0) the loader of a cache dylib gets the path
 * DYLD_ROOT_PATH + install name, so altInstallName is set on every one of them
 * and JustInTimeLoader::matchesPath() parses the dylib's load commands
 * (mach_o::Header::installName) for every loader whose path does not match.
 * loadDependents' already-loaded check and Loader::getLoader call it for every
 * loaded image per dependency: O(images^2). On an M3 Pro this was 1.6 s of the 2.0 s
 * SpringBoard spends in dyld, and every other simulator process pays its share.
 *
 * A dylib in the shared cache (MH_DYLIB_IN_CACHE) is never unmapped and its
 * install name never changes, so matchesPath's install name call is replaced by
 * one that looks the name up in a per-process table keyed by the mach header.
 * Images outside the cache always take the original call. The call site is
 * replaced only when matchesPath, Loader::header and mach_o::Header::installName
 * are the known build's (dyld_sim_code.h).
 *
 * Plain C, no Mach-O headers, so the host test (tests/sim-names.c) builds on
 * Linux.
 */
#ifndef DYLD_SIM_NAMES_H
#define DYLD_SIM_NAMES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "dyld_sim_code.h"

#define DYLD_SIM_MH_MAGIC_64          0xfeedfacfu
#define DYLD_SIM_MH_DYLIB_IN_CACHE    0x80000000u
#define DYLD_SIM_LC_SEGMENT_64        0x19u
#define DYLD_SIM_LC_SYMTAB            0x2u

/* Offsets in JustInTimeLoader::matchesPath of the install name call sequence. */
#define DYLD_SIM_MATCHES_PATH_HEADER_BL   0x40 /* the call of Loader::header */
#define DYLD_SIM_MATCHES_PATH_NAME_BL     0x4c /* the call of mach_o::Header::installName */

static const char dyld_sim_matches_path_symbol[] =
	"__ZNK5dyld416JustInTimeLoader11matchesPathERKNS_12RuntimeStateEPKc";

/*
 * dyld_sim of the iOS 27.3 (24C64) simulator runtime, UUID
 * E28B7DFD-1AE5-320E-976B-DE2C365B716B: JustInTimeLoader::matchesPath.
 * It calls Loader::header at +0x40, stores the pair it gets on the stack, and
 * calls Header::installName on that at +0x4c. The stored pair is not read again.
 */
static const struct dyld_sim_code dyld_sim_matches_path_1378 = { 50, 0x7bdca5f0aef8978cull };

/* Loader::header(RuntimeState const&) const */
static const struct dyld_sim_code dyld_sim_loader_header_1378 = { 11, 0x53d75bf8f65d136aull };

/* mach_o::Header::installName() const */
static const struct dyld_sim_code dyld_sim_header_install_name_1378 = { 15, 0x23c511536b7fd5b0ull };

/* Target of a BL at pc, or 0 if insn is not a BL. */
static inline uintptr_t dyld_sim_bl_target(uintptr_t pc, uint32_t insn)
{
	if ( (insn & 0xfc000000u) != 0x94000000u )
		return 0;
	int64_t imm = (int64_t)(insn & 0x03ffffffu);
	if ( imm & 0x02000000 )
		imm -= 0x04000000;
	return (uintptr_t)((int64_t)pc + imm * 4);
}

/*
 * The four instructions that take the place of the two calls and what is
 * between them: load the hook's address into x16 (IP0,
 * free at a call) and call it with x0 = this and x1 = state still set by the two
 * movs before them. The hook returns the CString in x0, x1 like installName.
 * Addresses need 48 bits or fewer.
 */
static inline int dyld_sim_encode_call(uint32_t out[4], uint64_t target)
{
	if ( target == 0 || (target >> 48) != 0 || (target & 3) != 0 )
		return 0;
	out[0] = 0xd2800010u | ((uint32_t)(target & 0xffff) << 5);          /* movz x16, #lo */
	out[1] = 0xf2a00010u | ((uint32_t)((target >> 16) & 0xffff) << 5);  /* movk x16, #mid, lsl #16 */
	out[2] = 0xf2c00010u | ((uint32_t)((target >> 32) & 0xffff) << 5);  /* movk x16, #hi, lsl #32 */
	out[3] = 0xd63f0200u;                                                /* blr x16 */
	return 1;
}

/*
 * The runtime address of a defined symbol of a Mach-O image whose segments are
 * mapped at loadAddress + (vmaddr - preferredLoadAddress), read from its
 * LC_SYMTAB through the mapped __LINKEDIT. 0 if absent or malformed.
 */
static inline uintptr_t dyld_sim_find_symbol(uintptr_t loadAddress, uint64_t preferredLoadAddress, const char* name)
{
	const uint8_t* base = (const uint8_t*)loadAddress;
	uint32_t magic, ncmds, sizeofcmds;
	memcpy(&magic, base, 4);
	memcpy(&ncmds, base + 16, 4);
	memcpy(&sizeofcmds, base + 20, 4);
	if ( magic != DYLD_SIM_MH_MAGIC_64 )
		return 0;
	const uint8_t* cmd = base + 32;
	const uint8_t* end = cmd + sizeofcmds;
	uint64_t leVMAddr = 0, leFileOff = 0, leFileSize = 0;
	int haveLinkedit = 0, haveSymtab = 0;
	uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
	for ( uint32_t i = 0; i < ncmds; ++i ) {
		uint32_t c, size;
		if ( cmd + 8 > end )
			return 0;
		memcpy(&c, cmd, 4);
		memcpy(&size, cmd + 4, 4);
		if ( size < 8 || cmd + size > end )
			return 0;
		if ( c == DYLD_SIM_LC_SEGMENT_64 && size >= 72 && strncmp((const char*)cmd + 8, "__LINKEDIT", 16) == 0 ) {
			memcpy(&leVMAddr, cmd + 24, 8);
			memcpy(&leFileOff, cmd + 40, 8);
			memcpy(&leFileSize, cmd + 48, 8);
			haveLinkedit = 1;
		}
		else if ( c == DYLD_SIM_LC_SYMTAB && size >= 24 ) {
			memcpy(&symoff, cmd + 8, 4);
			memcpy(&nsyms, cmd + 12, 4);
			memcpy(&stroff, cmd + 16, 4);
			memcpy(&strsize, cmd + 20, 4);
			haveSymtab = 1;
		}
		cmd += size;
	}
	if ( !haveLinkedit || !haveSymtab || leVMAddr < preferredLoadAddress )
		return 0;
	if ( symoff < leFileOff || (uint64_t)symoff + (uint64_t)nsyms * 16 > leFileOff + leFileSize )
		return 0;
	if ( stroff < leFileOff || (uint64_t)stroff + strsize > leFileOff + leFileSize )
		return 0;
	const uint8_t* linkedit = base + (leVMAddr - preferredLoadAddress) - leFileOff;
	const uint8_t* syms = linkedit + symoff;
	const char* strs = (const char*)(linkedit + stroff);
	size_t nameLen = strlen(name);
	for ( uint32_t i = 0; i < nsyms; ++i ) {
		const uint8_t* s = syms + (size_t)i * 16;
		uint32_t strx;
		uint8_t type = s[4];
		memcpy(&strx, s, 4);
		if ( (type & 0xe0) != 0 || (type & 0x0e) != 0x0e ) /* no stabs; N_SECT only */
			continue;
		if ( strx >= strsize || strsize - strx <= nameLen )
			continue;
		if ( memcmp(strs + strx, name, nameLen + 1) != 0 )
			continue;
		uint64_t value;
		memcpy(&value, s + 8, 8);
		if ( value < preferredLoadAddress )
			return 0;
		return (uintptr_t)(loadAddress + (value - preferredLoadAddress));
	}
	return 0;
}

/*
 * Checks the known build and returns the addresses of matchesPath, the
 * Loader::header and Header::installName it calls; 0 when anything differs.
 */
static inline uintptr_t dyld_sim_find_matches_path(uintptr_t loadAddress, uint64_t preferredLoadAddress,
                                                   uintptr_t* loaderHeader, uintptr_t* headerInstallName)
{
	uintptr_t fn = dyld_sim_find_symbol(loadAddress, preferredLoadAddress, dyld_sim_matches_path_symbol);
	if ( fn == 0 || (fn & 3) != 0 )
		return 0;
	if ( !dyld_sim_code_equal((const void*)fn, &dyld_sim_matches_path_1378) )
		return 0;
	const uint32_t* insns = (const uint32_t*)fn;
	uintptr_t header = dyld_sim_bl_target(fn + DYLD_SIM_MATCHES_PATH_HEADER_BL, insns[DYLD_SIM_MATCHES_PATH_HEADER_BL / 4]);
	uintptr_t name = dyld_sim_bl_target(fn + DYLD_SIM_MATCHES_PATH_NAME_BL, insns[DYLD_SIM_MATCHES_PATH_NAME_BL / 4]);
	if ( header == 0 || name == 0 )
		return 0;
	if ( !dyld_sim_code_equal((const void*)header, &dyld_sim_loader_header_1378) )
		return 0;
	if ( !dyld_sim_code_equal((const void*)name, &dyld_sim_header_install_name_1378) )
		return 0;
	*loaderHeader = header;
	*headerInstallName = name;
	return fn;
}

/*
 * Per-process memo: mach header -> install name (pointer | length << 48).
 * Lock-free: a slot's key is claimed once with a CAS and never changes; its
 * value is published with a release store after it. A reader that finds the key
 * before the value treats it as a miss and calls the original.
 */
#define DYLD_SIM_NAME_SLOTS 4096u /* power of two; the iOS 27.3 cache has 1774 dylibs */
#define DYLD_SIM_NAME_PROBES 64u

struct dyld_sim_name_slot {
	uintptr_t mh;
	uint64_t packed;
};

static inline size_t dyld_sim_name_hash(uintptr_t mh)
{
	return (size_t)((((uint64_t)mh >> 12) * 0x9e3779b97f4a7c15ull) >> 52) & (DYLD_SIM_NAME_SLOTS - 1);
}

static inline int dyld_sim_name_get(struct dyld_sim_name_slot* table, uintptr_t mh, const char** str, uint64_t* len)
{
	size_t h = dyld_sim_name_hash(mh);
	for ( uint32_t i = 0; i < DYLD_SIM_NAME_PROBES; ++i ) {
		struct dyld_sim_name_slot* slot = &table[(h + i) & (DYLD_SIM_NAME_SLOTS - 1)];
		uintptr_t key = __atomic_load_n(&slot->mh, __ATOMIC_ACQUIRE);
		if ( key == mh ) {
			uint64_t packed = __atomic_load_n(&slot->packed, __ATOMIC_ACQUIRE);
			if ( packed == 0 )
				return 0;
			*str = (const char*)(uintptr_t)(packed & ((1ull << 48) - 1));
			*len = packed >> 48;
			return 1;
		}
		if ( key == 0 )
			return 0;
	}
	return 0;
}

static inline void dyld_sim_name_put(struct dyld_sim_name_slot* table, uintptr_t mh, const char* str, uint64_t len)
{
	uint64_t s = (uint64_t)(uintptr_t)str;
	if ( mh == 0 || s == 0 || (s >> 48) != 0 || len >= (1u << 16) )
		return;
	uint64_t packed = s | (len << 48);
	size_t h = dyld_sim_name_hash(mh);
	for ( uint32_t i = 0; i < DYLD_SIM_NAME_PROBES; ++i ) {
		struct dyld_sim_name_slot* slot = &table[(h + i) & (DYLD_SIM_NAME_SLOTS - 1)];
		uintptr_t key = __atomic_load_n(&slot->mh, __ATOMIC_ACQUIRE);
		if ( key == 0 ) {
			uintptr_t expected = 0;
			if ( __atomic_compare_exchange_n(&slot->mh, &expected, mh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ) {
				__atomic_store_n(&slot->packed, packed, __ATOMIC_RELEASE);
				return;
			}
			key = expected;
		}
		if ( key == mh )
			return; /* already there, or another thread is publishing it */
	}
}

/* Only cache dylibs are memoized: they are never unmapped. */
static inline int dyld_sim_header_in_cache(const void* mh)
{
	if ( mh == NULL )
		return 0;
	uint32_t magic, flags;
	memcpy(&magic, mh, 4);
	memcpy(&flags, (const uint8_t*)mh + 24, 4);
	return magic == DYLD_SIM_MH_MAGIC_64 && (flags & DYLD_SIM_MH_DYLIB_IN_CACHE) != 0;
}

/*
 * What the four instructions call: matchesPath's install name, memoized for
 * cache dylibs. header and installName are the dyld_sim functions the
 * replaced instructions called (Loader::header returns {mach_header*, size} in
 * x0, x1; Header::installName takes that pair by address and returns a CString
 * {str, len} in x0, x1).
 */
struct dyld_sim_cstring {
	const char* str;
	uint64_t len;
};

struct dyld_sim_header_span {
	const void* mh;
	uint64_t size;
};

typedef struct dyld_sim_header_span (*dyld_sim_loader_header_fn)(const void* loader, const void* state);
typedef struct dyld_sim_cstring (*dyld_sim_install_name_fn)(const struct dyld_sim_header_span* header);

static inline struct dyld_sim_cstring dyld_sim_install_name(struct dyld_sim_name_slot* table, dyld_sim_loader_header_fn header,
                                                           dyld_sim_install_name_fn installName, const void* loader, const void* state)
{
	struct dyld_sim_header_span span = header(loader, state);
	struct dyld_sim_cstring name;
	int inCache = dyld_sim_header_in_cache(span.mh);
	if ( inCache && dyld_sim_name_get(table, (uintptr_t)span.mh, &name.str, &name.len) )
		return name;
	name = installName(&span);
	if ( inCache )
		dyld_sim_name_put(table, (uintptr_t)span.mh, name.str, name.len);
	return name;
}

/* The bytes that replace matchesPath+0x40..+0x4f (the caller makes them writable and flushes). */
static inline int dyld_sim_patch_matches_path(uintptr_t matchesPath, uint64_t hook)
{
	uint32_t words[4];
	if ( !dyld_sim_encode_call(words, hook) )
		return 0;
	memcpy((void*)(matchesPath + DYLD_SIM_MATCHES_PATH_HEADER_BL), words, sizeof(words));
	return 1;
}

#endif /* DYLD_SIM_NAMES_H */
