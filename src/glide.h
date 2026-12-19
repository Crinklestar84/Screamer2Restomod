#pragma once
#include <stdint.h>
typedef struct GlideFn { const char *name; uint32_t (*fn)(const uint32_t *a); } GlideFn;
const GlideFn *glide_lookup(const char *name);
void glide_loadlib(CPU *c);
void glide_getproc(CPU *c);
void glide_dispatch(CPU *c);
void glide_stats(void);
