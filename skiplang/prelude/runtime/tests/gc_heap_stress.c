// Stress test for the thread-local non-moving mark-region GC (gc_heap.c):
// - Separate 64 KiB SCAN and NOSCAN blocks
// - Exact shadow-stack rooting + exception-unwind frame restore
// - Cyclic `mutable` of `mutable` graphs surviving when rooted, reclaimed when
//   unrooted
// - Large objects (> 16 KiB) reclaimed on sweep
// - Stress poisoning (0xDE) verifying zero live-object corruption across many
//   collections
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../copy.c"
#include "../gc_heap.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  (void)hook;
}
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void SKIP_invalid_utf8(void) {
  abort();
}

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} test_gctype_t;

// Node: { void* a; void* b; int64_t val; } -> refMask bit 0 and bit 1
static test_gctype_t node_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 24},
    .mask = {0x3},
};
static void* node_vtable[2] = {NULL, &node_ty};

// Blob: { int64_t a; int64_t b; } -> pointerless (noscan)
static test_gctype_t blob_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 16},
    .mask = {0x0},
};
static void* blob_vtable[2] = {NULL, &blob_ty};

typedef struct {
  void* a;
  void* b;
  int64_t val;
} test_node_t;

typedef struct {
  int64_t a;
  int64_t b;
} test_blob_t;

static test_node_t* alloc_node(void* a, void* b, int64_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = node_vtable;
  test_node_t* n = (test_node_t*)(mem + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  return n;
}

static test_blob_t* alloc_blob(int64_t a, int64_t b) {
  char* mem = SKIP_gc_alloc_noscan(sizeof(void*) + sizeof(test_blob_t));
  *(void**)mem = blob_vtable;
  test_blob_t* bl = (test_blob_t*)(mem + sizeof(void*));
  bl->a = a;
  bl->b = b;
  return bl;
}

static char* alloc_str(const char* text) {
  uint32_t len = (uint32_t)strlen(text);
  char* mem = SKIP_gc_alloc_noscan(sk_string_header_size + len + 1);
  sk_string_t* hdr = (sk_string_t*)mem;
  hdr->size = len;
  char* s = mem + sk_string_header_size;
  memcpy(s, text, len + 1);
  sk_string_set_hash(s);
  return s;
}

int main(void) {
  setenv("SK_GC_STRESS", "1", 1);
  setenv("SK_GC_VERIFY_WB", "1", 1);
  SKIP_gc_enable();
  SKIP_gc_set_threshold(64 * 1024);

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[4];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 4);

  // 1. Mutable-of-mutable cycle + noscan string & blob survive GC.
  test_node_t* outer = alloc_node(NULL, NULL, 100);
  frame.f.roots[0] = outer;
  test_node_t* inner = alloc_node(NULL, NULL, 200);
  frame.f.roots[1] = inner;
  char* s = alloc_str("survives_gc_noscan");
  frame.f.roots[2] = s;
  test_blob_t* bl = alloc_blob(0x1111, 0x2222);
  outer->a = inner;
  inner->a = outer;  // cycle: outer <-> inner
  inner->b = s;
  outer->b = bl;
  // Drop local roots to inner and s; only outer remains rooted!
  frame.f.roots[1] = NULL;
  frame.f.roots[2] = NULL;

  // Verify SCAN and NOSCAN live in distinct 64 KiB blocks.
  sk_gc_block_t* nblk = sk_gc_find_block(outer);
  sk_gc_block_t* sblk = sk_gc_find_block(s);
  sk_gc_block_t* bblk = sk_gc_find_block(bl);
  assert(nblk != NULL && nblk->kind == SK_GC_KIND_SCAN);
  assert(sblk != NULL && sblk->kind == SK_GC_KIND_NOSCAN);
  assert(bblk != NULL && bblk->kind == SK_GC_KIND_NOSCAN);
  assert(nblk != sblk && nblk != bblk);

  // 2. Allocate > 20 MiB of garbage (small + large + strings + cycles) in a
  //    loop while keeping `outer` rooted AND periodically mutating OLD `inner`
  //    to point to a freshly allocated YOUNG string via write barrier;
  //    SK_GC_VERIFY_WB=1 verifies zero missed OLD->YOUNG edges on every minor
  //    GC!
  SKIP_gc_collect();  // promote outer + inner + bl to OLD
  for (int iter = 0; iter < 50000; iter++) {
    test_node_t* g1 = alloc_node(NULL, NULL, iter);
    test_node_t* g2 = alloc_node(g1, NULL, iter + 1);
    g1->a = g2;  // dead cycle!
    char* gs = alloc_str("ephemeral_garbage_string_payload");
    (void)gs;
    if (iter % 1000 == 0) {
      char buf[64];
      snprintf(buf, sizeof(buf), "old_to_young_%d", iter);
      char* fresh_s = alloc_str(buf);
      test_node_t* inner_cur = (test_node_t*)outer->a;
      inner_cur->b = fresh_s;
      SKIP_gc_write_barrier(inner_cur, fresh_s);
    }
    if (iter % 500 == 0) {
      // Large > 16 KiB noscan string
      char* lmem = SKIP_gc_alloc_noscan(sk_string_header_size + 32768 + 1);
      sk_string_t* lhdr = (sk_string_t*)lmem;
      lhdr->size = 32768;
      char* ls = lmem + sk_string_header_size;
      memset(ls, 'x', 32768);
      ls[32768] = '\0';
      sk_string_set_hash(ls);
    }
  }

  assert(SKIP_gc_minor_collections() >= 10);
  assert(SKIP_gc_major_collections() >= 2);
  assert(g_gc_heap.freed_large > 0);
  // Line-hole recycling should keep live blocks tiny during the 50k loop!
  assert(g_gc_heap.block_set_len <= 8);
  SKIP_gc_collect();
  assert(SKIP_gc_live_bytes() < 4096);

  // Verify rooted cyclic graph + latest OLD->YOUNG mutated child survived!
  assert(outer->val == 100);
  test_node_t* inner2 = (test_node_t*)outer->a;
  assert(inner2->val == 200);
  assert(inner2->a == outer);
  assert(strcmp((char*)inner2->b, "old_to_young_49000") == 0);
  test_blob_t* bl2 = (test_blob_t*)outer->b;
  assert(bl2->a == 0x1111 && bl2->b == 0x2222);

  // 2b. Allocate a temporary multi-block live chain (> 512 KiB) so extra
  //     64 KiB blocks are allocated, then drop it and verify full blocks are
  //     freed/recycled back (`freed_blocks > 0`).
  {
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } burst_frame;
    memset(&burst_frame, 0, sizeof(burst_frame));
    SKIP_gc_push_frame(&burst_frame.hdr, 1);
    test_node_t* head = NULL;
    for (int i = 0; i < 20000; i++) {
      test_node_t* n = alloc_node(head, NULL, i);
      head = n;
      burst_frame.f.roots[0] = head;
    }
    assert(g_gc_heap.block_set_len >= 8);
    burst_frame.f.roots[0] = NULL;
    SKIP_gc_pop_frame(&burst_frame.hdr);
    SKIP_gc_collect();
    assert(g_gc_heap.freed_blocks >= 6);
  }

  // 3. Simulated exception unwind: push nested frame, then restore parent.
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[1];
    } f;
  } inner_frame;
  memset(&inner_frame, 0, sizeof(inner_frame));
  SKIP_gc_push_frame(&inner_frame.hdr, 1);
  inner_frame.f.roots[0] = alloc_node(NULL, NULL, 999);
  SKIP_gc_restore_frame(&frame.hdr);
  assert(SKIP_gc_get_frame() == &frame.hdr);

  // 4. Drop last root -> everything (including the cycle!) must be freed.
  frame.f.roots[0] = NULL;
  SKIP_gc_collect();
  assert(SKIP_gc_live_bytes() == 0);
  assert(g_gc_heap.all_blocks == NULL);
  assert(g_gc_heap.large_list == NULL);

  SKIP_gc_pop_frame(&frame.hdr);
  assert(SKIP_gc_get_frame() == NULL);

  // 5. Native stack-scan mode (`sk_gc_stack_top == NULL`): verify that objects
  //    held only in C local variables/registers — including an interior `char*`
  //    into a GC string — survive minor + major GC with 0xDE line poisoning.
  {
    test_node_t* volatile ns_a = alloc_node(NULL, NULL, 777);
    test_node_t* volatile ns_b = alloc_node(ns_a, NULL, 888);
    ns_a->a = ns_b;
    SKIP_gc_write_barrier(ns_a, ns_b);
    char* ns_str = alloc_str("native_stack_interior_probe");
    char* volatile interior_ptr = ns_str + 7;  // points to "stack_interior_probe"
    ns_str = NULL;
    for (int i = 0; i < 5000; i++) {
      (void)alloc_node(NULL, NULL, i);
      (void)alloc_str("ephemeral_garbage");
    }
    SKIP_gc_collect_minor();
    SKIP_gc_collect();
    assert(ns_a->val == 777);
    assert(((test_node_t*)ns_a->a)->val == 888);
    assert(((test_node_t*)ns_a->a)->a == ns_a);
    assert(strcmp((char*)interior_ptr, "stack_interior_probe") == 0);
  }

  printf("gc heap stress: OK (minor=%" PRIu64 ", major=%" PRIu64
         ", freed_blocks=%" PRIu64 ", freed_large=%" PRIu64 ")\n",
         SKIP_gc_minor_collections(), SKIP_gc_major_collections(),
         g_gc_heap.freed_blocks, g_gc_heap.freed_large);
  return 0;
}
