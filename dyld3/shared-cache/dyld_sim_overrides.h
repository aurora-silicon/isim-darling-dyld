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
 * dyld_shared_cache_some_image_overridden() for the host libsystem dylibs.
 *
 * A B&I simulator cache (dylibsExpectedOnDisk = 0) carries copies of the
 * macOS host's /usr/lib/system/libsystem_{kernel,platform,pthread}.dylib.
 * Loader::getLoader stats those paths (mach_o::UnsafeHeader::
 * isSimulatorSupportDylibPath) and, if a file is there, loads it as a root of
 * the cache dylib. On macOS the files exist only in the host's shared cache, so
 * nothing is overridden. Under Darling they are Darling's own libraries, which
 * must replace the cache's copies, so JustInTimeLoader::make counts three
 * overridden cache dylibs in every simulator process (libSystem.B re-exports
 * libsystem_sim_{kernel,platform,pthread}, which re-export the *_host dylibs,
 * which re-export the three paths).
 *
 * dyld_shared_cache_some_image_overridden() then returns true, and:
 *  - libswiftCore registers the __swift5_proto section of every cache image
 *    for linear scans instead of answering from the cache's conformance hash
 *    tables (ProtocolConformance.cpp, addImageProtocolConformanceBlockCallback-
 *    Unsafe). For SpringBoard that is 754 sections, 414,762 records, walked on
 *    every lookup miss; the 75 dylibs it maps from disk hold 2,023;
 *  - libobjc scans every image's category list instead of trusting the
 *    preattached categories (objc-runtime-new.mm, load_categories_nolock).
 *
 * The overriding libraries carry no Swift or ObjC metadata, and neither do the
 * cache copies they replace, so the cache's tables stay exact for them. The
 * API is changed to report an override only when the count of overridden cache
 * dylibs exceeds those three: the two places where it compares the count with 0
 * (for the result and for the DYLD_PRINT_APIS log line) compare it with 3 instead. dyld_sim's own uses of the count (cache patching,
 * function variants) read the field directly and are unchanged, so Darling's
 * libraries still replace the cache copies everywhere. A real root of any other
 * cache dylib makes the count 4 or more and the API true again.
 *
 * Applied only when the function and RuntimeState::incOverriddenCachedDylibCount
 * are the known build's (dyld_sim_code.h).
 *
 * Plain C, no Mach-O headers, so the host test (tests/sim-overrides.c) builds
 * on Linux.
 */
#ifndef DYLD_SIM_OVERRIDES_H
#define DYLD_SIM_OVERRIDES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "dyld_sim_code.h"

#define DYLD_SIM_OVR_MH_MAGIC_64   0xfeedfacfu
#define DYLD_SIM_OVR_LC_SEGMENT_64 0x19u
#define DYLD_SIM_OVR_LC_SYMTAB     0x2u

/* Overridden cache dylibs every simulator process has under Darling. */
#define DYLD_SIM_OVR_HOST_LIBSYSTEM_COUNT 3u

static const char dyld_sim_ovr_api_symbol[] = "__ZN5dyld44APIs39dyld_shared_cache_some_image_overriddenEv";
static const char dyld_sim_ovr_count_symbol[] = "__ZN5dyld412RuntimeState29incOverriddenCachedDylibCountEv";

/*
 * dyld_sim of the iOS 27.3 (24C64) simulator runtime, UUID
 * E28B7DFD-1AE5-320E-976B-DE2C365B716B: dyld4::APIs::
 * dyld_shared_cache_some_image_overridden().
 * It loads the count of overridden cache dylibs (RuntimeState +0x418) into w19
 * and compares it with 0 twice: for its log line at +0x24, for its result at +0x3c.
 */
#define DYLD_SIM_OVR_LOG_CMP    0x24
#define DYLD_SIM_OVR_LOG_CSET   0x28
#define DYLD_SIM_OVR_RESULT_CMP 0x3c
#define DYLD_SIM_OVR_RESULT_CSET 0x40

static const struct dyld_sim_code dyld_sim_ovr_api_1378 = { 21, 0xc6f13706c9dd898full };

/*
 * RuntimeState::incOverriddenCachedDylibCount(), called once by
 * JustInTimeLoader::make for each loader that overrides a cache dylib from
 * outside the cache: the field the API reads is that count.
 */
static const struct dyld_sim_code dyld_sim_ovr_count_1378 = { 8, 0x34cbef0604138b42ull };

/* The replacements: cmp w19, #DYLD_SIM_OVR_HOST_LIBSYSTEM_COUNT; cset w8, hi; cset w0, hi. */
#define DYLD_SIM_OVR_CMP_W19(imm) (0x7100027fu | ((uint32_t)(imm) << 10))
#define DYLD_SIM_OVR_CSET_HI(rd)  (0x1a9f97e0u | (uint32_t)(rd))

/*
 * The runtime address of a defined symbol of a Mach-O image whose segments are
 * mapped at loadAddress + (vmaddr - preferredLoadAddress), read from its
 * LC_SYMTAB through the mapped __LINKEDIT. 0 if absent or malformed.
 */
static inline uintptr_t dyld_sim_ovr_find_symbol(uintptr_t loadAddress, uint64_t preferredLoadAddress, const char* name)
{
	const uint8_t* base = (const uint8_t*)loadAddress;
	uint32_t magic, ncmds, sizeofcmds;
	memcpy(&magic, base, 4);
	memcpy(&ncmds, base + 16, 4);
	memcpy(&sizeofcmds, base + 20, 4);
	if ( magic != DYLD_SIM_OVR_MH_MAGIC_64 )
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
		if ( c == DYLD_SIM_OVR_LC_SEGMENT_64 && size >= 72 && strncmp((const char*)cmd + 8, "__LINKEDIT", 16) == 0 ) {
			memcpy(&leVMAddr, cmd + 24, 8);
			memcpy(&leFileOff, cmd + 40, 8);
			memcpy(&leFileSize, cmd + 48, 8);
			haveLinkedit = 1;
		}
		else if ( c == DYLD_SIM_OVR_LC_SYMTAB && size >= 24 ) {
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
 * Checks the known build and returns the address of
 * dyld_shared_cache_some_image_overridden(); 0 when anything differs.
 */
static inline uintptr_t dyld_sim_ovr_find_api(uintptr_t loadAddress, uint64_t preferredLoadAddress)
{
	uintptr_t fn = dyld_sim_ovr_find_symbol(loadAddress, preferredLoadAddress, dyld_sim_ovr_api_symbol);
	uintptr_t inc = dyld_sim_ovr_find_symbol(loadAddress, preferredLoadAddress, dyld_sim_ovr_count_symbol);
	if ( fn == 0 || inc == 0 || (fn & 3) != 0 || (inc & 3) != 0 )
		return 0;
	if ( !dyld_sim_code_equal((const void*)fn, &dyld_sim_ovr_api_1378) )
		return 0;
	if ( !dyld_sim_code_equal((const void*)inc, &dyld_sim_ovr_count_1378) )
		return 0;
	return fn;
}

/* Rewrites the two compares (the caller makes fn+0x24..fn+0x43 writable and flushes). */
static inline void dyld_sim_ovr_patch_api(uintptr_t fn)
{
	const uint32_t cmp = DYLD_SIM_OVR_CMP_W19(DYLD_SIM_OVR_HOST_LIBSYSTEM_COUNT);
	const uint32_t logCset = DYLD_SIM_OVR_CSET_HI(8);
	const uint32_t resultCset = DYLD_SIM_OVR_CSET_HI(0);
	memcpy((void*)(fn + DYLD_SIM_OVR_LOG_CMP), &cmp, 4);
	memcpy((void*)(fn + DYLD_SIM_OVR_LOG_CSET), &logCset, 4);
	memcpy((void*)(fn + DYLD_SIM_OVR_RESULT_CMP), &cmp, 4);
	memcpy((void*)(fn + DYLD_SIM_OVR_RESULT_CSET), &resultCset, 4);
}

#endif /* DYLD_SIM_OVERRIDES_H */
