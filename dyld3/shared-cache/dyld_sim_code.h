/*
 * Copyright (C) 2026 DjDeveloperr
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
 * How the patches of dyld_sim recognize the build they were written for: the
 * length and the hash of each function they depend on. The functions are
 * Apple's and are not copied here.
 *
 * Plain C, no Mach-O headers, so the host tests build on Linux.
 */
#ifndef DYLD_SIM_CODE_H
#define DYLD_SIM_CODE_H

#include <stddef.h>
#include <stdint.h>

/* A function's length in instructions, and the 64-bit FNV-1a hash of its bytes. */
struct dyld_sim_code {
	uint32_t count;
	uint64_t hash;
};

/*
 * Every step of FNV-1a is one-to-one, so a change within one byte always
 * changes the hash; any other change is missed once in 2^64.
 */
static inline int dyld_sim_code_equal(const void* code, const struct dyld_sim_code* known)
{
	const uint8_t* p = (const uint8_t*)code;
	uint64_t hash = 0xcbf29ce484222325ull;
	for ( size_t i = 0; i < (size_t)known->count * 4; ++i )
		hash = (hash ^ p[i]) * 0x100000001b3ull;
	return hash == known->hash;
}

#endif /* DYLD_SIM_CODE_H */
