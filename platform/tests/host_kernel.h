/*
 * PS5 Platform - the host's stand-in kernel, for tests (tests/host_kernel.c).
 * Copyright (C) 2026 Mihawk
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5PLATFORM_HOST_KERNEL_H
#define PS5PLATFORM_HOST_KERNEL_H

#include <stdbool.h>

enum {
   HOST_CALL_NONE,
   HOST_CALL_ALLOCATE,
   HOST_CALL_MAP,
   HOST_CALL_PROTECT,
   HOST_CALL_RESERVE,
};

/* The nth next call of that kind fails; with nth -1, every call fails until
 * host_fail(HOST_CALL_NONE, 0). */
void host_fail(int call, int nth);
/* In payload mode the plain direct-memory allocation is refused (a payload has no budget of its own); the ForApp one still works. */
void host_payload_mode(bool on);
/* Direct-memory allocations outstanding. */
long long host_direct_allocations(void);
#include <stddef.h>
/* No piece of direct memory longer than this is found or given, as in a
 * fragmented pool (0: no limit). */
void host_direct_piece_limit(size_t bytes);
/* What sceKernelDebugOutText has written, as one string. */
void host_klog_text(char *out, unsigned long size);

#endif /* PS5PLATFORM_HOST_KERNEL_H */
