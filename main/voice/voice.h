#pragma once
#include <stddef.h>
#include "sdkconfig.h"

#ifdef CONFIG_VOICE_ENABLED
void voice_start(void);
void voice_status(char *out, size_t size);
#else
static inline void voice_start(void) {}
static inline void voice_status(char *out, size_t size)
{
    if (out && size) out[0] = 0;
}
#endif
