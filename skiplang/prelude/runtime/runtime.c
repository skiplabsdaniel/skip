#include "runtime.h"

#ifdef SKIP64
#include <unistd.h>
#endif

/*****************************************************************************/
/* Operations on the runtime representation of skip values. */
/*****************************************************************************/

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

SKIP_gc_type_t* get_gc_type(char* skip_object) {
  void** vtable_ptr = container_of(skip_object, sk_class_inst_t, data)->vtable;
  // the gc_type of each object is stored in slot 1 of the vtable,
  // see createVTableBuilders in vtable.sk
  SKIP_gc_type_t** slot1 = (SKIP_gc_type_t**)(vtable_ptr + 1);
  return *slot1;
}

void* SKIP_unsafe_cast(void* obj) {
  return obj;
}

/*****************************************************************************/
/* Primitives that are not used in embedded mode. */
/*****************************************************************************/

void SKIP_Regex_initialize() {}

void SKIP_print_stack_trace() {
  todo("Not implemented", "SKIP_print_stack_trace");
}
void SKIP_print_last_exception_stack_trace_and_exit(void*) {
  todo("Not implemented", "SKIP_print_last_exception_stack_trace_and_exit");
}
void SKIP_unreachableMethodCall(void* msg, void*) {
  todo("Unreachable method call", msg);
}
void SKIP_unreachableWithExplanation(void* explanation) {
  todo("Unreachable", explanation);
}

void SKIP_Obstack_vectorUnsafeSet(char** arr, char* x) {
  *arr = x;
}

void SKIP_Obstack_collect(char*, char**, SkipInt) {}

/*****************************************************************************/
/* Global context synchronization. */
/*****************************************************************************/

void SKIP_contexts_init(Contexts obj) {
  sk_global_lock();
  Contexts contexts = SKIP_intern_shared(obj);
  sk_contexts_set_unsafe(contexts);
  sk_global_unlock();
}

void SKIP_contexts_replace_unsafe(Contexts new_contexts, uint32_t sync) {
  Contexts contexts = SKIP_contexts_get_unsafe();
  sk_commit(SKIP_intern_shared(new_contexts), sync);
  // free current reference
  sk_free_root(contexts);
  // free global reference
  sk_free_root(contexts);
}

void SKIP_unsafe_contexts_incr_ref_count(Contexts obj) {
  sk_incr_ref_count(obj);
}

void SKIP_unsafe_free(Contexts contexts) {
  sk_global_lock();
  sk_free_root(contexts);
  sk_global_unlock();
}

void SKIP_global_lock() {
#ifdef SKIP64
  sk_global_lock();
#endif
}

#ifdef SKIP64
extern int sk_is_locked;
#endif

uint32_t SKIP_global_has_lock() {
#ifdef SKIP64
  return (uint32_t)sk_is_locked;
#endif
#ifdef SKIP32
  return 1;
#endif
}

void SKIP_global_unlock() {
#ifdef SKIP64
  sk_global_unlock();
#endif
}

Contexts sk_context_sync_prepare(uint64_t txTime, Contexts old_contexts,
                                 Context delta, char* synchronizer, char* lockF,
                                 Fork fork, char** out_rtmp) {
  Contexts contexts = SKIP_contexts_get_unsafe();
  if (contexts == NULL) {
#ifdef SKIP64
    fprintf(stderr, "Internal error: you forgot to initialize the context");
#endif
    SKIP_throw_cruntime(ERROR_CONTEXT_NOT_INITIALIZED);
  }
  Context root = SKIP_get_fork_context(contexts, fork);
  Context old_root = SKIP_get_fork_context(old_contexts, fork);

  if (root == delta || old_root == delta) {
// INVALID use of sync, the root should be different
#ifdef SKIP64
    fprintf(stderr, "Internal error: tried to sync with the same context");
#endif
    SKIP_throw_cruntime(ERROR_SYNC_SAME_CONTEXT);
  }
  *out_rtmp = SKIP_resolve_context(txTime, root, delta, synchronizer, lockF);
  return contexts;
}

Contexts sk_context_sync_commit(Contexts contexts, Contexts old_contexts,
                                Contexts resolved_contexts, uint32_t sync) {
  Contexts new_contexts = SKIP_intern_shared(resolved_contexts);
  sk_commit(new_contexts, sync);
  sk_free_root(old_contexts);
  // free current reference
  sk_free_root(contexts);
  // free global reference
  sk_free_root(contexts);
  sk_free_external_pointers();
#ifdef CTX_TABLE
  sk_print_ctx_table();
#endif
  sk_incr_ref_count(new_contexts);
  return new_contexts;
}

int64_t SKIP_Unsafe_Ptr__toInt(char* ptr) {
  return (int64_t)ptr;
}

void* SKIP_Unsafe_array_ptr(char* arr, SkipInt byte_offset) {
  return arr + byte_offset;
}

int64_t SKIP_Unsafe_array_byte_size(char* arr) {
  SKIP_gc_type_t* ty = get_gc_type(arr);
  size_t len = skip_array_len(arr);

  return ty->m_userByteSize * len;
}

uint8_t SKIP_Unsafe_array_get_byte(uint8_t* arr, SkipInt index) {
  return arr[index];
}

void SKIP_Unsafe_array_set_byte(uint8_t* arr, SkipInt index, uint8_t value) {
  arr[index] = value;
}

// Bounded structural byte-size estimator (native 64-bit & Wasm32).
// Walks up to 512 unique objects using stack-only buffers (zero allocation) so
// LazyDir can enforce a byte budget without user-supplied size callbacks.
SkipInt SKIP_estimate_bytes(char* root) {
  if (root == NULL) return 0;
  char* work[512];
  uintptr_t visited[1024];
  memset(visited, 0, sizeof(visited));
  size_t sp = 0;
  size_t seen = 0;
  work[sp++] = root;
  SkipInt total = 0;

  while (sp > 0 && seen < 512) {
    char* obj = work[--sp];
    if (obj == NULL) continue;
    uintptr_t key = (uintptr_t)obj;
    // Ignore sentinel values (e.g. FastOption.SentinelOption = -1).
    if (key < 64 || key == (uintptr_t)-1) continue;

    // Open-addressed visited check (capacity 1024).
    size_t idx = ((key >> 3) ^ (key >> 13)) & 1023;
    int dup = 0;
    while (visited[idx] != 0) {
      if (visited[idx] == key) {
        dup = 1;
        break;
      }
      idx = (idx + 1) & 1023;
    }
    if (dup) continue;
    visited[idx] = key;
    seen++;

    if (SKIP_is_string(obj)) {
      total += (SkipInt)(sk_string_header_size + get_sk_string(obj)->size + 1);
      continue;
    }
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (ty == NULL) continue;
    size_t len = skip_object_len(ty, obj);
    size_t left = uninterned_metadata_byte_size(ty);
    size_t elem_sz = (size_t)ty->m_userByteSize;
    total += (SkipInt)(left + elem_sz * len);

    if ((ty->m_refsHintMask & 1) != 0) {
      size_t words = elem_sz / sizeof(void*);
      const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
      for (size_t e = 0; e < len && sp < 512; e++) {
        char* elem = obj + e * elem_sz;
        for (size_t w = 0; w < words && sp < 512; w++) {
          if ((ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
            char* child = *(char**)(elem + w * sizeof(void*));
            if (child != NULL) work[sp++] = child;
          }
        }
      }
    }
  }
  return total;
}

typedef struct {
  char* obj;
  SKIP_gc_type_t* ty;
  size_t len;
  size_t elem;
  size_t word;
} sk_b3_frame_t;

// Canonical structural 256-bit BLAKE3 digest (64-char hex String).
// Deterministic, pointer-address-independent, injective across types/lengths,
// and portable across native 64-bit and Wasm32.
char* SKIP_canonical_blake3(char* root) {
  sk_blake3_stream_t st;
  sk_blake3_stream_init(&st);

  size_t cap = 64;
  size_t sp = 0;
  sk_b3_frame_t* frames =
      (sk_b3_frame_t*)sk_malloc(cap * sizeof(sk_b3_frame_t));

  char* cur = root;
  int have_cur = 1;

  while (have_cur || sp > 0) {
    if (have_cur) {
      have_cur = 0;
      if (cur == NULL) {
        uint8_t tag = 0x00;
        sk_blake3_stream_update(&st, &tag, 1);
        continue;
      }
      uintptr_t key = (uintptr_t)cur;
      if (key < 64 || key == (uintptr_t)-1) {
        uint8_t buf[9];
        buf[0] = 0x04;
        uint64_t v = (uint64_t)key;
        memcpy(buf + 1, &v, 8);
        sk_blake3_stream_update(&st, buf, 9);
        continue;
      }
      if (SKIP_is_string(cur)) {
        sk_string_t* str = get_sk_string(cur);
        uint8_t hdr[5];
        hdr[0] = 0x01;
        uint32_t sz = str->size;
        memcpy(hdr + 1, &sz, 4);
        sk_blake3_stream_update(&st, hdr, 5);
        if (sz > 0) {
          sk_blake3_stream_update(&st, str->data, sz);
        }
        continue;
      }
      SKIP_gc_type_t* ty = get_gc_type(cur);
      size_t len = skip_object_len(ty, cur);
      uint8_t hdr[17];
      hdr[0] = ty_is_array(ty) ? 0x02 : 0x03;
      uint64_t tid = (uint64_t)ty->m_typeIdentity;
      uint32_t l32 = (uint32_t)len;
      uint32_t usz = (uint32_t)ty->m_userByteSize;
      memcpy(hdr + 1, &tid, 8);
      memcpy(hdr + 9, &l32, 4);
      memcpy(hdr + 13, &usz, 4);
      sk_blake3_stream_update(&st, hdr, 17);

      if ((ty->m_refsHintMask & 1) == 0) {
        size_t total_bytes = (size_t)ty->m_userByteSize * len;
        if (total_bytes > 0) {
          sk_blake3_stream_update(&st, cur, total_bytes);
        }
        continue;
      }

      if (len > 0) {
        if (sp == cap) {
          size_t ncap = cap * 2;
          sk_b3_frame_t* nf =
              (sk_b3_frame_t*)sk_malloc(ncap * sizeof(sk_b3_frame_t));
          memcpy(nf, frames, sp * sizeof(sk_b3_frame_t));
          sk_free_size(frames, cap * sizeof(sk_b3_frame_t));
          frames = nf;
          cap = ncap;
        }
        frames[sp].obj = cur;
        frames[sp].ty = ty;
        frames[sp].len = len;
        frames[sp].elem = 0;
        frames[sp].word = 0;
        sp++;
      }
      continue;
    }

    sk_b3_frame_t* f = &frames[sp - 1];
    size_t elem_sz = (size_t)f->ty->m_userByteSize;
    size_t words = elem_sz / sizeof(void*);
    const size_t mask_bits = sizeof(f->ty->m_refMask[0]) * 8;

    int descended = 0;
    while (f->elem < f->len) {
      char* elem_ptr = f->obj + f->elem * elem_sz;
      while (f->word < words) {
        size_t w = f->word++;
        if ((f->ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
          uint8_t rtag = 0xFE;
          sk_blake3_stream_update(&st, &rtag, 1);
          cur = *(char**)(elem_ptr + w * sizeof(void*));
          have_cur = 1;
          descended = 1;
          break;
        } else {
          sk_blake3_stream_update(&st, elem_ptr + w * sizeof(void*),
                                  sizeof(void*));
        }
      }
      if (descended) break;
      size_t tail = elem_sz - words * sizeof(void*);
      if (tail > 0) {
        sk_blake3_stream_update(&st, elem_ptr + words * sizeof(void*), tail);
      }
      f->elem++;
      f->word = 0;
    }
    if (!descended) {
      uint8_t end_tag = 0xFF;
      sk_blake3_stream_update(&st, &end_tag, 1);
      sp--;
    }
  }

  sk_free_size(frames, cap * sizeof(sk_b3_frame_t));

  uint8_t digest[32];
  sk_blake3_stream_finalize256(&st, digest);
  static const char hex_chars[16] = "0123456789abcdef";
  char hex[64];
  for (size_t i = 0; i < 32; i++) {
    hex[2 * i] = hex_chars[(digest[i] >> 4) & 0xF];
    hex[2 * i + 1] = hex_chars[digest[i] & 0xF];
  }
  return sk_string_create(hex, 64);
}
