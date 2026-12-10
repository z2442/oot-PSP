#ifndef OOT_PC_COMPAT_H
#define OOT_PC_COMPAT_H

/* Force-included into every translation unit of the PC (x86-64 Windows) build. */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "assert.h"
#include "math.h"

/* The MinGW CRT defines errno as a macro; the decomp uses it as a struct
 * field name (OSContStatus and friends) and never reads the C errno. */
#undef errno

#endif
