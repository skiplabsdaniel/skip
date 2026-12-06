// Thread-local generational mark-region (Immix-style) garbage collector
// (Jalon 2 + Jalon 3).
//
// Design:
// - 100% thread-local (Skip guarantees no cross-thread sharing of mutable
//   objects; shared frozen data lives in the persistent heap).
// - Exact stack roots via a portable shadow stack (`sk_gc_frame_t`),
//   compatible with both native 64-bit and Wasm32 (no LLVM stackmaps needed).
// - Separate 64 KiB aligned blocks for pointer-bearing (`SCAN`) objects and
//   pointerless binary (`NOSCAN`) objects (strings, Bytes, scalar arrays).
// - Non-moving bump-pointer allocation into 256-byte free lines (`old_line_bits
//   == 0`), zero size-class division, zero object relocation (100% safe for
//   raw C runtime pointers and FFI).
// - Generational minor GC: marks only `YOUNG` objects reachable from the
//   shadow stack, `sk_gc_exn_root`, and the deduplicated remembered set
//   (`remset`), promotes surviving lines to `OLD` in place (`old_line_bits |=
//   young_line_bits`), recycles empty 64 KiB blocks via a thread-local cache
//   (returning excess blocks to the OS with `MADV_DONTNEED`), and recycles
//   partially-live blocks' free line-holes without copying.
// - Space-aware write barrier (`SKIP_gc_write_barrier(owner, val)`) with
//   debug verifier (`SK_GC_VERIFY_WB=1`) that scans all live OLD objects before
//   every minor GC and aborts immediately on any unrecorded `OLD -> YOUNG`
//   edge.

#include "runtime.h"

#ifdef SKIP64
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
extern int pthread_getattr_np(pthread_t thread, pthread_attr_t* attr);
#endif
#endif

#ifdef SKIP32
#define __thread
#endif

/*****************************************************************************/
/* Shadow stack & fast-path TLS globals (inlined by preamble64/32.ll). */
/*****************************************************************************/

__thread sk_gc_frame_t* sk_gc_stack_top = NULL;
__thread char* sk_gc_scan_ptr = NULL;
__thread char* sk_gc_scan_end = NULL;
__thread char* sk_gc_noscan_ptr = NULL;
__thread char* sk_gc_noscan_end = NULL;
__thread uintptr_t sk_gc_young_scan_blk = 0;

static __thread void* sk_gc_exn_root = NULL;
static __thread int sk_gc_enabled = 0;
static __thread int sk_gc_in_collect = 0;

void SKIP_gc_push_frame(sk_gc_frame_t* frame, uint32_t count) {
  frame->prev = sk_gc_stack_top;
  frame->count = count;
  frame->reserved = 0;
  sk_gc_stack_top = frame;
}

void SKIP_gc_pop_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame->prev;
}

sk_gc_frame_t* SKIP_gc_get_frame(void) {
  return sk_gc_stack_top;
}

void SKIP_gc_restore_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame;
}

void SKIP_gc_set_exn_root(void* exn) {
  sk_gc_exn_root = exn;
}

static inline int sk_gc_is_active(void) {
  return sk_gc_enabled && !sk_gc_in_collect;
}

/*****************************************************************************/
/* 64 KiB aligned Immix-style blocks + large objects. */
/*****************************************************************************/

#define SK_GC_BLOCK_SIZE ((size_t)65536)
#define SK_GC_BLOCK_MASK (SK_GC_BLOCK_SIZE - 1)
#define SK_GC_LINE_SIZE ((size_t)128)
#define SK_GC_LINE_SHIFT 7
#define SK_GC_LINES_PER_BLOCK 512
#define SK_GC_LINE_WORDS 8
#define SK_GC_FIRST_DATA_LINE 18
#define SK_GC_DATA_START (SK_GC_FIRST_DATA_LINE * SK_GC_LINE_SIZE)  // 2304 B
#define SK_GC_DATA_LINES (SK_GC_LINES_PER_BLOCK - SK_GC_FIRST_DATA_LINE)
#define SK_GC_HEADER_LINES_MASK ((uint64_t)0x3FFFFULL)  // lines 0..17 reserved

#define SK_GC_MIN_ALLOC ((size_t)24)
#define SK_GC_SMALL_MAX ((size_t)8192)
#define SK_GC_RECYCLE_MIN_LINES 128  // >= 16 KiB free lines to recycle block

#define SK_GC_KIND_SCAN 0
#define SK_GC_KIND_NOSCAN 1

#define SK_GC_GEN_YOUNG 0
#define SK_GC_GEN_OLD 1

#ifdef SKIP64
_Static_assert(offsetof(sk_class_inst_t, data) % 8 == 0,
               "sk_class_inst_t.data must be 8-byte aligned on SKIP64");
_Static_assert(offsetof(sk_array_t, data) % 8 == 0,
               "sk_array_t.data must be 8-byte aligned on SKIP64");
_Static_assert(sizeof(sk_string_t) % 8 == 0,
               "sk_string_t header must be 8-byte aligned on SKIP64");
#endif

typedef struct sk_gc_block {
  // 64-byte header (offset 0..63).
  uint8_t kind;
  uint8_t has_young;
  uint8_t in_recyclable;
  uint8_t pad8;
  uint32_t live_count;
  uint32_t next_scan_line;
  uint32_t pad32;
  struct sk_gc_block* prev;
  struct sk_gc_block* next;
  struct sk_gc_block* all_prev;
  struct sk_gc_block* all_next;
  struct sk_gc_block* young_next;
#ifdef SKIP32
  uint32_t pad[7];
#else
  uint64_t pad[1];
#endif
  // Offset 64..127: lines occupied by OLD survivors (lines 0..17 always 1).
  uint64_t old_line_bits[SK_GC_LINE_WORDS];
  // Offset 128..191: lines occupied by YOUNG survivors in current minor GC.
  uint64_t young_line_bits[SK_GC_LINE_WORDS];
  // Offset 192..1215: 1 bit per 8-byte granule (8192 granules per 64 KiB).
  // On SKIP64, bit g marks `obj = blk + (g << 3)`.
  // On SKIP32, bit g marks `mem = blk + (g << 3)`.
  uint64_t mark_bits[128];
  // Offset 1216..2239: exact allocation-start bitmap (`mem = blk + (g << 3)`)
  // used by native 64-bit conservative stack scanning to reject non-pointers
  // and interior pointers with zero false dereferences.
  uint64_t alloc_bits[128];
  // Offset 2240..2303: pad to SK_GC_DATA_START (2304 B = line 18).
  uint64_t tail_pad[8];
} sk_gc_block_t;

_Static_assert(offsetof(sk_gc_block_t, old_line_bits) == 64,
               "sk_gc_block_t header must be 64 bytes");
_Static_assert(sizeof(sk_gc_block_t) == SK_GC_DATA_START,
               "sk_gc_block_t metadata must equal SK_GC_DATA_START");

typedef struct sk_gc_large {
  uint8_t kind;
  uint8_t gen;
  uint8_t marked;
  uint8_t in_remset;
  uint32_t pad32;
  size_t payload_size;
  void* obj_ptr;  // recorded on mark for SK_GC_VERIFY_WB
  struct sk_gc_large* prev;
  struct sk_gc_large* next;
  struct sk_gc_large* young_next;
#ifdef SKIP64
  uint64_t align_pad[2];
#else
  uint32_t align_pad[1];
#endif
} sk_gc_large_t;

_Static_assert(sizeof(sk_gc_large_t) % 16 == 0,
               "sk_gc_large_t must be 16-byte aligned");

typedef struct {
  // Active block handles for [SCAN, NOSCAN] (cursors live in exported TLS
  // globals `sk_gc_{scan,noscan}_{ptr,end}`).
  sk_gc_block_t* cur_blk[2];
  uintptr_t last_young_large_mem;
  // Partially-live blocks with >= SK_GC_RECYCLE_MIN_LINES free lines.
  sk_gc_block_t* recyclable[2];
  // Thread-local cache of empty 64 KiB blocks (avoids syscall thrashing).
  sk_gc_block_t* empty_blocks;
  size_t empty_block_count;
  size_t empty_block_limit;
  // All active 64 KiB blocks and large objects.
  sk_gc_block_t* all_blocks;
  sk_gc_block_t* young_blocks;
  sk_gc_large_t* large_list;
  sk_gc_large_t* young_large;
  // Open-addressed hash set of live 64 KiB block base addresses.
  uintptr_t* block_set;
  size_t block_set_cap;
  size_t block_set_len;
  // Open-addressed hash table of live large allocations: key = mem base.
  sk_gc_large_t** large_set;
  size_t large_set_cap;
  size_t large_set_len;
#ifdef SKIP64
  uintptr_t large_min_addr;
  uintptr_t large_max_addr;
#endif
  // Deduplicated remembered set of OLD objects mutated to hold YOUNG pointers.
  uintptr_t* remset_set;
  size_t remset_set_cap;
  void** remset_list;
  size_t remset_list_len;
  size_t remset_list_cap;
  // Accounting & thresholds.
  size_t young_bytes;
  size_t min_nursery_budget;
  size_t max_nursery_budget;
  size_t nursery_budget;
  int fixed_nursery;
  size_t old_bytes_since_major;
  size_t old_live_bytes;
  size_t major_min_threshold;
  size_t major_threshold;
  uint32_t major_ratio_num;  // next_major = live * num / 2 (3=1.5x, 4=2x, 8=4x)
  uint32_t gc_threads;       // worker threads for parallel major GC (1..4)
  uintptr_t stack_high;      // top of current thread's native C stack (SKIP64)
  uint64_t minor_collections;
  uint64_t major_collections;
  uint64_t freed_blocks;
  uint64_t freed_large;
  int stress_mode;
  int verify_wb;
  int initialized;
} sk_gc_heap_t;

static __thread sk_gc_heap_t g_gc_heap = {0};

static inline int sk_bit_test(const uint64_t* bits, size_t idx) {
  return (bits[idx >> 6] & ((uint64_t)1 << (idx & 63))) != 0;
}

static inline void sk_bit_set(uint64_t* bits, size_t idx) {
  bits[idx >> 6] |= ((uint64_t)1 << (idx & 63));
}

static void* sk_gc_sys_alloc(size_t bytes) {
#ifdef SKIP64
  void* p = malloc(bytes);
  if (p == NULL) {
    fprintf(stderr, "Error: out of memory in GC metadata\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  return p;
#else
  return sk_malloc(bytes);
#endif
}

static void sk_gc_sys_free(void* p, size_t bytes) {
#ifdef SKIP64
  (void)bytes;
  free(p);
#else
  sk_free_size(p, bytes);
#endif
}

static sk_gc_block_t* sk_gc_alloc_block_os(void) {
#ifdef SKIP64
  void* raw = NULL;
  if (posix_memalign(&raw, SK_GC_BLOCK_SIZE, SK_GC_BLOCK_SIZE) != 0 ||
      raw == NULL) {
    fprintf(stderr, "Error: out of memory allocating 64 KiB GC block\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  return (sk_gc_block_t*)raw;
#else
  return (sk_gc_block_t*)sk_malloc(SK_GC_BLOCK_SIZE);
#endif
}

static void sk_gc_free_block_os(sk_gc_block_t* blk) {
#ifdef SKIP64
  (void)madvise(blk, SK_GC_BLOCK_SIZE, MADV_DONTNEED);
  free(blk);
#else
  sk_free_size(blk, SK_GC_BLOCK_SIZE);
#endif
}

static void sk_gc_init_heap(void) {
  if (g_gc_heap.initialized) return;
  g_gc_heap.initialized = 1;
  g_gc_heap.min_nursery_budget = 2 * 1024 * 1024;    // 2 MiB floor
  g_gc_heap.max_nursery_budget = 32 * 1024 * 1024;   // 32 MiB cap
  g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
  g_gc_heap.fixed_nursery = 0;
  g_gc_heap.major_min_threshold = 16 * 1024 * 1024;  // 16 MiB major floor
  g_gc_heap.major_ratio_num = 4;                     // 2.0x live
  g_gc_heap.empty_block_limit = 64;                  // cache up to 4 MiB
  g_gc_heap.gc_threads = 1;
  g_gc_heap.stress_mode = 0;
  g_gc_heap.verify_wb = 0;
#ifdef SKIP64
  g_gc_heap.stack_high = 0;
#ifdef __linux__
  {
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
      void* saddr = NULL;
      size_t ssize = 0;
      if (pthread_attr_getstack(&attr, &saddr, &ssize) == 0 && saddr != NULL) {
        g_gc_heap.stack_high = (uintptr_t)saddr + ssize;
      }
      pthread_attr_destroy(&attr);
    }
  }
#elif defined(__APPLE__)
  g_gc_heap.stack_high = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
#endif
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  if (ncpu > 1) {
    g_gc_heap.gc_threads = (uint32_t)(ncpu > 4 ? 4 : ncpu);
  }
  const char* profile = getenv("SK_GC_PROFILE");
  if (profile != NULL) {
    if (strcmp(profile, "memory") == 0) {
      g_gc_heap.min_nursery_budget = 1 * 1024 * 1024;
      g_gc_heap.max_nursery_budget = 4 * 1024 * 1024;
      g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
      g_gc_heap.major_min_threshold = 8 * 1024 * 1024;
      g_gc_heap.major_ratio_num = 3;  // 1.5x live
      g_gc_heap.empty_block_limit = 16;
    } else if (strcmp(profile, "speed") == 0) {
      g_gc_heap.min_nursery_budget = 16 * 1024 * 1024;
      g_gc_heap.max_nursery_budget = 64 * 1024 * 1024;
      g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
      g_gc_heap.major_min_threshold = 64 * 1024 * 1024;
      g_gc_heap.major_ratio_num = 8;  // 4.0x live
      g_gc_heap.empty_block_limit = 256;
    }
  }
  const char* threads_env = getenv("SK_GC_THREADS");
  if (threads_env != NULL && threads_env[0] != '\0') {
    long t = atol(threads_env);
    if (t >= 1 && t <= 16) g_gc_heap.gc_threads = (uint32_t)t;
  }
  const char* stress = getenv("SK_GC_STRESS");
  if (stress != NULL && stress[0] != '\0' && stress[0] != '0') {
    g_gc_heap.stress_mode = 1;
    g_gc_heap.min_nursery_budget = 64 * 1024;
    g_gc_heap.max_nursery_budget = 64 * 1024;
    g_gc_heap.nursery_budget = 64 * 1024;
    g_gc_heap.fixed_nursery = 1;
    g_gc_heap.major_min_threshold = 256 * 1024;
    g_gc_heap.empty_block_limit = 4;
    g_gc_heap.gc_threads = 1;
  }
  const char* verify = getenv("SK_GC_VERIFY_WB");
  if (verify != NULL && verify[0] != '\0' && verify[0] != '0') {
    g_gc_heap.verify_wb = 1;
  }
  const char* nursery_kb = getenv("SK_GC_NURSERY_KB");
  if (nursery_kb != NULL && nursery_kb[0] != '\0') {
    long kb = atol(nursery_kb);
    if (kb > 0) {
      g_gc_heap.min_nursery_budget = (size_t)kb * 1024;
      g_gc_heap.nursery_budget = (size_t)kb * 1024;
      g_gc_heap.fixed_nursery = 1;
    }
  }
  const char* thresh_kb = getenv("SK_GC_THRESHOLD_KB");
  if (thresh_kb != NULL && thresh_kb[0] != '\0') {
    long kb = atol(thresh_kb);
    if (kb > 0) {
      size_t bytes = (size_t)kb * 1024;
      g_gc_heap.major_min_threshold = bytes;
      if (bytes < g_gc_heap.nursery_budget) {
        g_gc_heap.min_nursery_budget = bytes;
        g_gc_heap.nursery_budget = bytes;
        g_gc_heap.fixed_nursery = 1;
      }
    }
  }
#endif
  g_gc_heap.major_threshold = g_gc_heap.major_min_threshold;
}

static void sk_gc_flush_cursors(void);
static int sk_gc_owns_ptr(const void* ptr);

void SKIP_gc_enable(void) {
  sk_gc_init_heap();
  sk_gc_enabled = 1;
  sk_obstack_set_gc_hook(SKIP_gc_alloc_scan);
  sk_intern_set_gc_owns_hook(sk_gc_owns_ptr);
}

void SKIP_gc_set_threshold(size_t bytes) {
  sk_gc_init_heap();
  if (bytes < 4096) bytes = 4096;
  g_gc_heap.major_min_threshold = bytes;
  g_gc_heap.major_threshold = bytes;
  if (bytes < g_gc_heap.nursery_budget) {
    g_gc_heap.nursery_budget = bytes;
  }
}

uint64_t SKIP_gc_collections(void) {
  return g_gc_heap.minor_collections + g_gc_heap.major_collections;
}

uint64_t SKIP_gc_minor_collections(void) {
  return g_gc_heap.minor_collections;
}

uint64_t SKIP_gc_major_collections(void) {
  return g_gc_heap.major_collections;
}

size_t SKIP_gc_live_bytes(void) {
  return g_gc_heap.old_live_bytes;
}

/*****************************************************************************/
/* Block, large-object, and remembered-set lookup tables. */
/*****************************************************************************/

static inline size_t sk_gc_ptr_hash(uintptr_t p) {
  p ^= p >> 16;
  p *= (uintptr_t)0x45d9f3bU;
  p ^= p >> 16;
  return (size_t)p;
}

static void sk_gc_block_set_rebuild(size_t new_cap) {
  uintptr_t* nt = (uintptr_t*)sk_gc_sys_alloc(new_cap * sizeof(uintptr_t));
  memset(nt, 0, new_cap * sizeof(uintptr_t));
  size_t mask = new_cap - 1;
  size_t count = 0;
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    uintptr_t key = (uintptr_t)blk;
    size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
    while (nt[idx] != 0) idx = (idx + 1) & mask;
    nt[idx] = key;
    count++;
  }
  if (g_gc_heap.block_set != NULL) {
    sk_gc_sys_free(g_gc_heap.block_set,
                   g_gc_heap.block_set_cap * sizeof(uintptr_t));
  }
  g_gc_heap.block_set = nt;
  g_gc_heap.block_set_cap = new_cap;
  g_gc_heap.block_set_len = count;
}

static void sk_gc_block_set_insert(sk_gc_block_t* blk) {
  if (g_gc_heap.block_set == NULL ||
      (g_gc_heap.block_set_len + 1) * 10 >= g_gc_heap.block_set_cap * 7) {
    size_t nc = g_gc_heap.block_set_cap == 0 ? 256 : g_gc_heap.block_set_cap * 2;
    sk_gc_block_set_rebuild(nc);
    return;
  }
  size_t mask = g_gc_heap.block_set_cap - 1;
  uintptr_t key = (uintptr_t)blk;
  size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
  while (g_gc_heap.block_set[idx] != 0) idx = (idx + 1) & mask;
  g_gc_heap.block_set[idx] = key;
  g_gc_heap.block_set_len++;
}

static void sk_gc_block_set_remove(sk_gc_block_t* blk) {
  if (g_gc_heap.block_set == NULL) return;
  size_t mask = g_gc_heap.block_set_cap - 1;
  uintptr_t key = (uintptr_t)blk;
  size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
  while (g_gc_heap.block_set[idx] != 0) {
    if (g_gc_heap.block_set[idx] == key) {
      // Backward-shift deletion preserves open-addressing probe chains in O(1).
      size_t hole = idx;
      size_t cur = (hole + 1) & mask;
      while (g_gc_heap.block_set[cur] != 0) {
        size_t natural = sk_gc_ptr_hash(g_gc_heap.block_set[cur] >> 16) & mask;
        if (((cur - natural) & mask) >= ((cur - hole) & mask)) {
          g_gc_heap.block_set[hole] = g_gc_heap.block_set[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      g_gc_heap.block_set[hole] = 0;
      g_gc_heap.block_set_len--;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static inline sk_gc_block_t* sk_gc_find_block(const void* ptr) {
  if (g_gc_heap.block_set == NULL) return NULL;
  uintptr_t base = (uintptr_t)ptr & ~SK_GC_BLOCK_MASK;
  size_t mask = g_gc_heap.block_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(base >> 16) & mask;
  while (g_gc_heap.block_set[idx] != 0) {
    if (g_gc_heap.block_set[idx] == base) {
      return (sk_gc_block_t*)base;
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static void sk_gc_large_set_rebuild(size_t new_cap) {
  sk_gc_large_t** nt =
      (sk_gc_large_t**)sk_gc_sys_alloc(new_cap * sizeof(sk_gc_large_t*));
  memset(nt, 0, new_cap * sizeof(sk_gc_large_t*));
  size_t mask = new_cap - 1;
  size_t count = 0;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    uintptr_t mem = (uintptr_t)(lg + 1);
    size_t idx = sk_gc_ptr_hash(mem >> 4) & mask;
    while (nt[idx] != NULL) idx = (idx + 1) & mask;
    nt[idx] = lg;
    count++;
  }
  if (g_gc_heap.large_set != NULL) {
    sk_gc_sys_free(g_gc_heap.large_set,
                   g_gc_heap.large_set_cap * sizeof(sk_gc_large_t*));
  }
  g_gc_heap.large_set = nt;
  g_gc_heap.large_set_cap = new_cap;
  g_gc_heap.large_set_len = count;
}

static void sk_gc_large_set_insert(sk_gc_large_t* lg) {
  if (g_gc_heap.large_set == NULL ||
      (g_gc_heap.large_set_len + 1) * 10 >= g_gc_heap.large_set_cap * 7) {
    size_t nc = g_gc_heap.large_set_cap == 0 ? 64 : g_gc_heap.large_set_cap * 2;
    sk_gc_large_set_rebuild(nc);
    return;
  }
  size_t mask = g_gc_heap.large_set_cap - 1;
  uintptr_t mem = (uintptr_t)(lg + 1);
  size_t idx = sk_gc_ptr_hash(mem >> 4) & mask;
  while (g_gc_heap.large_set[idx] != NULL) idx = (idx + 1) & mask;
  g_gc_heap.large_set[idx] = lg;
  g_gc_heap.large_set_len++;
}

static void sk_gc_large_set_remove(sk_gc_large_t* lg) {
  if (g_gc_heap.large_set == NULL) return;
  size_t mask = g_gc_heap.large_set_cap - 1;
  uintptr_t key = (uintptr_t)(lg + 1);
  size_t idx = sk_gc_ptr_hash(key >> 4) & mask;
  while (g_gc_heap.large_set[idx] != NULL) {
    if (g_gc_heap.large_set[idx] == lg) {
      size_t hole = idx;
      size_t cur = (hole + 1) & mask;
      while (g_gc_heap.large_set[cur] != NULL) {
        uintptr_t ckey = (uintptr_t)(g_gc_heap.large_set[cur] + 1);
        size_t natural = sk_gc_ptr_hash(ckey >> 4) & mask;
        if (((cur - natural) & mask) >= ((cur - hole) & mask)) {
          g_gc_heap.large_set[hole] = g_gc_heap.large_set[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      g_gc_heap.large_set[hole] = NULL;
      g_gc_heap.large_set_len--;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static sk_gc_large_t* sk_gc_find_large(void* mem) {
  if (g_gc_heap.large_set == NULL) return NULL;
  uintptr_t key = (uintptr_t)mem;
  size_t mask = g_gc_heap.large_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 4) & mask;
  while (g_gc_heap.large_set[idx] != NULL) {
    sk_gc_large_t* lg = g_gc_heap.large_set[idx];
    if ((uintptr_t)(lg + 1) == key) return lg;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static sk_gc_large_t* sk_gc_find_large_obj(const void* obj) {
  if (g_gc_heap.large_set == NULL || g_gc_heap.large_set_len == 0) return NULL;
  uintptr_t p = (uintptr_t)obj;
  if (p < sizeof(sk_array_t)) return NULL;
  sk_gc_large_t* lg =
      sk_gc_find_large((void*)(p - offsetof(sk_class_inst_t, data)));
  if (lg != NULL) return lg;
  lg = sk_gc_find_large((void*)(p - offsetof(sk_array_t, data)));
  if (lg != NULL) return lg;
  if (sk_string_header_size != offsetof(sk_class_inst_t, data) &&
      sk_string_header_size != offsetof(sk_array_t, data)) {
    lg = sk_gc_find_large((void*)(p - sk_string_header_size));
    if (lg != NULL) return lg;
  }
  return NULL;
}

#ifdef SKIP64
static int sk_gc_remset_contains(const void* owner) {
  if (g_gc_heap.remset_set == NULL || g_gc_heap.remset_list_len == 0) return 0;
  uintptr_t key = (uintptr_t)owner;
  size_t mask = g_gc_heap.remset_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
  while (g_gc_heap.remset_set[idx] != 0) {
    if (g_gc_heap.remset_set[idx] == key) return 1;
    idx = (idx + 1) & mask;
  }
  return 0;
}
#endif

static void sk_gc_remset_rebuild(size_t new_cap) {
  uintptr_t* nt = (uintptr_t*)sk_gc_sys_alloc(new_cap * sizeof(uintptr_t));
  memset(nt, 0, new_cap * sizeof(uintptr_t));
  size_t mask = new_cap - 1;
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    uintptr_t key = (uintptr_t)g_gc_heap.remset_list[i];
    size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
    while (nt[idx] != 0) idx = (idx + 1) & mask;
    nt[idx] = key;
  }
  if (g_gc_heap.remset_set != NULL) {
    sk_gc_sys_free(g_gc_heap.remset_set,
                   g_gc_heap.remset_set_cap * sizeof(uintptr_t));
  }
  g_gc_heap.remset_set = nt;
  g_gc_heap.remset_set_cap = new_cap;
}

static void sk_gc_remset_insert(void* owner) {
  if (g_gc_heap.remset_set == NULL ||
      (g_gc_heap.remset_list_len + 1) * 10 >= g_gc_heap.remset_set_cap * 7) {
    size_t nc =
        g_gc_heap.remset_set_cap == 0 ? 256 : g_gc_heap.remset_set_cap * 2;
    sk_gc_remset_rebuild(nc);
  }
  uintptr_t key = (uintptr_t)owner;
  size_t mask = g_gc_heap.remset_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
  while (g_gc_heap.remset_set[idx] != 0) {
    if (g_gc_heap.remset_set[idx] == key) return;
    idx = (idx + 1) & mask;
  }
  g_gc_heap.remset_set[idx] = key;
  if (g_gc_heap.remset_list_len == g_gc_heap.remset_list_cap) {
    size_t ncap =
        g_gc_heap.remset_list_cap == 0 ? 128 : g_gc_heap.remset_list_cap * 2;
    void** nl = (void**)sk_gc_sys_alloc(ncap * sizeof(void*));
    if (g_gc_heap.remset_list != NULL) {
      memcpy(nl, g_gc_heap.remset_list,
             g_gc_heap.remset_list_len * sizeof(void*));
      sk_gc_sys_free(g_gc_heap.remset_list,
                     g_gc_heap.remset_list_cap * sizeof(void*));
    }
    g_gc_heap.remset_list = nl;
    g_gc_heap.remset_list_cap = ncap;
  }
  g_gc_heap.remset_list[g_gc_heap.remset_list_len++] = owner;
}

static void sk_gc_remset_clear(void) {
  if (g_gc_heap.remset_list_len == 0) return;
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    sk_gc_large_t* lg = sk_gc_find_large_obj(g_gc_heap.remset_list[i]);
    if (lg != NULL) lg->in_remset = 0;
  }
  if (g_gc_heap.remset_set != NULL) {
    memset(g_gc_heap.remset_set, 0,
           g_gc_heap.remset_set_cap * sizeof(uintptr_t));
  }
  g_gc_heap.remset_list_len = 0;
}

/*****************************************************************************/
/* Space-aware generational write barrier. */
/*****************************************************************************/

static int sk_gc_owns_ptr(const void* ptr) {
  if (!sk_gc_enabled || ptr == NULL) return 0;
  if (sk_gc_find_block(ptr) != NULL) return 1;
  if (sk_gc_find_large_obj(ptr) != NULL) return 1;
  return 0;
}

static int sk_gc_is_young_ptr(const void* ptr) {
  if (ptr == NULL) return 0;
  sk_gc_block_t* blk = sk_gc_find_block(ptr);
  if (blk != NULL) {
    uintptr_t off = (uintptr_t)ptr - (uintptr_t)blk;
    if (off < SK_GC_DATA_START) return 0;
    size_t line = off >> SK_GC_LINE_SHIFT;
    return !sk_bit_test(blk->old_line_bits, line);
  }
  sk_gc_large_t* lg = sk_gc_find_large_obj(ptr);
  if (lg != NULL) {
    return lg->gen == SK_GC_GEN_YOUNG;
  }
  return 0;
}

void SKIP_gc_write_barrier_slow(void* owner, void* val) {
  if (__builtin_expect(!sk_gc_is_active() || owner == NULL || val == NULL, 0)) {
    return;
  }
  uintptr_t oi = (uintptr_t)owner;
  // Fast filter #1: pure-young active SCAN block (already checked inline,
  // re-checked here for direct C callers).
  if ((oi & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk &&
      sk_gc_young_scan_blk != 0) {
    return;
  }
  // Fast filter #2: most recently allocated YOUNG large object (e.g.
  // Array::mfillBy filling a freshly allocated large array).
  uintptr_t lmem = g_gc_heap.last_young_large_mem;
  if (lmem != 0 && oi >= lmem && (oi - lmem) <= sizeof(sk_array_t)) {
    return;
  }
  sk_gc_block_t* oblk = sk_gc_find_block(owner);
  if (oblk != NULL) {
    uintptr_t off = oi - (uintptr_t)oblk;
    if (off < SK_GC_DATA_START) return;
    size_t line = off >> SK_GC_LINE_SHIFT;
    if (!sk_bit_test(oblk->old_line_bits, line)) return;  // owner is YOUNG
    if (sk_gc_is_young_ptr(val)) {
      sk_gc_remset_insert(owner);
    }
    return;
  }
  sk_gc_large_t* olg = sk_gc_find_large_obj(owner);
  if (olg != NULL && olg->gen == SK_GC_GEN_OLD && !olg->in_remset) {
    if (sk_gc_is_young_ptr(val)) {
      olg->in_remset = 1;
      sk_gc_remset_insert(owner);
    }
  }
}

void SKIP_gc_write_barrier(void* owner, void* val) {
  if (__builtin_expect(val == NULL, 0)) return;
  if (((uintptr_t)owner & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk &&
      sk_gc_young_scan_blk != 0) {
    return;
  }
  SKIP_gc_write_barrier_slow(owner, val);
}

/*****************************************************************************/
/* Recyclable block lists & free-line hole scanning. */
/*****************************************************************************/

static void sk_gc_recyclable_push(uint8_t kind, sk_gc_block_t* blk) {
  if (blk->in_recyclable) return;
  sk_gc_block_t* head = g_gc_heap.recyclable[kind];
  blk->prev = NULL;
  blk->next = head;
  if (head != NULL) head->prev = blk;
  g_gc_heap.recyclable[kind] = blk;
  blk->in_recyclable = 1;
}

static sk_gc_block_t* sk_gc_recyclable_pop(uint8_t kind) {
  sk_gc_block_t* blk = g_gc_heap.recyclable[kind];
  if (blk == NULL) return NULL;
  g_gc_heap.recyclable[kind] = blk->next;
  if (blk->next != NULL) blk->next->prev = NULL;
  blk->prev = NULL;
  blk->next = NULL;
  blk->in_recyclable = 0;
  return blk;
}

static size_t sk_gc_count_lines(const uint64_t bits[SK_GC_LINE_WORDS]) {
  size_t sum = 0;
  for (size_t i = 0; i < SK_GC_LINE_WORDS; i++) {
    sum += (size_t)__builtin_popcountll(bits[i]);
  }
  return sum;
}

// Find the next contiguous run of `old_line_bits == 0` lines starting at or
// after `blk->next_scan_line` that fits at least `min_bytes`.
static int sk_gc_find_next_hole(sk_gc_block_t* blk, size_t min_bytes,
                                char** out_ptr, char** out_end) {
  size_t need_lines = (min_bytes + SK_GC_LINE_SIZE - 1) >> SK_GC_LINE_SHIFT;
  size_t line = blk->next_scan_line;
  if (line < SK_GC_FIRST_DATA_LINE) line = SK_GC_FIRST_DATA_LINE;
  while (line < SK_GC_LINES_PER_BLOCK) {
    // Skip occupied OLD lines.
    while (line < SK_GC_LINES_PER_BLOCK && sk_bit_test(blk->old_line_bits, line)) {
      line++;
    }
    if (line >= SK_GC_LINES_PER_BLOCK) break;
    size_t start = line;
    while (line < SK_GC_LINES_PER_BLOCK && !sk_bit_test(blk->old_line_bits, line)) {
      line++;
    }
    if (line - start >= need_lines) {
      blk->next_scan_line = (uint32_t)line;
      *out_ptr = (char*)blk + (start << SK_GC_LINE_SHIFT);
      *out_end = (char*)blk + (line << SK_GC_LINE_SHIFT);
      return 1;
    }
  }
  blk->next_scan_line = SK_GC_LINES_PER_BLOCK;
  return 0;
}

/*****************************************************************************/
/* Object traversal & marking helpers. */
/*****************************************************************************/

static char* sk_gc_obj_mem_and_size(char* obj, int* out_is_string,
                                    SKIP_gc_type_t** out_ty,
                                    size_t* out_total_bytes) {
  if (SKIP_is_string(obj)) {
    *out_is_string = 1;
    *out_ty = NULL;
    size_t sz = get_sk_string(obj)->size;
    *out_total_bytes = sk_string_header_size + sz + 1;
    return obj - sk_string_header_size;
  }
  *out_is_string = 0;
  SKIP_gc_type_t* ty = get_gc_type(obj);
  *out_ty = ty;
  size_t left = uninterned_metadata_byte_size(ty);
  size_t len = skip_object_len(ty, obj);
  size_t total = left + (size_t)ty->m_userByteSize * len;
  if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
  *out_total_bytes = total;
  return obj - left;
}

static void sk_gc_push_obj_children(sk_stack_t* st, char* obj,
                                    SKIP_gc_type_t* ty) {
  if (ty == NULL || (ty->m_refsHintMask & 1) == 0) return;
  size_t len = skip_object_len(ty, obj);
  size_t elem_sz = (size_t)ty->m_userByteSize;
  size_t words = elem_sz / sizeof(void*);
  const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
  for (size_t e = 0; e < len; e++) {
    char* elem = obj + e * elem_sz;
    for (size_t w = 0; w < words; w++) {
      if ((ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
        void* child = *(void**)(elem + w * sizeof(void*));
        if (child != NULL) {
          sk_stack_push(st, (void**)child, NULL);
        }
      }
    }
  }
}

static void sk_gc_mark_line_span(uint64_t bits[SK_GC_LINE_WORDS],
                                 uintptr_t base, uintptr_t start,
                                 size_t total_bytes) {
  size_t l0 = (start - base) >> SK_GC_LINE_SHIFT;
  size_t l1 = (start + total_bytes - 1 - base) >> SK_GC_LINE_SHIFT;
  for (size_t l = l0; l <= l1; l++) {
    sk_bit_set(bits, l);
  }
}

static void sk_gc_flush_cursors(void) {
  sk_gc_scan_ptr = NULL;
  sk_gc_scan_end = NULL;
  sk_gc_noscan_ptr = NULL;
  sk_gc_noscan_end = NULL;
  sk_gc_young_scan_blk = 0;
  g_gc_heap.cur_blk[0] = NULL;
  g_gc_heap.cur_blk[1] = NULL;
  g_gc_heap.last_young_large_mem = 0;
}

static void sk_gc_recycle_or_free_block(sk_gc_block_t* blk) {
  if (g_gc_heap.stress_mode) {
    memset((char*)blk + SK_GC_DATA_START, 0xDE,
           SK_GC_BLOCK_SIZE - SK_GC_DATA_START);
  }
  if (g_gc_heap.empty_block_count < g_gc_heap.empty_block_limit) {
    blk->next = g_gc_heap.empty_blocks;
    blk->prev = NULL;
    blk->all_next = NULL;
    g_gc_heap.empty_blocks = blk;
    g_gc_heap.empty_block_count++;
  } else {
    sk_gc_free_block_os(blk);
  }
  g_gc_heap.freed_blocks++;
}

/*****************************************************************************/
/* Debug write-barrier verifier (`SK_GC_VERIFY_WB=1`, native 64-bit). */
/*****************************************************************************/

#ifdef SKIP64
static void sk_gc_verify_obj_edges(char* owner, int in_remset) {
  if (SKIP_is_string(owner)) return;
  SKIP_gc_type_t* ty = get_gc_type(owner);
  if (ty == NULL || (ty->m_refsHintMask & 1) == 0) return;
  size_t len = skip_object_len(ty, owner);
  size_t elem_sz = (size_t)ty->m_userByteSize;
  size_t words = elem_sz / sizeof(void*);
  const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
  for (size_t e = 0; e < len; e++) {
    char* elem = owner + e * elem_sz;
    for (size_t w = 0; w < words; w++) {
      if ((ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
        void* child = *(void**)(elem + w * sizeof(void*));
        if (child != NULL && sk_gc_is_young_ptr(child) && !in_remset) {
          fprintf(stderr,
                  "FATAL [SK_GC_VERIFY_WB]: missed write barrier! "
                  "OLD owner=%p (kind=%u userSize=%zu elem=%zu word=%zu) "
                  "-> YOUNG child=%p\n",
                  (void*)owner, (unsigned)ty->m_kind, elem_sz, e, w, child);
          abort();
        }
      }
    }
  }
}

static void sk_gc_verify_write_barriers(void) {
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    if (blk->kind != SK_GC_KIND_SCAN) continue;
    for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK; l++) {
      if (!sk_bit_test(blk->old_line_bits, l)) continue;
      // Line l (128 B) corresponds to 16 granules: word w = l >> 2, shift = (l & 3) * 16.
      uint64_t word = blk->mark_bits[l >> 2];
      uint32_t slice = (uint32_t)((word >> ((l & 3) * 16)) & 0xFFFFU);
      while (slice != 0) {
        unsigned bit = (unsigned)__builtin_ctz(slice);
        slice &= slice - 1;
        size_t g = (l << 4) + bit;
        char* obj = (char*)blk + (g << 3);
        sk_gc_verify_obj_edges(obj, sk_gc_remset_contains(obj));
      }
    }
  }
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    if (lg->gen != SK_GC_GEN_OLD || lg->kind != SK_GC_KIND_SCAN) continue;
    if (lg->obj_ptr == NULL) continue;
    sk_gc_verify_obj_edges((char*)lg->obj_ptr,
                           lg->in_remset || sk_gc_remset_contains(lg->obj_ptr));
  }
}
#endif

/*****************************************************************************/
/* Generational Minor GC & Full Major GC. */
/*****************************************************************************/

static inline void sk_gc_mark_block_young(sk_gc_block_t* blk) {
  if (!blk->has_young) {
    blk->has_young = 1;
    blk->young_next = g_gc_heap.young_blocks;
    g_gc_heap.young_blocks = blk;
  }
}

static inline void sk_gc_unlink_all_block(sk_gc_block_t* blk) {
  if (blk->all_prev != NULL) {
    blk->all_prev->all_next = blk->all_next;
  } else {
    g_gc_heap.all_blocks = blk->all_next;
  }
  if (blk->all_next != NULL) {
    blk->all_next->all_prev = blk->all_prev;
  }
  blk->all_prev = NULL;
  blk->all_next = NULL;
}

static inline void sk_gc_prune_alloc_bits(sk_gc_block_t* blk) {
#ifdef SKIP64
  // On SKIP64, `mark_bits` marks `obj` (`mem + 8` for class/string, `mem + 16`
  // for array), while `alloc_bits` marks `mem`. Because `SK_GC_MIN_ALLOC == 24`
  // (3 granules), `(mark_bits >> 1) | (mark_bits >> 2)` maps each live object's
  // mark bit back to its exact `mem` granule with zero overlap between objects,
  // clearing every dead object even inside live lines.
  for (size_t w = 0; w < 128; w++) {
    uint64_t m = blk->mark_bits[w];
    uint64_t next_m = (w + 1 < 128) ? blk->mark_bits[w + 1] : 0;
    uint64_t m_shr1 = (m >> 1) | (next_m << 63);
    uint64_t m_shr2 = (m >> 2) | (next_m << 62);
    blk->alloc_bits[w] &= (m_shr1 | m_shr2);
  }
#else
  (void)blk;
#endif
}

#ifdef SKIP64
static char* sk_gc_resolve_mem_to_obj(char* mem, size_t max_bytes,
                                      size_t* out_total) {
  if (max_bytes < SK_GC_MIN_ALLOC) return NULL;
  uint64_t w0;
  memcpy(&w0, mem, sizeof(w0));
  if (w0 == 0) {
    // Either a 0-length array (`unused_padding == 0`, `length == 0`) or
    // uninitialized memory; verify vtable at `mem + 8`.
    void* vt;
    memcpy(&vt, mem + 8, sizeof(vt));
    if (vt == NULL || ((uintptr_t)vt & 7) != 0 || (uintptr_t)vt < 0x10000 ||
        sk_gc_find_block(vt) != NULL) {
      return NULL;
    }
    char* obj = mem + offsetof(sk_array_t, data);
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (!ty_is_array(ty)) return NULL;
    size_t len = skip_array_len(obj);
    size_t total =
        offsetof(sk_array_t, data) + (size_t)ty->m_userByteSize * len;
    if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
    if (total > max_bytes) return NULL;
    *out_total = total;
    return obj;
  }
  // 1. String: low 32 bits = hash with bit 1 set.
  if ((w0 & 2) != 0) {
    char* obj = mem + sk_string_header_size;
    size_t sz = get_sk_string(obj)->size;
    size_t total = sk_string_header_size + sz + 1;
    if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
    if (total > max_bytes) return NULL;
    *out_total = total;
    return obj;
  }
  // 2. Class instance: non-null 8-aligned vtable pointer at `mem` with
  //    low 32 bits non-zero (arrays always have `unused_padding == 0`).
  if ((w0 & 7) == 0 && (uint32_t)w0 != 0) {
    char* obj = mem + offsetof(sk_class_inst_t, data);
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (!ty_is_array(ty)) {
      size_t total =
          offsetof(sk_class_inst_t, data) + (size_t)ty->m_userByteSize;
      if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
      if (total > max_bytes) return NULL;
      *out_total = total;
      return obj;
    }
  }
  // 3. Non-empty Array: `unused_padding == 0`, `length` in high 32 bits,
  //    8-aligned vtable pointer at `mem + 8`.
  if ((uint32_t)w0 == 0) {
    void* vt;
    memcpy(&vt, mem + 8, sizeof(vt));
    if (vt != NULL && ((uintptr_t)vt & 7) == 0 && (uintptr_t)vt >= 0x10000 &&
        sk_gc_find_block(vt) == NULL) {
      char* obj = mem + offsetof(sk_array_t, data);
      SKIP_gc_type_t* ty = get_gc_type(obj);
      if (ty_is_array(ty)) {
        size_t len = skip_array_len(obj);
        size_t total =
            offsetof(sk_array_t, data) + (size_t)ty->m_userByteSize * len;
        if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
        if (total > max_bytes) return NULL;
        *out_total = total;
        return obj;
      }
    }
  }
  return NULL;
}

static void sk_gc_try_push_stack_word(sk_stack_t* stack, uintptr_t w) {
  if (w < SK_GC_BLOCK_SIZE) return;
  sk_gc_block_t* blk = sk_gc_find_block((const void*)w);
  if (blk != NULL) {
    uintptr_t base = (uintptr_t)blk;
    uintptr_t off = w - base;
    if (off < SK_GC_DATA_START) return;
    // Find the nearest live allocation start `g <= (off >> 3)` in `alloc_bits`
    // (handles exact object pointers, raw `mem` pointers, and interior array/
    // field/string pointers from LLVM LSR or C runtime code).
    size_t gmax = off >> 3;
    size_t wi = gmax >> 6;
    unsigned bi = (unsigned)(gmax & 63);
    uint64_t mask = (bi == 63) ? ~0ULL : (((uint64_t)1 << (bi + 1)) - 1);
    uint64_t word = blk->alloc_bits[wi] & mask;
    while (word == 0 && wi > 0) {
      wi--;
      word = blk->alloc_bits[wi];
    }
    if (word == 0) return;
    size_t g = (wi << 6) + (size_t)(63 - __builtin_clzll(word));
    uintptr_t mem_addr = base + (g << 3);
    if (mem_addr < base + SK_GC_DATA_START) return;
    size_t max_bytes = (base + SK_GC_BLOCK_SIZE) - mem_addr;
    size_t total_bytes = 0;
    char* obj = sk_gc_resolve_mem_to_obj((char*)mem_addr, max_bytes,
                                         &total_bytes);
    if (obj != NULL && w < mem_addr + total_bytes) {
      sk_stack_push(stack, (void**)obj, NULL);
    }
    return;
  }
  if (g_gc_heap.large_set_len > 0 && w >= g_gc_heap.large_min_addr &&
      w < g_gc_heap.large_max_addr) {
    sk_gc_large_t* lg = sk_gc_find_large_obj((const void*)w);
    if (lg != NULL) {
      sk_stack_push(stack, (void**)w, NULL);
      return;
    }
    // Interior or raw `mem` pointer into a large object.
    for (sk_gc_large_t* cur = g_gc_heap.large_list; cur != NULL;
         cur = cur->next) {
      uintptr_t start = (uintptr_t)(cur + 1);
      if (w >= start && w < start + cur->payload_size) {
        size_t total_bytes = 0;
        char* obj = sk_gc_resolve_mem_to_obj((char*)start, cur->payload_size,
                                             &total_bytes);
        if (obj != NULL) {
          sk_stack_push(stack, (void**)obj, NULL);
        }
        return;
      }
    }
  }
}

__attribute__((noinline)) static void sk_gc_push_native_stack_roots(
    sk_stack_t* stack) {
  jmp_buf regs;
  memset(&regs, 0, sizeof(regs));
  (void)setjmp(regs);
  volatile uintptr_t lo_val = (uintptr_t)&regs;
  uintptr_t lo = lo_val;
  uintptr_t hi = g_gc_heap.stack_high;
  if (hi <= lo) return;
  lo = (lo + 7) & ~(uintptr_t)7;
  hi = hi & ~(uintptr_t)7;
  for (uintptr_t p = lo; p < hi; p += sizeof(uintptr_t)) {
    uintptr_t w;
    memcpy(&w, (const void*)p, sizeof(w));
    sk_gc_try_push_stack_word(stack, w);
  }
}
#endif

static void sk_gc_push_roots(sk_stack_t* stack) {
  if (sk_gc_stack_top != NULL) {
    for (sk_gc_frame_t* f = sk_gc_stack_top; f != NULL; f = f->prev) {
      for (uint32_t i = 0; i < f->count; i++) {
        if (f->roots[i] != NULL) {
          sk_stack_push(stack, (void**)f->roots[i], NULL);
        }
      }
    }
  }
#ifdef SKIP64
  else if (g_gc_heap.stack_high != 0) {
    sk_gc_push_native_stack_roots(stack);
  }
#endif
  if (sk_gc_exn_root != NULL) {
    sk_stack_push(stack, (void**)sk_gc_exn_root, NULL);
  }
}

static void sk_gc_collect_major_internal(void);

static void sk_gc_collect_minor_internal(void) {
  sk_gc_flush_cursors();

#ifdef SKIP64
  if (g_gc_heap.verify_wb) {
    sk_gc_verify_write_barriers();
  }
#endif

  // 1. Clear young_line_bits and non-OLD mark_bits ONLY on blocks in
  //    `young_blocks` (O(young), never scanning OLD blocks!), and clear
  //    `marked` ONLY on `young_large`.
  for (sk_gc_block_t* blk = g_gc_heap.young_blocks; blk != NULL;
       blk = blk->young_next) {
    memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
    for (size_t w = 0; w < 128; w++) {
      uint64_t keep = 0;
      size_t lbase = w << 2;
      if (sk_bit_test(blk->old_line_bits, lbase + 0)) {
        keep |= 0x000000000000FFFFULL;
      }
      if (sk_bit_test(blk->old_line_bits, lbase + 1)) {
        keep |= 0x00000000FFFF0000ULL;
      }
      if (sk_bit_test(blk->old_line_bits, lbase + 2)) {
        keep |= 0x0000FFFF00000000ULL;
      }
      if (sk_bit_test(blk->old_line_bits, lbase + 3)) {
        keep |= 0xFFFF000000000000ULL;
      }
      blk->mark_bits[w] &= keep;
    }
  }
  for (sk_gc_large_t* lg = g_gc_heap.young_large; lg != NULL;
       lg = lg->young_next) {
    lg->marked = 0;
  }

  // 2. Mark ONLY YOUNG objects reachable from shadow stack, exn root, and
  //    remembered set. Stop immediately whenever a pointer hits OLD space.
  sk_stack_t stack;
  sk_stack_init(&stack, STACK_INIT_CAPACITY);
  sk_gc_push_roots(&stack);
  // Push children of every OLD object in the remembered set.
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    char* owner = (char*)g_gc_heap.remset_list[i];
    if (owner == NULL || SKIP_is_string(owner)) continue;
    SKIP_gc_type_t* ty = get_gc_type(owner);
    sk_gc_push_obj_children(&stack, owner, ty);
  }

  while (stack.head > 0) {
    char* obj = (char*)sk_stack_pop(&stack).value;
    if (obj == NULL) continue;

    sk_gc_block_t* blk = sk_gc_find_block(obj);
    if (blk != NULL) {
      uintptr_t base = (uintptr_t)blk;
      uintptr_t off = (uintptr_t)obj - base;
      if (off < SK_GC_DATA_START + sizeof(void*)) continue;
      size_t obj_line = off >> SK_GC_LINE_SHIFT;
      // Already in OLD generation: stop traversal immediately!
      if (sk_bit_test(blk->old_line_bits, obj_line)) continue;

      int is_str = 0;
      SKIP_gc_type_t* ty = NULL;
      size_t total_bytes = 0;
      char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
      if ((uintptr_t)mem < base + SK_GC_DATA_START ||
          (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
        continue;
      }
#ifdef SKIP64
      size_t g = ((uintptr_t)obj - base) >> 3;
#else
      size_t g = ((uintptr_t)mem - base) >> 3;
#endif
      if (sk_bit_test(blk->mark_bits, g)) continue;
      sk_bit_set(blk->mark_bits, g);
      sk_gc_mark_line_span(blk->young_line_bits, base, (uintptr_t)mem,
                           total_bytes);
      blk->live_count++;
      if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
        sk_gc_push_obj_children(&stack, obj, ty);
      }
      continue;
    }

    if (g_gc_heap.large_set_len > 0) {
      sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
      if (lg != NULL && lg->gen == SK_GC_GEN_YOUNG && !lg->marked) {
        lg->marked = 1;
        lg->obj_ptr = obj;
        if (lg->kind == SK_GC_KIND_SCAN) {
          int is_str = 0;
          SKIP_gc_type_t* ty = NULL;
          size_t total_bytes = 0;
          (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
          if (!is_str) {
            sk_gc_push_obj_children(&stack, obj, ty);
          }
        }
      }
    }
  }
  sk_stack_free(&stack);

  // 3. Sweep ONLY `young_blocks` in O(young_blocks): O(1) unlink + O(1)
  //    backward-shift removal from `block_set` (ZERO full table rebuilds!).
  size_t promoted_bytes = 0;
  sk_gc_block_t* yblk = g_gc_heap.young_blocks;
  g_gc_heap.young_blocks = NULL;
  while (yblk != NULL) {
    sk_gc_block_t* blk = yblk;
    yblk = blk->young_next;
    blk->young_next = NULL;
    blk->has_young = 0;
    size_t newly_promoted = sk_gc_count_lines(blk->young_line_bits);
    promoted_bytes += newly_promoted * SK_GC_LINE_SIZE;
    for (size_t i = 0; i < SK_GC_LINE_WORDS; i++) {
      blk->old_line_bits[i] |= blk->young_line_bits[i];
    }
    blk->old_line_bits[0] |= SK_GC_HEADER_LINES_MASK;
    size_t occupied = sk_gc_count_lines(blk->old_line_bits);
    if (occupied <= SK_GC_FIRST_DATA_LINE) {
      // Zero live objects in this block: recycle immediately in O(1)!
      sk_gc_unlink_all_block(blk);
      sk_gc_block_set_remove(blk);
      if (blk->in_recyclable) {
        if (blk->prev != NULL) {
          blk->prev->next = blk->next;
        } else {
          g_gc_heap.recyclable[blk->kind] = blk->next;
        }
        if (blk->next != NULL) blk->next->prev = blk->prev;
        blk->prev = NULL;
        blk->next = NULL;
        blk->in_recyclable = 0;
      }
      sk_gc_recycle_or_free_block(blk);
    } else {
      if (g_gc_heap.stress_mode) {
        for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK; l++) {
          if (!sk_bit_test(blk->old_line_bits, l)) {
            memset((char*)blk + (l << SK_GC_LINE_SHIFT), 0xDE, SK_GC_LINE_SIZE);
          }
        }
      }
      sk_gc_prune_alloc_bits(blk);
      size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
      blk->next_scan_line = SK_GC_FIRST_DATA_LINE;
      if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
        sk_gc_recyclable_push(blk->kind, blk);
      }
    }
  }

  // 4. Sweep ONLY `young_large` in O(young_large) with O(1) hash removal.
  sk_gc_large_t* ylg = g_gc_heap.young_large;
  g_gc_heap.young_large = NULL;
  while (ylg != NULL) {
    sk_gc_large_t* lg = ylg;
    ylg = lg->young_next;
    lg->young_next = NULL;
    if (!lg->marked) {
      if (lg->prev != NULL) {
        lg->prev->next = lg->next;
      } else {
        g_gc_heap.large_list = lg->next;
      }
      if (lg->next != NULL) lg->next->prev = lg->prev;
      sk_gc_large_set_remove(lg);
      if (g_gc_heap.stress_mode) {
        memset(lg + 1, 0xDE, lg->payload_size);
      }
      sk_gc_sys_free(lg, sizeof(sk_gc_large_t) + lg->payload_size);
      g_gc_heap.freed_large++;
    } else {
      lg->gen = SK_GC_GEN_OLD;
      promoted_bytes += lg->payload_size;
    }
  }

  // All surviving YOUNG objects are now OLD -> zero OLD->YOUNG edges remain.
  sk_gc_remset_clear();
  g_gc_heap.young_bytes = 0;
  g_gc_heap.old_bytes_since_major += promoted_bytes;
  g_gc_heap.old_live_bytes += promoted_bytes;
  g_gc_heap.minor_collections++;

  if (!g_gc_heap.fixed_nursery) {
    size_t adaptive = g_gc_heap.old_live_bytes / 16;
    if (adaptive < g_gc_heap.min_nursery_budget) {
      adaptive = g_gc_heap.min_nursery_budget;
    }
    if (adaptive > g_gc_heap.max_nursery_budget) {
      adaptive = g_gc_heap.max_nursery_budget;
    }
    g_gc_heap.nursery_budget = adaptive;
  }

  // Escalate to Major GC when OLD generation grew enough (or periodically in
  // stress mode so dead OLD lines/blocks are poisoned and verified too).
  if (g_gc_heap.old_bytes_since_major >= g_gc_heap.major_threshold ||
      (g_gc_heap.stress_mode && (g_gc_heap.minor_collections & 3) == 0)) {
    sk_gc_collect_major_internal();
  }
}

#ifdef SKIP64
static inline sk_gc_block_t* sk_gc_find_block_in(const sk_gc_heap_t* h,
                                                 const void* ptr) {
  if (h->block_set == NULL) return NULL;
  uintptr_t base = (uintptr_t)ptr & ~SK_GC_BLOCK_MASK;
  size_t mask = h->block_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(base >> 16) & mask;
  while (h->block_set[idx] != 0) {
    if (h->block_set[idx] == base) return (sk_gc_block_t*)base;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static sk_gc_large_t* sk_gc_find_large_in(const sk_gc_heap_t* h, void* mem) {
  if (h->large_set == NULL) return NULL;
  uintptr_t key = (uintptr_t)mem;
  size_t mask = h->large_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 4) & mask;
  while (h->large_set[idx] != NULL) {
    sk_gc_large_t* lg = h->large_set[idx];
    if ((uintptr_t)(lg + 1) == key) return lg;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static sk_gc_large_t* sk_gc_find_large_obj_in(const sk_gc_heap_t* h,
                                              const void* obj) {
  if (h->large_set == NULL || h->large_set_len == 0) return NULL;
  uintptr_t p = (uintptr_t)obj;
  if (p < sizeof(sk_array_t)) return NULL;
  sk_gc_large_t* lg =
      sk_gc_find_large_in(h, (void*)(p - offsetof(sk_class_inst_t, data)));
  if (lg != NULL) return lg;
  lg = sk_gc_find_large_in(h, (void*)(p - offsetof(sk_array_t, data)));
  if (lg != NULL) return lg;
  if (sk_string_header_size != offsetof(sk_class_inst_t, data) &&
      sk_string_header_size != offsetof(sk_array_t, data)) {
    lg = sk_gc_find_large_in(h, (void*)(p - sk_string_header_size));
    if (lg != NULL) return lg;
  }
  return NULL;
}

typedef struct {
  const sk_gc_heap_t* heap;
  void** roots;
  size_t start;
  size_t end;
} sk_gc_par_mark_job_t;

static void* sk_gc_par_mark_worker(void* arg) {
  sk_gc_par_mark_job_t* job = (sk_gc_par_mark_job_t*)arg;
  const sk_gc_heap_t* h = job->heap;
  sk_stack_t stack;
  sk_stack_init(&stack, STACK_INIT_CAPACITY);
  for (size_t i = job->start; i < job->end; i++) {
    if (job->roots[i] != NULL) {
      sk_stack_push(&stack, (void**)job->roots[i], NULL);
    }
  }
  while (stack.head > 0) {
    char* obj = (char*)sk_stack_pop(&stack).value;
    if (obj == NULL) continue;
    sk_gc_block_t* blk = sk_gc_find_block_in(h, obj);
    if (blk != NULL) {
      uintptr_t base = (uintptr_t)blk;
      uintptr_t off = (uintptr_t)obj - base;
      if (off < SK_GC_DATA_START + sizeof(void*)) continue;
      int is_str = 0;
      SKIP_gc_type_t* ty = NULL;
      size_t total_bytes = 0;
      char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
      if ((uintptr_t)mem < base + SK_GC_DATA_START ||
          (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
        continue;
      }
      size_t g = ((uintptr_t)obj - base) >> 3;
      uint64_t gbit = (uint64_t)1 << (g & 63);
      if (__atomic_load_n(&blk->mark_bits[g >> 6], __ATOMIC_RELAXED) & gbit) {
        continue;
      }
      if (__atomic_fetch_or(&blk->mark_bits[g >> 6], gbit, __ATOMIC_RELAXED) &
          gbit) {
        continue;
      }
      size_t l0 = ((uintptr_t)mem - base) >> SK_GC_LINE_SHIFT;
      size_t l1 = ((uintptr_t)mem + total_bytes - 1 - base) >> SK_GC_LINE_SHIFT;
      for (size_t l = l0; l <= l1; l++) {
        uint64_t lbit = (uint64_t)1 << (l & 63);
        if ((__atomic_load_n(&blk->old_line_bits[l >> 6], __ATOMIC_RELAXED) &
             lbit) == 0) {
          __atomic_fetch_or(&blk->old_line_bits[l >> 6], lbit,
                            __ATOMIC_RELAXED);
        }
      }
      if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
        sk_gc_push_obj_children(&stack, obj, ty);
      }
      continue;
    }
    if (h->large_set_len > 0) {
      sk_gc_large_t* lg = sk_gc_find_large_obj_in(h, obj);
      if (lg != NULL &&
          __atomic_exchange_n(&lg->marked, 1, __ATOMIC_RELAXED) == 0) {
        lg->obj_ptr = obj;
        if (lg->kind == SK_GC_KIND_SCAN) {
          int is_str = 0;
          SKIP_gc_type_t* ty = NULL;
          size_t total_bytes = 0;
          (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
          if (!is_str) {
            sk_gc_push_obj_children(&stack, obj, ty);
          }
        }
      }
    }
  }
  sk_stack_free(&stack);
  return NULL;
}

typedef struct {
  sk_gc_block_t** blocks;
  size_t start;
  size_t end;
  int stress_mode;
} sk_gc_par_sweep_job_t;

static void* sk_gc_par_sweep_worker(void* arg) {
  sk_gc_par_sweep_job_t* job = (sk_gc_par_sweep_job_t*)arg;
  for (size_t i = job->start; i < job->end; i++) {
    sk_gc_block_t* blk = job->blocks[i];
    size_t occupied = sk_gc_count_lines(blk->old_line_bits);
    blk->live_count = (uint32_t)occupied;
    if (occupied > SK_GC_FIRST_DATA_LINE) {
      sk_gc_prune_alloc_bits(blk);
      if (job->stress_mode) {
        for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK; l++) {
          if (!sk_bit_test(blk->old_line_bits, l)) {
            memset((char*)blk + (l << SK_GC_LINE_SHIFT), 0xDE, SK_GC_LINE_SIZE);
          }
        }
      }
    }
  }
  return NULL;
}
#endif

static void sk_gc_collect_major_internal(void) {
  sk_gc_flush_cursors();
  g_gc_heap.young_blocks = NULL;
  g_gc_heap.young_large = NULL;

  // 1. Clear all mark_bits and line_bits across the entire heap.
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    blk->live_count = 0;
    blk->has_young = 0;
    blk->young_next = NULL;
    blk->in_recyclable = 0;
    blk->prev = NULL;
    blk->next = NULL;
    blk->next_scan_line = SK_GC_FIRST_DATA_LINE;
    memset(blk->old_line_bits, 0, sizeof(blk->old_line_bits));
    blk->old_line_bits[0] = SK_GC_HEADER_LINES_MASK;
    memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
    memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
  }
  g_gc_heap.recyclable[0] = NULL;
  g_gc_heap.recyclable[1] = NULL;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    lg->marked = 0;
    lg->young_next = NULL;
  }

  // 2. Full mark from shadow stack + in-flight exception root.
  //    On SKIP64 with large heaps (>= 512 blocks = 32 MiB) and gc_threads > 1,
  //    expand a 256-pop BFS frontier serially then run parallel lock-free
  //    atomic marking across Pthreads.
  sk_stack_t stack;
  sk_stack_init(&stack, STACK_INIT_CAPACITY);
  sk_gc_push_roots(&stack);

#ifdef SKIP64
  int use_parallel =
      g_gc_heap.gc_threads > 1 && g_gc_heap.block_set_len >= 512;
  size_t serial_budget = use_parallel ? 256 : (size_t)-1;
#else
  size_t serial_budget = (size_t)-1;
#endif

  size_t popped = 0;
  while (stack.head > 0 && popped < serial_budget) {
    popped++;
    char* obj = (char*)sk_stack_pop(&stack).value;
    if (obj == NULL) continue;

    sk_gc_block_t* blk = sk_gc_find_block(obj);
    if (blk != NULL) {
      uintptr_t base = (uintptr_t)blk;
      uintptr_t off = (uintptr_t)obj - base;
      if (off < SK_GC_DATA_START + sizeof(void*)) continue;
      int is_str = 0;
      SKIP_gc_type_t* ty = NULL;
      size_t total_bytes = 0;
      char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
      if ((uintptr_t)mem < base + SK_GC_DATA_START ||
          (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
        continue;
      }
#ifdef SKIP64
      size_t g = ((uintptr_t)obj - base) >> 3;
#else
      size_t g = ((uintptr_t)mem - base) >> 3;
#endif
      if (sk_bit_test(blk->mark_bits, g)) continue;
      sk_bit_set(blk->mark_bits, g);
      sk_gc_mark_line_span(blk->old_line_bits, base, (uintptr_t)mem,
                           total_bytes);
      blk->live_count++;
      if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
        sk_gc_push_obj_children(&stack, obj, ty);
      }
      continue;
    }

    if (g_gc_heap.large_set_len > 0) {
      sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
      if (lg != NULL && !lg->marked) {
        lg->marked = 1;
        lg->obj_ptr = obj;
        if (lg->kind == SK_GC_KIND_SCAN) {
          int is_str = 0;
          SKIP_gc_type_t* ty = NULL;
          size_t total_bytes = 0;
          (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
          if (!is_str) {
            sk_gc_push_obj_children(&stack, obj, ty);
          }
        }
      }
    }
  }

#ifdef SKIP64
  if (stack.head > 0 && use_parallel) {
    size_t frontier_n = stack.head;
    void** frontier = (void**)sk_gc_sys_alloc(frontier_n * sizeof(void*));
    for (size_t i = 0; i < frontier_n; i++) {
      frontier[i] = (void*)sk_stack_pop(&stack).value;
    }
    uint32_t nt = g_gc_heap.gc_threads;
    if (nt > frontier_n) nt = (uint32_t)frontier_n;
    if (nt > 16) nt = 16;
    pthread_t tids[16];
    sk_gc_par_mark_job_t jobs[16];
    for (uint32_t t = 0; t < nt; t++) {
      jobs[t].heap = &g_gc_heap;
      jobs[t].roots = frontier;
      jobs[t].start = (frontier_n * t) / nt;
      jobs[t].end = (frontier_n * (t + 1)) / nt;
      if (t > 0) {
        pthread_create(&tids[t], NULL, sk_gc_par_mark_worker, &jobs[t]);
      }
    }
    sk_gc_par_mark_worker(&jobs[0]);
    for (uint32_t t = 1; t < nt; t++) {
      pthread_join(tids[t], NULL);
    }
    sk_gc_sys_free(frontier, frontier_n * sizeof(void*));
  }
#endif
  sk_stack_free(&stack);

  // 3. Sweep all blocks (parallel line-counting/poisoning on SKIP64 for large
  //    heaps, then fast O(N) list maintenance).
  size_t live_bytes = 0;
#ifdef SKIP64
  if (use_parallel && g_gc_heap.block_set_len >= 512) {
    size_t nblk = g_gc_heap.block_set_len;
    sk_gc_block_t** arr =
        (sk_gc_block_t**)sk_gc_sys_alloc(nblk * sizeof(sk_gc_block_t*));
    size_t k = 0;
    for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL && k < nblk;
         blk = blk->all_next) {
      arr[k++] = blk;
    }
    uint32_t nt = g_gc_heap.gc_threads;
    if (nt > 16) nt = 16;
    pthread_t tids[16];
    sk_gc_par_sweep_job_t sjobs[16];
    for (uint32_t t = 0; t < nt; t++) {
      sjobs[t].blocks = arr;
      sjobs[t].start = (k * t) / nt;
      sjobs[t].end = (k * (t + 1)) / nt;
      sjobs[t].stress_mode = g_gc_heap.stress_mode;
      if (t > 0) {
        pthread_create(&tids[t], NULL, sk_gc_par_sweep_worker, &sjobs[t]);
      }
    }
    sk_gc_par_sweep_worker(&sjobs[0]);
    for (uint32_t t = 1; t < nt; t++) {
      pthread_join(tids[t], NULL);
    }
    for (size_t i = 0; i < k; i++) {
      sk_gc_block_t* blk = arr[i];
      size_t occupied = blk->live_count;
      if (occupied <= SK_GC_FIRST_DATA_LINE) {
        sk_gc_unlink_all_block(blk);
        sk_gc_block_set_remove(blk);
        sk_gc_recycle_or_free_block(blk);
      } else {
        live_bytes += (occupied - SK_GC_FIRST_DATA_LINE) * SK_GC_LINE_SIZE;
        size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
        if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
          sk_gc_recyclable_push(blk->kind, blk);
        }
      }
    }
    sk_gc_sys_free(arr, nblk * sizeof(sk_gc_block_t*));
  } else
#endif
  {
    for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;) {
      sk_gc_block_t* next_all = blk->all_next;
      size_t occupied = sk_gc_count_lines(blk->old_line_bits);
      if (occupied <= SK_GC_FIRST_DATA_LINE) {
        sk_gc_unlink_all_block(blk);
        sk_gc_block_set_remove(blk);
        sk_gc_recycle_or_free_block(blk);
      } else {
        live_bytes += (occupied - SK_GC_FIRST_DATA_LINE) * SK_GC_LINE_SIZE;
        sk_gc_prune_alloc_bits(blk);
        if (g_gc_heap.stress_mode) {
          for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK;
               l++) {
            if (!sk_bit_test(blk->old_line_bits, l)) {
              memset((char*)blk + (l << SK_GC_LINE_SHIFT), 0xDE,
                     SK_GC_LINE_SIZE);
            }
          }
        }
        size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
        if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
          sk_gc_recyclable_push(blk->kind, blk);
        }
      }
      blk = next_all;
    }
  }
  // Shrink block_set if heap shrank dramatically.
  if (g_gc_heap.block_set_cap > 256 &&
      g_gc_heap.block_set_len * 8 < g_gc_heap.block_set_cap) {
    size_t target = 256;
    while (target * 7 < (g_gc_heap.block_set_len + 1) * 10) target *= 2;
    sk_gc_block_set_rebuild(target);
  }

  // 4. Sweep all large objects and promote survivors to OLD.
  int large_changed = 0;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL;) {
    sk_gc_large_t* next_lg = lg->next;
    if (!lg->marked) {
      if (lg->prev != NULL) {
        lg->prev->next = next_lg;
      } else {
        g_gc_heap.large_list = next_lg;
      }
      if (next_lg != NULL) next_lg->prev = lg->prev;
      if (g_gc_heap.stress_mode) {
        memset(lg + 1, 0xDE, lg->payload_size);
      }
      sk_gc_sys_free(lg, sizeof(sk_gc_large_t) + lg->payload_size);
      g_gc_heap.freed_large++;
      large_changed = 1;
    } else {
      lg->gen = SK_GC_GEN_OLD;
      live_bytes += lg->payload_size;
    }
    lg = next_lg;
  }
  if (large_changed) {
    size_t target = 64;
    while (target * 7 < (g_gc_heap.large_set_len + 1) * 10) target *= 2;
    sk_gc_large_set_rebuild(target);
  }

  // Trim empty block cache on major GC so RSS returns promptly after peaks.
  while (g_gc_heap.empty_block_count > 4 && g_gc_heap.empty_blocks != NULL) {
    sk_gc_block_t* eb = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = eb->next;
    g_gc_heap.empty_block_count--;
    sk_gc_free_block_os(eb);
  }

  sk_gc_remset_clear();
  g_gc_heap.young_bytes = 0;
  g_gc_heap.old_bytes_since_major = 0;
  g_gc_heap.old_live_bytes = live_bytes;
  size_t next_thresh = (live_bytes * g_gc_heap.major_ratio_num) / 2;
  if (next_thresh < g_gc_heap.major_min_threshold) {
    next_thresh = g_gc_heap.major_min_threshold;
  }
  g_gc_heap.major_threshold = next_thresh;
  g_gc_heap.major_collections++;
}

void SKIP_gc_collect_minor(void) {
  if (sk_gc_in_collect || !g_gc_heap.initialized) return;
  sk_gc_in_collect = 1;
  sk_gc_collect_minor_internal();
  sk_gc_in_collect = 0;
}

void SKIP_gc_collect(void) {
  if (sk_gc_in_collect || !g_gc_heap.initialized) return;
  sk_gc_in_collect = 1;
  sk_gc_collect_major_internal();
  sk_gc_in_collect = 0;
}

/*****************************************************************************/
/* Thread-local generational bump-pointer allocation (`SCAN` vs `NOSCAN`). */
/*****************************************************************************/

static sk_gc_block_t* sk_gc_obtain_fresh_block(uint8_t kind) {
  sk_gc_block_t* blk;
  if (g_gc_heap.empty_blocks != NULL) {
    blk = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = blk->next;
    g_gc_heap.empty_block_count--;
  } else {
    blk = sk_gc_alloc_block_os();
  }
  blk->kind = kind;
  blk->has_young = 0;
  blk->in_recyclable = 0;
  blk->pad8 = 0;
  blk->live_count = 0;
  blk->next_scan_line = SK_GC_LINES_PER_BLOCK;
  blk->pad32 = 0;
  blk->prev = NULL;
  blk->next = NULL;
  blk->all_prev = NULL;
  blk->all_next = g_gc_heap.all_blocks;
  if (g_gc_heap.all_blocks != NULL) g_gc_heap.all_blocks->all_prev = blk;
  g_gc_heap.all_blocks = blk;
  blk->young_next = NULL;
  memset(blk->old_line_bits, 0, sizeof(blk->old_line_bits));
  blk->old_line_bits[0] = SK_GC_HEADER_LINES_MASK;
  memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
  memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
  memset(blk->alloc_bits, 0, sizeof(blk->alloc_bits));
  sk_gc_mark_block_young(blk);
  sk_gc_block_set_insert(blk);
  return blk;
}

static inline void sk_gc_set_cursor(uint8_t kind, char* ptr, char* end) {
  if (kind == SK_GC_KIND_SCAN) {
    sk_gc_scan_ptr = ptr;
    sk_gc_scan_end = end;
  } else {
    sk_gc_noscan_ptr = ptr;
    sk_gc_noscan_end = end;
  }
}

static inline void sk_gc_record_alloc(sk_gc_block_t* blk, void* ptr) {
#ifdef SKIP64
  size_t g = ((uintptr_t)ptr - (uintptr_t)blk) >> 3;
  sk_bit_set(blk->alloc_bits, g);
  // Zero first 16 bytes so uninitialized memory can never mimic a header.
  ((uint64_t*)ptr)[0] = 0;
  ((uint64_t*)ptr)[1] = 0;
#else
  (void)blk;
  (void)ptr;
#endif
}

static void* sk_gc_alloc_slow(size_t alloc_sz, uint8_t kind) {
  if (!sk_gc_is_active()) {
    return SKIP_Obstack_alloc(alloc_sz);
  }

  // Trigger minor GC when nursery budget is exhausted.
  if (g_gc_heap.young_bytes >= g_gc_heap.nursery_budget) {
    sk_gc_in_collect = 1;
    sk_gc_collect_minor_internal();
    sk_gc_in_collect = 0;
  }

  if (alloc_sz <= SK_GC_SMALL_MAX) {
    char* hole_ptr = NULL;
    char* hole_end = NULL;

    // 1. Try finding another free line-hole in the current active block.
    sk_gc_block_t* cur = g_gc_heap.cur_blk[kind];
    if (cur != NULL &&
        sk_gc_find_next_hole(cur, alloc_sz, &hole_ptr, &hole_end)) {
      sk_gc_mark_block_young(cur);
      g_gc_heap.young_bytes += (size_t)(hole_end - hole_ptr);
      sk_gc_set_cursor(kind, hole_ptr + alloc_sz, hole_end);
      sk_gc_record_alloc(cur, hole_ptr);
      return hole_ptr;
    }

    // 2. Try recycling a partially-live block of the same kind.
    while (g_gc_heap.recyclable[kind] != NULL) {
      sk_gc_block_t* rblk = sk_gc_recyclable_pop(kind);
      if (sk_gc_find_next_hole(rblk, alloc_sz, &hole_ptr, &hole_end)) {
        sk_gc_mark_block_young(rblk);
        g_gc_heap.young_bytes += (size_t)(hole_end - hole_ptr);
        g_gc_heap.cur_blk[kind] = rblk;
        if (kind == SK_GC_KIND_SCAN) sk_gc_young_scan_blk = 0;
        sk_gc_set_cursor(kind, hole_ptr + alloc_sz, hole_end);
        sk_gc_record_alloc(rblk, hole_ptr);
        return hole_ptr;
      }
    }

    // 3. Allocate a fresh (or cached empty) 64 KiB block.
    sk_gc_block_t* blk = sk_gc_obtain_fresh_block(kind);
    hole_ptr = (char*)blk + SK_GC_DATA_START;
    hole_end = (char*)blk + SK_GC_BLOCK_SIZE;
    g_gc_heap.young_bytes += (size_t)(hole_end - hole_ptr);
    g_gc_heap.cur_blk[kind] = blk;
    if (kind == SK_GC_KIND_SCAN) sk_gc_young_scan_blk = (uintptr_t)blk;
    sk_gc_set_cursor(kind, hole_ptr + alloc_sz, hole_end);
    sk_gc_record_alloc(blk, hole_ptr);
    return hole_ptr;
  }

  // Large object (> 8 KiB): allocated directly, starts in YOUNG generation.
  g_gc_heap.young_bytes += alloc_sz;
  sk_gc_large_t* lg =
      (sk_gc_large_t*)sk_gc_sys_alloc(sizeof(sk_gc_large_t) + alloc_sz);
  lg->kind = kind;
  lg->gen = SK_GC_GEN_YOUNG;
  lg->marked = 0;
  lg->in_remset = 0;
  lg->pad32 = 0;
  lg->payload_size = alloc_sz;
  lg->obj_ptr = NULL;
  lg->prev = NULL;
  lg->next = g_gc_heap.large_list;
  if (g_gc_heap.large_list != NULL) g_gc_heap.large_list->prev = lg;
  g_gc_heap.large_list = lg;
  lg->young_next = g_gc_heap.young_large;
  g_gc_heap.young_large = lg;
  sk_gc_large_set_insert(lg);
#ifdef SKIP64
  {
    uintptr_t lstart = (uintptr_t)(lg + 1);
    uintptr_t lend = lstart + alloc_sz;
    if (g_gc_heap.large_min_addr == 0 || lstart < g_gc_heap.large_min_addr) {
      g_gc_heap.large_min_addr = lstart;
    }
    if (lend > g_gc_heap.large_max_addr) {
      g_gc_heap.large_max_addr = lend;
    }
    ((uint64_t*)(lg + 1))[0] = 0;
    ((uint64_t*)(lg + 1))[1] = 0;
  }
#endif
  if (kind == SK_GC_KIND_SCAN) {
    g_gc_heap.last_young_large_mem = (uintptr_t)(lg + 1);
  }
  return (void*)(lg + 1);
}

char* SKIP_gc_alloc_scan_slow(size_t alloc_sz) {
  return (char*)sk_gc_alloc_slow(alloc_sz, SK_GC_KIND_SCAN);
}

char* SKIP_gc_alloc_noscan_slow(size_t alloc_sz) {
  return (char*)sk_gc_alloc_slow(alloc_sz, SK_GC_KIND_NOSCAN);
}

static inline void* sk_gc_alloc_kind(size_t size, uint8_t kind) {
  size_t alloc_sz = (size + 7) & ~(size_t)7;
  if (alloc_sz < SK_GC_MIN_ALLOC) alloc_sz = SK_GC_MIN_ALLOC;
  char* p = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_ptr : sk_gc_noscan_ptr;
  char* e = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_end : sk_gc_noscan_end;
  if (__builtin_expect(p != NULL && (size_t)(e - p) >= alloc_sz, 1)) {
    if (kind == SK_GC_KIND_SCAN) {
      sk_gc_scan_ptr = p + alloc_sz;
    } else {
      sk_gc_noscan_ptr = p + alloc_sz;
    }
    sk_gc_record_alloc(g_gc_heap.cur_blk[kind], p);
    return p;
  }
  return sk_gc_alloc_slow(alloc_sz, kind);
}

char* SKIP_gc_alloc_scan(size_t size) {
  return (char*)sk_gc_alloc_kind(size, SK_GC_KIND_SCAN);
}

char* SKIP_gc_alloc_noscan(size_t size) {
  return (char*)sk_gc_alloc_kind(size, SK_GC_KIND_NOSCAN);
}

void* SKIP_gc_calloc_scan(size_t size) {
  char* p = SKIP_gc_alloc_scan(size);
  memset(p, 0, size);
  return p;
}

void* SKIP_gc_calloc_noscan(size_t size) {
  char* p = SKIP_gc_alloc_noscan(size);
  memset(p, 0, size);
  return p;
}
