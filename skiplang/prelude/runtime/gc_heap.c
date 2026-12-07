// Thread-local non-moving mark-region garbage collector (Jalon 2).
//
// Design:
// - 100% thread-local (Skip guarantees no cross-thread sharing of mutable
//   objects; shared frozen data lives in the persistent heap).
// - Exact stack roots via a portable shadow stack (`sk_gc_frame_t`),
//   compatible with both native 64-bit and Wasm32 (no LLVM stackmaps needed).
// - Separate 64 KiB aligned blocks for pointer-bearing (`SCAN`) objects and
//   pointerless binary (`NOSCAN`) objects (strings, Bytes, scalar arrays).
//   `NOSCAN` objects are never scanned and never moved.
// - Non-moving mark-sweep in Jalon 2 to validate root maps and stress-test
//   with poisoning (`SK_GC_STRESS=1`) before adding nursery/Immix compaction
//   in Jalon 3.

#include "alloc_size_classes.h"
#include "runtime.h"

#ifdef SKIP64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#endif

#ifdef SKIP32
#define __thread
#endif

/*****************************************************************************/
/* Shadow stack of exact GC roots. */
/*****************************************************************************/

static __thread sk_gc_frame_t* sk_gc_stack_top = NULL;
static __thread void* sk_gc_exn_root = NULL;
extern void* SKIP_getExn(void);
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

static int sk_gc_is_active(void) {
  return sk_gc_enabled && !sk_obstack_in_region() && !sk_gc_in_collect;
}

/*****************************************************************************/
/* 64 KiB aligned slab blocks + large objects. */
/*****************************************************************************/

#define SK_GC_BLOCK_SIZE ((size_t)65536)
#define SK_GC_BLOCK_MASK (SK_GC_BLOCK_SIZE - 1)
#define SK_GC_MIN_CHUNK ((size_t)16)
#define SK_GC_SMALL_MAX ((size_t)16384)
#define SK_GC_SMALL_SLOTS 128
#define SK_GC_BITMAP_WORDS 64  // 4096 bits: covers >= 16 B slots in 64 KiB
#define SK_GC_HDR_SIZE ((size_t)64)
#define SK_GC_DATA_START \
  (SK_GC_HDR_SIZE + SK_GC_BITMAP_WORDS * sizeof(uint64_t))

#define SK_GC_KIND_SCAN 0
#define SK_GC_KIND_NOSCAN 1

typedef struct sk_gc_block {
  uint8_t kind;
  uint8_t in_partial;
  uint16_t slot;
  uint32_t chunk_sz;
  uint32_t live_count;
  uint32_t bump_off;
  void* free_list;
  struct sk_gc_block* prev;
  struct sk_gc_block* next;
  struct sk_gc_block* all_next;
#ifdef SKIP32
  uint32_t pad[8];
#else
  uint64_t pad[2];
#endif
  uint64_t mark_bits[SK_GC_BITMAP_WORDS];
} sk_gc_block_t;

_Static_assert(offsetof(sk_gc_block_t, mark_bits) == SK_GC_HDR_SIZE,
               "sk_gc_block_t header must be 64 bytes");

typedef struct sk_gc_large {
  uint8_t kind;
  uint8_t marked;
  uint16_t pad16;
  uint32_t pad32;
  size_t payload_size;
  struct sk_gc_large* prev;
  struct sk_gc_large* next;
#ifdef SKIP64
  uint64_t align_pad[4];
#else
  uint32_t align_pad[3];
#endif
} sk_gc_large_t;

_Static_assert(sizeof(sk_gc_large_t) % 16 == 0,
               "sk_gc_large_t must be 16-byte aligned");

typedef struct {
  sk_gc_block_t* partial[2][SK_GC_SMALL_SLOTS];
  sk_gc_block_t* all_blocks;
  sk_gc_large_t* large_list;
  // Open-addressed hash set of live 64 KiB slab block addresses.
  uintptr_t* block_set;
  size_t block_set_cap;
  size_t block_set_len;
  // Open-addressed hash table of live large allocations: key = mem base.
  sk_gc_large_t** large_set;
  size_t large_set_cap;
  size_t large_set_len;
  // Accounting & thresholds.
  size_t bytes_since_gc;
  size_t live_bytes;
  size_t min_threshold;
  size_t gc_threshold;
  uint64_t collections;
  uint64_t freed_blocks;
  uint64_t freed_large;
  int stress_mode;
  int initialized;
} sk_gc_heap_t;

static __thread sk_gc_heap_t g_gc_heap = {0};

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

static sk_gc_block_t* sk_gc_alloc_block(void) {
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

static void sk_gc_free_block(sk_gc_block_t* blk) {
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
  g_gc_heap.min_threshold = 16 * 1024 * 1024;
  g_gc_heap.stress_mode = 0;
#ifdef SKIP64
  const char* stress = getenv("SK_GC_STRESS");
  if (stress != NULL && stress[0] != '\0' && stress[0] != '0') {
    g_gc_heap.stress_mode = 1;
    g_gc_heap.min_threshold = 64 * 1024;
  }
  const char* thresh_kb = getenv("SK_GC_THRESHOLD_KB");
  if (thresh_kb != NULL && thresh_kb[0] != '\0') {
    long kb = atol(thresh_kb);
    if (kb > 0) {
      g_gc_heap.min_threshold = (size_t)kb * 1024;
    }
  }
#endif
  g_gc_heap.gc_threshold = g_gc_heap.min_threshold;
}

void SKIP_gc_enable(void) {
  sk_gc_init_heap();
  sk_gc_enabled = 1;
  sk_obstack_set_gc_hook(SKIP_gc_alloc_scan);
}

void SKIP_gc_set_threshold(size_t bytes) {
  sk_gc_init_heap();
  if (bytes < 4096) bytes = 4096;
  g_gc_heap.min_threshold = bytes;
  g_gc_heap.gc_threshold = bytes;
}

uint64_t SKIP_gc_collections(void) {
  return g_gc_heap.collections;
}

size_t SKIP_gc_live_bytes(void) {
  return g_gc_heap.live_bytes;
}

/*****************************************************************************/
/* Block & large-object lookup sets. */
/*****************************************************************************/

static size_t sk_gc_ptr_hash(uintptr_t p) {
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
    size_t nc =
        g_gc_heap.block_set_cap == 0 ? 256 : g_gc_heap.block_set_cap * 2;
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

static sk_gc_block_t* sk_gc_find_block(void* ptr) {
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

static sk_gc_large_t* sk_gc_find_large_obj(char* obj) {
  if (g_gc_heap.large_set == NULL) return NULL;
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

/*****************************************************************************/
/* Partial block lists. */
/*****************************************************************************/

static void sk_gc_partial_push(uint8_t kind, slot_t slot, sk_gc_block_t* blk) {
  sk_gc_block_t* head = g_gc_heap.partial[kind][slot];
  blk->prev = NULL;
  blk->next = head;
  if (head != NULL) head->prev = blk;
  g_gc_heap.partial[kind][slot] = blk;
  blk->in_partial = 1;
}

static void sk_gc_partial_unlink(uint8_t kind, slot_t slot,
                                 sk_gc_block_t* blk) {
  if (!blk->in_partial) return;
  if (blk->prev != NULL) {
    blk->prev->next = blk->next;
  } else {
    g_gc_heap.partial[kind][slot] = blk->next;
  }
  if (blk->next != NULL) {
    blk->next->prev = blk->prev;
  }
  blk->prev = NULL;
  blk->next = NULL;
  blk->in_partial = 0;
}

/*****************************************************************************/
/* Non-moving Mark-Sweep collector. */
/*****************************************************************************/

static char* sk_gc_obj_mem_start(char* obj, int* out_is_string,
                                 SKIP_gc_type_t** out_ty) {
  if (SKIP_is_string(obj)) {
    *out_is_string = 1;
    *out_ty = NULL;
    return obj - sk_string_header_size;
  }
  *out_is_string = 0;
  SKIP_gc_type_t* ty = get_gc_type(obj);
  *out_ty = ty;
  return obj - uninterned_metadata_byte_size(ty);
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

void SKIP_gc_collect(void) {
  if (sk_gc_in_collect || !g_gc_heap.initialized) return;
  sk_gc_in_collect = 1;

  // 1. Clear mark bits on all slab blocks and large objects.
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    blk->live_count = 0;
    memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
  }
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    lg->marked = 0;
  }

  // 2. Mark from shadow stack + in-flight exception root.
  sk_stack_t stack;
  sk_stack_init(&stack, STACK_INIT_CAPACITY);
  for (sk_gc_frame_t* f = sk_gc_stack_top; f != NULL; f = f->prev) {
    for (uint32_t i = 0; i < f->count; i++) {
      if (f->roots[i] != NULL) {
        sk_stack_push(&stack, (void**)f->roots[i], NULL);
      }
    }
  }
  if (sk_gc_exn_root != NULL) {
    sk_stack_push(&stack, (void**)sk_gc_exn_root, NULL);
  }
  void* active_exn = SKIP_getExn();
  if (active_exn != NULL && active_exn != sk_gc_exn_root) {
    sk_stack_push(&stack, (void**)active_exn, NULL);
  }

  while (stack.head > 0) {
    char* obj = (char*)sk_stack_pop(&stack).value;
    if (obj == NULL) continue;

    // Fast slab-block lookup (zero dereference before verifying address).
    sk_gc_block_t* blk = sk_gc_find_block(obj);
    if (blk != NULL) {
      uintptr_t data_base = (uintptr_t)blk + SK_GC_DATA_START;
      if ((uintptr_t)obj < data_base + sizeof(void*) ||
          (uintptr_t)obj >= (uintptr_t)blk + blk->bump_off) {
        continue;
      }
      int is_str = 0;
      SKIP_gc_type_t* ty = NULL;
      char* mem = sk_gc_obj_mem_start(obj, &is_str, &ty);
      if ((uintptr_t)mem < data_base ||
          (uintptr_t)mem >= (uintptr_t)blk + blk->bump_off) {
        continue;
      }
      size_t idx = ((uintptr_t)mem - data_base) / blk->chunk_sz;
      size_t word = idx >> 6;
      uint64_t bit = (uint64_t)1 << (idx & 63);
      if (blk->mark_bits[word] & bit) continue;
      blk->mark_bits[word] |= bit;
      blk->live_count++;
      if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
        sk_gc_push_obj_children(&stack, obj, ty);
      }
      continue;
    }

    // Large object lookup (probed purely by address, never dereferences
    // sentinel/non-GC pointers).
    if (g_gc_heap.large_set_len > 0) {
      sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
      if (lg != NULL) {
        if (lg->marked) continue;
        lg->marked = 1;
        if (lg->kind == SK_GC_KIND_SCAN) {
          int is_str = 0;
          SKIP_gc_type_t* ty = NULL;
          (void)sk_gc_obj_mem_start(obj, &is_str, &ty);
          if (!is_str) {
            sk_gc_push_obj_children(&stack, obj, ty);
          }
        }
      }
    }
  }
  sk_stack_free(&stack);

  // 3. Sweep slab blocks: free empty blocks back to OS, rebuild free lists.
  memset(g_gc_heap.partial, 0, sizeof(g_gc_heap.partial));
  size_t live_bytes = 0;
  int blocks_changed = 0;
  sk_gc_block_t** prev_all = &g_gc_heap.all_blocks;
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;) {
    sk_gc_block_t* next_all = blk->all_next;
    blk->in_partial = 0;
    blk->prev = NULL;
    blk->next = NULL;
    if (blk->live_count == 0) {
      *prev_all = next_all;
      if (g_gc_heap.stress_mode) {
        memset((char*)blk + SK_GC_DATA_START, 0xDE,
               SK_GC_BLOCK_SIZE - SK_GC_DATA_START);
      }
      sk_gc_free_block(blk);
      g_gc_heap.freed_blocks++;
      blocks_changed = 1;
    } else {
      prev_all = &blk->all_next;
      live_bytes += (size_t)blk->live_count * blk->chunk_sz;
      blk->free_list = NULL;
      size_t n_slots = (blk->bump_off - SK_GC_DATA_START) / blk->chunk_sz;
      char* data_base = (char*)blk + SK_GC_DATA_START;
      for (size_t i = 0; i < n_slots; i++) {
        if ((blk->mark_bits[i >> 6] & ((uint64_t)1 << (i & 63))) == 0) {
          void* slot_ptr = data_base + i * blk->chunk_sz;
          if (g_gc_heap.stress_mode) {
            memset(slot_ptr, 0xDE, blk->chunk_sz);
          }
          *(void**)slot_ptr = blk->free_list;
          blk->free_list = slot_ptr;
        }
      }
      if (blk->free_list != NULL ||
          blk->bump_off + blk->chunk_sz <= SK_GC_BLOCK_SIZE) {
        sk_gc_partial_push(blk->kind, blk->slot, blk);
      }
    }
    blk = next_all;
  }
  if (blocks_changed) {
    size_t target = 256;
    while (target * 7 < (g_gc_heap.block_set_len + 1) * 10) target *= 2;
    sk_gc_block_set_rebuild(target);
  }

  // 4. Sweep large objects.
  int large_changed = 0;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL;) {
    sk_gc_large_t* next_lg = lg->next;
    if (!lg->marked) {
      if (lg->prev != NULL) {
        lg->prev->next = next_lg;
      } else {
        g_gc_heap.large_list = next_lg;
      }
      if (next_lg != NULL) {
        next_lg->prev = lg->prev;
      }
      if (g_gc_heap.stress_mode) {
        memset(lg + 1, 0xDE, lg->payload_size);
      }
      sk_gc_sys_free(lg, sizeof(sk_gc_large_t) + lg->payload_size);
      g_gc_heap.freed_large++;
      large_changed = 1;
    } else {
      live_bytes += lg->payload_size;
    }
    lg = next_lg;
  }
  if (large_changed) {
    size_t target = 64;
    while (target * 7 < (g_gc_heap.large_set_len + 1) * 10) target *= 2;
    sk_gc_large_set_rebuild(target);
  }

  g_gc_heap.live_bytes = live_bytes;
  g_gc_heap.bytes_since_gc = 0;
  size_t next_thresh = live_bytes * 2;
  if (next_thresh < g_gc_heap.min_threshold) {
    next_thresh = g_gc_heap.min_threshold;
  }
  g_gc_heap.gc_threshold = next_thresh;
  g_gc_heap.collections++;
  sk_gc_in_collect = 0;
}

/*****************************************************************************/
/* Thread-local GC allocation (`SCAN` vs `NOSCAN`). */
/*****************************************************************************/

static void* sk_gc_alloc_kind(size_t size, uint8_t kind) {
  if (!sk_gc_is_active()) {
    return SKIP_Obstack_alloc(size);
  }
  if (size < SK_GC_MIN_CHUNK) size = SK_GC_MIN_CHUNK;
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);

  if (g_gc_heap.bytes_since_gc + chunk_sz >= g_gc_heap.gc_threshold) {
    SKIP_gc_collect();
  }
  g_gc_heap.bytes_since_gc += chunk_sz;

  if (chunk_sz <= SK_GC_SMALL_MAX) {
    sk_gc_block_t* blk = g_gc_heap.partial[kind][slot];
    if (blk != NULL) {
      void* ptr;
      if (blk->free_list != NULL) {
        ptr = blk->free_list;
        blk->free_list = *(void**)ptr;
      } else {
        ptr = (char*)blk + blk->bump_off;
        blk->bump_off += (uint32_t)chunk_sz;
      }
      if (blk->free_list == NULL &&
          blk->bump_off + chunk_sz > SK_GC_BLOCK_SIZE) {
        sk_gc_partial_unlink(kind, slot, blk);
      }
      return ptr;
    }

    blk = sk_gc_alloc_block();
    blk->kind = kind;
    blk->in_partial = 0;
    blk->slot = (uint16_t)slot;
    blk->chunk_sz = (uint32_t)chunk_sz;
    blk->live_count = 0;
    blk->bump_off = (uint32_t)(SK_GC_DATA_START + chunk_sz);
    blk->free_list = NULL;
    blk->prev = NULL;
    blk->next = NULL;
    blk->all_next = g_gc_heap.all_blocks;
    g_gc_heap.all_blocks = blk;
    sk_gc_block_set_insert(blk);
    if (blk->bump_off + chunk_sz <= SK_GC_BLOCK_SIZE) {
      sk_gc_partial_push(kind, slot, blk);
    }
    return (char*)blk + SK_GC_DATA_START;
  }

  sk_gc_large_t* lg =
      (sk_gc_large_t*)sk_gc_sys_alloc(sizeof(sk_gc_large_t) + chunk_sz);
  lg->kind = kind;
  lg->marked = 0;
  lg->pad16 = 0;
  lg->pad32 = 0;
  lg->payload_size = chunk_sz;
  lg->prev = NULL;
  lg->next = g_gc_heap.large_list;
  if (g_gc_heap.large_list != NULL) g_gc_heap.large_list->prev = lg;
  g_gc_heap.large_list = lg;
  sk_gc_large_set_insert(lg);
  return (void*)(lg + 1);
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
