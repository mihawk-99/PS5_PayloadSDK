/*
 * PS5 Platform - the title heap (include/ps5platform/heap.h).
 * Copyright (C) 2026 Mihawk
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * One reserved range holds every segment dlmalloc maps (src/dlmalloc/
 * mspace.c). A segment is direct memory allocated for it and mapped at a
 * fixed address in the range, first fit; when dlmalloc returns one, it is
 * unmapped, the range is reserved again under it, and the direct memory is
 * released. dlmalloc joins a segment to the one before it when the two are
 * adjacent, so a return can span several of the segments recorded here.
 *
 * The heap is several dlmalloc mspaces, its arenas, which map their
 * segments from the one range. A thread allocates from the arena it was
 * given at its first allocation, round robin, so threads allocating at once
 * wait on each other only when they share one: with one lock over the heap,
 * RADV's shader compiles took twice as long on eight threads (measured on the
 * host, 2026-09-28), and a title compiles pipelines on several. Each block
 * records its arena (dlmalloc's FOOTERS), so a free or realloc from any
 * thread goes to the arena the block came from. Arenas map and return
 * segments under a lock of the table's own.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* the host tests: glibc's pthread_getattr_np */
#endif
#include "ps5platform/heap.h"

#include "placement.h"
#include "ps5platform/kernel.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#if !defined(__linux__)
#include <pthread_np.h>
#endif
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

/* src/dlmalloc/mspace.c */
#include "dlmalloc/names.h"
typedef void *mspace;
mspace create_mspace(size_t capacity, int locked);
void *mspace_malloc(mspace space, size_t bytes);
void *mspace_calloc(mspace space, size_t count, size_t bytes);
void *mspace_realloc(mspace space, void *pointer, size_t bytes);
void *mspace_memalign(mspace space, size_t alignment, size_t bytes);
size_t mspace_usable_size(const void *pointer);
void mspace_free(mspace space, void *pointer);
size_t ps5p_mspace_in_use(mspace space);
int ps5p_mspace_trim(mspace space);


/* Enough segments of the arenas' 2 MiB granularity (src/dlmalloc/mspace.c) to
 * fill the whole range: 16 GiB / 2 MiB. */
#define HEAP_MAX_SEGMENTS 8192
/* Left unmapped between two mappings, so that dlmalloc never joins them into
 * one segment. It gives a segment back only whole, and one that grew by
 * joining is held by any block left anywhere in it: after a title had compiled
 * its shaders its heap stayed at 3.4 GiB mapped with 0.7 GiB in use, and the
 * game beside it ran out of direct memory. Apart, the segments nothing is left
 * in go back wherever they lie (2.2 GiB mapped in the same run). */
#define HEAP_GAP HEAP_UNIT
#define HEAP_UNIT PS5P_DIRECT_UNIT
#define HEAP_PROTECTION (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)

struct heap_segment {
   size_t offset;
   size_t bytes;
   int64_t direct_start;
};

/* Sorted by offset. */
static struct heap_segment segments[HEAP_MAX_SEGMENTS];
static unsigned segment_count;
static size_t mapped_bytes, peak_bytes;
static unsigned long long libc_fallbacks;

static uintptr_t range_base;
static size_t range_bytes;

#define HEAP_ARENAS 8
/* After the threads' arenas: the large blocks', when ps5_heap_large_from
 * names a size. Two, so that two threads making large blocks at once do not
 * always wait on each other. */
#define HEAP_LARGE_ARENAS 2
#define HEAP_ALL_ARENAS (HEAP_ARENAS + HEAP_LARGE_ARENAS)

/* 0 none, 1 in progress, 2 ready, 3 refused. */
static int range_state;
static mspace arenas[HEAP_ALL_ARENAS];
static int arena_states[HEAP_ALL_ARENAS];
/* 0: no arena of their own. */
static size_t large_from;
static unsigned arena_next;
static pthread_key_t arena_key;
static pthread_once_t arena_key_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t segment_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
reserve_range(void)
{
   /* The whole pool first; a console with less space free gets less. */
   for (size_t bytes = PS5_HEAP_RANGE; bytes >= ((size_t)1 << 30); bytes /= 2) {
      void *address = NULL;
      if (ps5p_reserve_placed(bytes, PS5_HEAP_HINT, HEAP_UNIT, -1, &address) == 0) {
         range_base = (uintptr_t)address;
         range_bytes = bytes;
         return true;
      }
   }
   return false;
}

/* Direct memory is handed out in physically contiguous pieces, and a long
 * session leaves the pool in hundreds of them: a title with 913 MiB free in
 * 281 pieces, the largest 48 MiB, was refused every block past that and its
 * shader translations ended in std::bad_alloc. When no one piece is long
 * enough, the span is mapped from pieces of an arena's granularity, each a
 * segment of its own next to the last: what the arena's own 2 MiB growth
 * leaves, so heap_unmap_locked returns the span whole or from any 2 MiB
 * boundary a trim asks for, as it does for those. */
#define HEAP_PIECE ((size_t)2 << 20)

static void *
heap_map_pieces_locked(unsigned slot, size_t offset, size_t bytes)
{
   const unsigned first = slot;
   size_t done = 0;
   while (done < bytes && segment_count < HEAP_MAX_SEGMENTS) {
      const size_t piece = bytes - done < HEAP_PIECE ? bytes - done : HEAP_PIECE;
      int64_t start = -1;
      if (ps5p_allocate_direct(piece, &start) != 0)
         break;
      void *const at = (void *)(range_base + offset + done);
      void *mapped = at;
      if (sceKernelMapDirectMemory(&mapped, piece, HEAP_PROTECTION, PS5_KERNEL_MAP_FIXED, start, HEAP_UNIT) != 0 ||
          mapped != at) {
         sceKernelReleaseDirectMemory(start, piece);
         break;
      }
      memmove(&segments[slot + 1], &segments[slot], (segment_count - slot) * sizeof(segments[0]));
      segments[slot] = (struct heap_segment){.offset = offset + done, .bytes = piece, .direct_start = start};
      slot++;
      segment_count++;
      mapped_bytes += piece;
      done += piece;
   }
   if (done == bytes) {
      if (mapped_bytes > peak_bytes)
         peak_bytes = mapped_bytes;
      return (void *)(range_base + offset);
   }
   for (unsigned i = first; i < slot; i++) {
      void *at = (void *)(range_base + segments[i].offset);
      sceKernelMunmap(at, segments[i].bytes);
      sceKernelReserveVirtualRange(&at, segments[i].bytes, PS5_KERNEL_MAP_FIXED, PS5P_PAGE);
      sceKernelReleaseDirectMemory(segments[i].direct_start, segments[i].bytes);
      mapped_bytes -= segments[i].bytes;
   }
   memmove(&segments[first], &segments[slot], (segment_count - slot) * sizeof(segments[0]));
   segment_count -= slot - first;
   return (void *)-1;
}

static void *
heap_map_locked(size_t bytes)
{
   bytes = ps5p_round_up(bytes, HEAP_UNIT);
   if (bytes == 0 || segment_count >= HEAP_MAX_SEGMENTS)
      return (void *)-1;

   unsigned slot = 0;
   size_t offset = 0;
   for (; slot < segment_count; slot++) {
      /* A block mapped from pieces has them back to back, the next piece
       * before the gap its neighbour would leave: no room there, not the
       * whole range. */
      if (segments[slot].offset >= offset && segments[slot].offset - offset >= bytes + HEAP_GAP)
         break;
      offset = segments[slot].offset + segments[slot].bytes + HEAP_GAP;
   }
   if (offset > range_bytes || range_bytes - offset < bytes)
      return (void *)-1;

   int64_t start = -1;
   if (ps5p_allocate_direct(bytes, &start) != 0)
      return bytes > HEAP_PIECE ? heap_map_pieces_locked(slot, offset, bytes) : (void *)-1;
   void *const at = (void *)(range_base + offset);
   void *mapped = at;
   if (sceKernelMapDirectMemory(&mapped, bytes, HEAP_PROTECTION, PS5_KERNEL_MAP_FIXED, start,
                                HEAP_UNIT) != 0 ||
       mapped != at) {
      sceKernelReleaseDirectMemory(start, bytes);
      return (void *)-1;
   }

   memmove(&segments[slot + 1], &segments[slot],
           (segment_count - slot) * sizeof(segments[0]));
   segments[slot] = (struct heap_segment){.offset = offset, .bytes = bytes, .direct_start = start};
   segment_count++;
   mapped_bytes += bytes;
   if (mapped_bytes > peak_bytes)
      peak_bytes = mapped_bytes;
   return at;
}

void *
ps5p_heap_map(size_t bytes)
{
   pthread_mutex_lock(&segment_lock);
   void *const at = heap_map_locked(bytes);
   pthread_mutex_unlock(&segment_lock);
   return at;
}

static int
heap_unmap_locked(void *address, size_t bytes)
{
   if ((uintptr_t)address < range_base)
      return -1;
   const size_t offset = (uintptr_t)address - range_base;
   unsigned first = 0;
   while (first < segment_count && segments[first].offset < offset)
      first++;
   if (first == segment_count || segments[first].offset != offset)
      return -1;
   /* The segments must tile the span exactly: dlmalloc returns whole
    * segments, joined or not, and treats a refusal as nothing returned. */
   unsigned last = first;
   size_t covered = 0;
   while (last < segment_count && covered < bytes &&
          segments[last].offset == offset + covered) {
      covered += segments[last].bytes;
      last++;
   }
   if (covered != bytes)
      return -1;

   for (unsigned i = first; i < last; i++) {
      void *at = (void *)(range_base + segments[i].offset);
      sceKernelMunmap(at, segments[i].bytes);
      sceKernelReserveVirtualRange(&at, segments[i].bytes, PS5_KERNEL_MAP_FIXED, PS5P_PAGE);
      sceKernelReleaseDirectMemory(segments[i].direct_start, segments[i].bytes);
      mapped_bytes -= segments[i].bytes;
   }
   memmove(&segments[first], &segments[last], (segment_count - last) * sizeof(segments[0]));
   segment_count -= last - first;
   return 0;
}

int
ps5p_heap_unmap(void *address, size_t bytes)
{
   pthread_mutex_lock(&segment_lock);
   const int result = heap_unmap_locked(address, bytes);
   pthread_mutex_unlock(&segment_lock);
   return result;
}

/* Once, by whichever thread asks first; the others wait for it. */
static bool
once(int *state, bool (*make)(void *), void *context)
{
   int seen = __atomic_load_n(state, __ATOMIC_ACQUIRE);
   if (seen == 0 &&
       __atomic_compare_exchange_n(state, &seen, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      __atomic_store_n(state, make(context) ? 2 : 3, __ATOMIC_RELEASE);
   /* A real-time waiter must let a preempted initializer run. sched_yield
    * need not schedule a lower-priority owner on the same CPU. */
   while ((seen = __atomic_load_n(state, __ATOMIC_ACQUIRE)) == 1) {
      const struct timespec pause = {0, 50000};
      nanosleep(&pause, NULL);
   }
   return seen == 2;
}

static bool
make_range(void *unused)
{
   (void)unused;
   return reserve_range();
}

static bool
make_arena(void *slot)
{
   mspace *const arena = slot;
   *arena = create_mspace(0, 1);
   return *arena != NULL;
}

static mspace
arena(unsigned index)
{
   return once(&arena_states[index], make_arena, &arenas[index]) ? arenas[index] : NULL;
}

static void
make_arena_key(void)
{
   pthread_key_create(&arena_key, NULL);
}

/* The calling thread's arena: given at its first allocation (the key's
 * values are the arena's index plus one), made when first given. An arena
 * that cannot be made leaves its threads the first one. A large block goes
 * to one of the large blocks' arenas, by the thread's slot. */
static mspace
title_heap(size_t bytes)
{
   if (!once(&range_state, make_range, NULL))
      return NULL;
   pthread_once(&arena_key_once, make_arena_key);
   uintptr_t slot = (uintptr_t)pthread_getspecific(arena_key);
   if (slot == 0) {
      slot = __atomic_fetch_add(&arena_next, 1, __ATOMIC_RELAXED) % HEAP_ARENAS + 1;
      pthread_setspecific(arena_key, (void *)slot);
   }
   const size_t large = __atomic_load_n(&large_from, __ATOMIC_RELAXED);
   if (large != 0 && bytes >= large) {
      const mspace apart = arena(HEAP_ARENAS + ((unsigned)slot - 1) % HEAP_LARGE_ARENAS);
      if (apart)
         return apart;
   }
   const mspace space = arena((unsigned)slot - 1);
   return space || slot == 1 ? space : arena(0);
}

/* A block's own arena frees and resizes it, whichever is named (FOOTERS). */
static mspace
any_arena(void)
{
   return arenas[0];
}

bool
ps5_heap_owns(const void *pointer)
{
   if (__atomic_load_n(&range_state, __ATOMIC_ACQUIRE) != 2)
      return false;
   return (uintptr_t)pointer - range_base < range_bytes;
}

void
ps5_heap_stats(struct ps5_heap_stats *stats)
{
   const bool ready = __atomic_load_n(&range_state, __ATOMIC_ACQUIRE) == 2;
   stats->range_base = ready ? range_base : 0;
   stats->range_bytes = ready ? range_bytes : 0;
   /* Read without the segment lock: a report, not a decision. */
   stats->mapped_bytes = mapped_bytes;
   stats->peak_bytes = peak_bytes;
   stats->segments = segment_count;
   stats->arenas = 0;
   for (unsigned i = 0; i < HEAP_ARENAS; i++)
      stats->arenas += __atomic_load_n(&arena_states[i], __ATOMIC_ACQUIRE) == 2;
   stats->libc_fallbacks = __atomic_load_n(&libc_fallbacks, __ATOMIC_RELAXED);
   stats->in_use_bytes = 0;
   for (unsigned i = 0; i < HEAP_ALL_ARENAS; i++)
      if (__atomic_load_n(&arena_states[i], __ATOMIC_ACQUIRE) == 2)
         stats->in_use_bytes += ps5p_mspace_in_use(arenas[i]);
}

void
ps5_heap_trim(void)
{
   for (unsigned i = 0; i < HEAP_ALL_ARENAS; i++)
      if (__atomic_load_n(&arena_states[i], __ATOMIC_ACQUIRE) == 2)
         ps5p_mspace_trim(arenas[i]);
}

void
ps5_heap_large_from(size_t bytes)
{
   __atomic_store_n(&large_from, bytes, __ATOMIC_RELAXED);
}

void
ps5p_heap_count_fallback(void)
{
   __atomic_fetch_add(&libc_fallbacks, 1, __ATOMIC_RELAXED);
}

/* -------------------------------------------------------- the sampling */

#define SAMPLE_SLOTS ((size_t)1 << 16)
/* A free looks at this many keys at most: one cache line. */
#define SAMPLE_PROBE 8
#define SAMPLE_GROUPS ((size_t)1 << 12)
#define SAMPLE_EMPTY ((uintptr_t)0)
/* A slot whose block was freed: taken again by a later record, and not the
 * end of a free's search. */
#define SAMPLE_USED ((uintptr_t)1)

struct sample {
   size_t bytes;
   uint32_t second;
   uint32_t depth;
   uintptr_t pcs[PS5_HEAP_SAMPLE_DEPTH];
};

/* 0 while off. */
static size_t sample_every;
/* Handed out since the last record. */
static size_t sample_pending;
/* The blocks recorded, apart from their records so that a free's search stays
 * in one cache line. A record is written before its key is. */
static uintptr_t *sample_keys;
static struct sample *samples;
static struct ps5_heap_sample_group *sample_groups;
static unsigned long long sample_dropped;
static time_t sample_started;
/* Over the records' writes and the groups. A free takes no lock. */
static pthread_mutex_t sample_lock = PTHREAD_MUTEX_INITIALIZER;

static size_t
sample_slot(uintptr_t pointer)
{
   return (size_t)(((uint64_t)(pointer >> 4) * UINT64_C(0x9e3779b97f4a7c15)) >> 48) & (SAMPLE_SLOTS - 1);
}

/* The end of the calling thread's stack, 0 when `here` is not in it (a stack
 * the thread was not made with). The attribute object is the system's own to
 * allocate, not this heap's. */
static uintptr_t
sample_stack_end(uintptr_t here)
{
   pthread_attr_t attributes;
   void *base = NULL;
   size_t bytes = 0;
#if defined(__linux__)
   if (pthread_getattr_np(pthread_self(), &attributes) != 0)
      return 0;
#else
   if (pthread_attr_init(&attributes) != 0)
      return 0;
   if (pthread_attr_get_np(pthread_self(), &attributes) != 0) {
      pthread_attr_destroy(&attributes);
      return 0;
   }
#endif
   const int got = pthread_attr_getstack(&attributes, &base, &bytes);
   pthread_attr_destroy(&attributes);
   if (got != 0 || here < (uintptr_t)base || here >= (uintptr_t)base + bytes)
      return 0;
   return (uintptr_t)base + bytes;
}

static __attribute__((noinline)) void
sample_take(void *pointer)
{
   const size_t every = __atomic_load_n(&sample_every, __ATOMIC_RELAXED);
   const size_t bytes = __atomic_exchange_n(&sample_pending, 0, __ATOMIC_RELAXED);
   if (every == 0 || bytes < every) {
      /* Another thread recorded what was pending. */
      __atomic_fetch_add(&sample_pending, bytes, __ATOMIC_RELAXED);
      return;
   }
   struct sample taken = {.bytes = bytes};
   struct timespec now = {0};
   clock_gettime(CLOCK_MONOTONIC, &now);
   taken.second = (uint32_t)(now.tv_sec - sample_started);
   /* A frame is the caller's frame pointer and the return address above it.
    * Each must lie in this thread's stack, above the one before it. */
   const uintptr_t *frame = __builtin_frame_address(0);
   const uintptr_t low = (uintptr_t)frame, high = sample_stack_end(low);
   while (taken.depth < PS5_HEAP_SAMPLE_DEPTH && (uintptr_t)frame >= low &&
          (uintptr_t)frame + 2 * sizeof *frame <= high && ((uintptr_t)frame & (sizeof *frame - 1)) == 0) {
      taken.pcs[taken.depth++] = frame[1];
      const uintptr_t *const above = (const uintptr_t *)frame[0];
      if (above <= frame)
         break;
      frame = above;
   }
   if (taken.depth == 0)
      taken.pcs[taken.depth++] = (uintptr_t)__builtin_return_address(0);

   pthread_mutex_lock(&sample_lock);
   size_t slot = sample_slot((uintptr_t)pointer);
   bool placed = false;
   for (unsigned i = 0; i < SAMPLE_PROBE && !placed; i++, slot = (slot + 1) & (SAMPLE_SLOTS - 1))
      if (__atomic_load_n(&sample_keys[slot], __ATOMIC_ACQUIRE) <= SAMPLE_USED) {
         samples[slot] = taken;
         __atomic_store_n(&sample_keys[slot], (uintptr_t)pointer, __ATOMIC_RELEASE);
         placed = true;
      }
   sample_dropped += !placed;
   pthread_mutex_unlock(&sample_lock);
}

static inline void *
sample_made(void *pointer, size_t bytes)
{
   const size_t every = __atomic_load_n(&sample_every, __ATOMIC_RELAXED);
   if (every != 0 && pointer != NULL && __atomic_add_fetch(&sample_pending, bytes, __ATOMIC_RELAXED) >= every)
      sample_take(pointer);
   return pointer;
}

static inline void
sample_freed(const void *pointer)
{
   uintptr_t *const keys = __atomic_load_n(&sample_keys, __ATOMIC_ACQUIRE);
   if (keys == NULL)
      return;
   size_t slot = sample_slot((uintptr_t)pointer);
   for (unsigned i = 0; i < SAMPLE_PROBE; i++, slot = (slot + 1) & (SAMPLE_SLOTS - 1)) {
      uintptr_t key = __atomic_load_n(&keys[slot], __ATOMIC_ACQUIRE);
      if (key == SAMPLE_EMPTY)
         return;
      if (key == (uintptr_t)pointer) {
         __atomic_compare_exchange_n(&keys[slot], &key, SAMPLE_USED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
         return;
      }
   }
}

bool
ps5_heap_sample_start(size_t every)
{
   if (every == 0)
      return false;
   ps5_heap_sample_stop();
   /* Made before the lock is taken and while nothing is recorded: these are
    * the heap's own blocks. */
   uintptr_t *keys = __atomic_load_n(&sample_keys, __ATOMIC_ACQUIRE);
   if (keys == NULL) {
      keys = ps5_heap_calloc(SAMPLE_SLOTS, sizeof *keys);
      struct sample *const records = ps5_heap_calloc(SAMPLE_SLOTS, sizeof *records);
      struct ps5_heap_sample_group *const groups = ps5_heap_calloc(SAMPLE_GROUPS, sizeof *groups);
      if (!keys || !records || !groups) {
         ps5_heap_free(keys);
         ps5_heap_free(records);
         ps5_heap_free(groups);
         return false;
      }
      pthread_mutex_lock(&sample_lock);
      samples = records;
      sample_groups = groups;
      __atomic_store_n(&sample_keys, keys, __ATOMIC_RELEASE);
      pthread_mutex_unlock(&sample_lock);
   }
   struct timespec now = {0};
   clock_gettime(CLOCK_MONOTONIC, &now);
   pthread_mutex_lock(&sample_lock);
   for (size_t slot = 0; slot < SAMPLE_SLOTS; slot++)
      __atomic_store_n(&keys[slot], SAMPLE_EMPTY, __ATOMIC_RELEASE);
   sample_dropped = 0;
   sample_started = now.tv_sec;
   __atomic_store_n(&sample_pending, 0, __ATOMIC_RELAXED);
   __atomic_store_n(&sample_every, every, __ATOMIC_RELAXED);
   pthread_mutex_unlock(&sample_lock);
   return true;
}

void
ps5_heap_sample_stop(void)
{
   __atomic_store_n(&sample_every, 0, __ATOMIC_RELAXED);
}

unsigned
ps5_heap_sample_groups(struct ps5_heap_sample_group *groups, unsigned most, struct ps5_heap_sample_totals *totals)
{
   memset(totals, 0, sizeof *totals);
   const uintptr_t *const keys = __atomic_load_n(&sample_keys, __ATOMIC_ACQUIRE);
   if (keys == NULL)
      return 0;
   struct timespec now = {0};
   clock_gettime(CLOCK_MONOTONIC, &now);
   pthread_mutex_lock(&sample_lock);
   totals->every = __atomic_load_n(&sample_every, __ATOMIC_RELAXED);
   totals->dropped = sample_dropped;
   totals->seconds = (unsigned)(now.tv_sec - sample_started);
   memset(sample_groups, 0, SAMPLE_GROUPS * sizeof *sample_groups);
   for (size_t slot = 0; slot < SAMPLE_SLOTS; slot++) {
      if (__atomic_load_n(&keys[slot], __ATOMIC_ACQUIRE) <= SAMPLE_USED)
         continue;
      /* A free may end this record now; it stays readable, and is counted as
       * of a moment ago. */
      const struct sample *const taken = &samples[slot];
      totals->bytes += taken->bytes;
      totals->samples++;
      uint64_t hash = taken->depth;
      for (unsigned i = 0; i < taken->depth; i++)
         hash = (hash ^ taken->pcs[i]) * UINT64_C(0x100000001b3);
      size_t at = (size_t)(hash >> 20) & (SAMPLE_GROUPS - 1);
      for (size_t tries = 0; tries < SAMPLE_GROUPS; tries++, at = (at + 1) & (SAMPLE_GROUPS - 1)) {
         struct ps5_heap_sample_group *const group = &sample_groups[at];
         if (group->samples == 0) {
            if (totals->groups == SAMPLE_GROUPS - 1)
               break;
            totals->groups++;
            group->depth = taken->depth;
            memcpy(group->pcs, taken->pcs, taken->depth * sizeof taken->pcs[0]);
            group->first_second = group->last_second = taken->second;
         } else if (group->depth != taken->depth ||
                    memcmp(group->pcs, taken->pcs, taken->depth * sizeof taken->pcs[0]) != 0) {
            continue;
         }
         group->bytes += taken->bytes;
         group->samples++;
         if (taken->second < group->first_second)
            group->first_second = taken->second;
         if (taken->second > group->last_second)
            group->last_second = taken->second;
         break;
      }
   }
   unsigned written = 0;
   for (; written < most; written++) {
      struct ps5_heap_sample_group *largest = NULL;
      for (size_t at = 0; at < SAMPLE_GROUPS; at++)
         if (sample_groups[at].bytes != 0 && (!largest || sample_groups[at].bytes > largest->bytes))
            largest = &sample_groups[at];
      if (!largest)
         break;
      groups[written] = *largest;
      largest->bytes = 0;
   }
   pthread_mutex_unlock(&sample_lock);
   return written;
}

/* ------------------------------------------------------------ the heap */

void *
ps5_heap_malloc(size_t bytes)
{
   const mspace space = title_heap(bytes);
   return space ? sample_made(mspace_malloc(space, bytes), bytes) : NULL;
}

void *
ps5_heap_calloc(size_t count, size_t bytes)
{
   /* (a product that overflows is refused by the arena, whichever it is) */
   const mspace space = title_heap(bytes != 0 && count > SIZE_MAX / bytes ? SIZE_MAX : count * bytes);
   return space ? sample_made(mspace_calloc(space, count, bytes), count * bytes) : NULL;
}

void *
ps5_heap_memalign(size_t alignment, size_t bytes)
{
   const mspace space = title_heap(bytes);
   return space ? sample_made(mspace_memalign(space, alignment, bytes), bytes) : NULL;
}

void *
ps5_heap_realloc(void *pointer, size_t bytes)
{
   if (!pointer)
      return ps5_heap_malloc(bytes);
   /* As a free and a block made: its record, if it had one, goes with the
    * old size. */
   sample_freed(pointer);
   return sample_made(mspace_realloc(any_arena(), pointer, bytes), bytes);
}

void
ps5_heap_free(void *pointer)
{
   if (pointer) {
      sample_freed(pointer);
      mspace_free(any_arena(), pointer);
   }
}

size_t
ps5_heap_usable_size(const void *pointer)
{
   return pointer ? mspace_usable_size(pointer) : 0;
}

