#ifndef SIGNALING_CPP_COMPAT_SYS_ATOMIC_H
#define SIGNALING_CPP_COMPAT_SYS_ATOMIC_H

#include <stdint.h>

static inline int32_t atomic_increment32(volatile int32_t* value) { return __atomic_add_fetch(value, 1, __ATOMIC_SEQ_CST); }

static inline int32_t atomic_decrement32(volatile int32_t* value) { return __atomic_sub_fetch(value, 1, __ATOMIC_SEQ_CST); }

#endif
