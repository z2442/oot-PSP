#ifndef ALLOCA_H
#define ALLOCA_H

#include "stddef.h"

#ifndef alloca
void* alloca(size_t);
#define alloca(size) __builtin_alloca(size)
#endif

#endif
