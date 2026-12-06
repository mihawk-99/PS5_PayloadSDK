/*
 * PS5 Platform - the title heap: malloc and its family in direct memory.
 * Copyright (C) 2026 Mihawk
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The console's libc serves malloc from a private heap that runs out long
 * before the title does: the Vulkan CTS exhausted it building its first
 * shader (an 8 KiB operator new refused), and the RetroArch title's cores did
 * the same with a few hundred MB of flexible memory still free. Direct memory
 * is a separate pool of 12 GiB (docs/PROBE.md).
 *
 * The title heap serves the title's own allocations from direct memory:
 * dlmalloc 2.8.6 (src/dlmalloc, MIT) as locked mspaces, one for each
 * allocating thread up to eight, whose segments are direct memory mapped CPU
 * read-write inside one reserved range, so a pointer is the heap's exactly
 * when it lies in that range; a block goes back to its own mspace from any
 * thread. libc's private heap is
 * left to the system libraries, which allocate from it themselves.
 *
 * A title links it with these flags, which route every reference its own
 * objects make (C, C++ through libc++'s operator new, the Vulkan driver) to
 * the heap:
 *
 *   --wrap=malloc --wrap=calloc --wrap=realloc --wrap=free
 *   --wrap=posix_memalign --wrap=aligned_alloc --wrap=memalign
 *   --wrap=malloc_usable_size --wrap=reallocf --wrap=reallocarray
 *   --wrap=getline --wrap=getdelim
 *
 * The last two matter because libc's own getline and getdelim reallocate the
 * caller's buffer with libc's allocator. Pointers libc allocated itself
 * (strdup, asprintf, realpath, scandir, ...) stay libc's: free and realloc
 * send them back to it. When direct memory is exhausted, or the range cannot
 * be reserved, allocations fall back to libc.
 */
#ifndef PS5PLATFORM_HEAP_H
#define PS5PLATFORM_HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where the heap's range is asked for, and how large it is: the whole direct
 * pool and room for its segments to move. From 0x10_0000_0000, 16 GiB is
 * reserved at the hint itself (docs/PROBE.md); guest-memory arenas take
 * 0x10_0000_0000 first, and the Vulkan driver's device memory starts at
 * 0x40_0000_0000. */
#define PS5_HEAP_HINT ((uintptr_t)0x2000000000ull)
#define PS5_HEAP_RANGE ((size_t)16 << 30)

struct ps5_heap_stats {
   /* The reserved range; zero before the first allocation or when it was
    * refused. */
   uintptr_t range_base;
   size_t range_bytes;
   /* Direct memory mapped for the heap now, and the most it has held. */
   size_t mapped_bytes;
   size_t peak_bytes;
   unsigned segments;
   /* Allocations the heap could not serve and libc did. */
   unsigned long long libc_fallbacks;
   /* The arenas made so far: one for each allocating thread, up to eight. */
   unsigned arenas;
   /* What the arenas hold in blocks handed out; the rest of mapped_bytes is
    * free inside their segments. */
   size_t in_use_bytes;
};

/* Gives back each arena's free top and its segments with nothing in them. A
 * free does that only past 32 MiB at an arena's top and every few thousand
 * frees: a title calls this now and then (every 10 s, say) so that what a
 * burst took goes back to the pool it shares with its GPU and its guest. */
#define PS5_HEAP_TRIM 1
void ps5_heap_trim(void);

void ps5_heap_stats(struct ps5_heap_stats *stats);

/* A title's own look at what it allocates (a profile of its heap by caller):
 * the wraps call allocated with every block they hand out and freed with every
 * block they take back, libc's fallbacks included; a realloc is the old block
 * freed and the new one allocated. The functions must not allocate. NULLs end
 * it. */
typedef void (*ps5_heap_allocated_fn)(void *pointer, size_t bytes);
typedef void (*ps5_heap_freed_fn)(void *pointer);
void ps5_heap_trace(ps5_heap_allocated_fn allocated, ps5_heap_freed_fn freed);

/* The heap itself, for a title with an allocator of its own: NULL when direct
 * memory refuses, with no fallback. realloc, free and usable_size take the
 * heap's blocks only (ps5_heap_owns). */
void *ps5_heap_malloc(size_t bytes);
void *ps5_heap_calloc(size_t count, size_t bytes);
void *ps5_heap_memalign(size_t alignment, size_t bytes);
void *ps5_heap_realloc(void *pointer, size_t bytes);
void ps5_heap_free(void *pointer);
size_t ps5_heap_usable_size(const void *pointer);

/* Whether a pointer is the heap's. */
bool ps5_heap_owns(const void *pointer);

/* Blocks of `bytes` or more are served from arenas of their own (0, the
 * default: from the thread's arena, like the rest). An arena gives a segment
 * back only when nothing is left in it, so a small block that stays holds
 * the room of every large one freed beside it: a title that let go of 300 MiB
 * of shader modules kept 730 MiB mapped for 368 MiB in use. Apart, the large
 * blocks' segments empty when they go. Blocks made before the call stay
 * where they are. */
#define PS5_HEAP_LARGE 1
void ps5_heap_large_from(size_t bytes);

/* Which code holds the heap's blocks. One block in each `every` bytes handed
 * out is recorded with the stack that asked for it, and forgotten when it is
 * freed: what is recorded at a moment is a sample of what is live at that
 * moment, each record standing for the bytes handed out since the one
 * before. The stack is the chain of frame pointers within the thread's own
 * stack, so code built without them shortens it. Off until started; a free
 * then costs a look at up to eight words. */
#define PS5_HEAP_SAMPLE 1
#define PS5_HEAP_SAMPLE_DEPTH 20

/* The live records of one stack. */
struct ps5_heap_sample_group {
   /* The bytes its records stand for, and how many they are. */
   size_t bytes;
   unsigned samples;
   /* When its oldest and newest live records were made, in seconds from the
    * start of the sampling. */
   unsigned first_second, last_second;
   /* Return addresses, the innermost first. */
   unsigned depth;
   uintptr_t pcs[PS5_HEAP_SAMPLE_DEPTH];
};

struct ps5_heap_sample_totals {
   size_t every;
   /* Every live record, grouped or not. */
   size_t bytes;
   unsigned samples;
   /* The stacks told apart; records past the table of them are counted in
    * the totals alone. */
   unsigned groups;
   /* Blocks that should have been recorded and found no room. */
   unsigned long long dropped;
   unsigned seconds;
};

/* false when the tables cannot be had. Starting again forgets what was
 * recorded. */
bool ps5_heap_sample_start(size_t every);
void ps5_heap_sample_stop(void);
/* The `most` largest groups, the largest first; how many were written. */
unsigned ps5_heap_sample_groups(struct ps5_heap_sample_group *groups, unsigned most,
                                struct ps5_heap_sample_totals *totals);

#ifdef __cplusplus
}
#endif

#endif /* PS5PLATFORM_HEAP_H */
