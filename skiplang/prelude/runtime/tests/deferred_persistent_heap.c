// Standalone regression test for deferred persistent heap opening
// (`sk_open_persistent_heap`, `SKIP_intern_const`, `SKIP_register_const_slot`,
// and bootstrap-heap deep copying in `SKIP_intern_shared`).
#define SKIP64 1
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../consts.c"
#include "../intern.c"
#include "../memory.c"
#include "../obstack.c"
#include "../palloc.c"
#include "../runtime.c"
#include "../stack.c"

// Minimal stubs required by the included runtime translation units.
void SKIP_invalid_utf8() {
  abort();
}
void SKIP_throw_cruntime(int32_t code) {
  _exit(code);
}
void sk_call_external_pointer_destructor(char* p, uint32_t v) {
  (void)p;
  (void)v;
}
char* sk_get_external_pointer() {
  return NULL;
}
void sk_free_root(Contexts c) {
  (void)c;
}

// Two-pointer GC class used to verify SKIP_intern_obj + DAG sharing across
// the read-only bootstrap heap.
typedef struct {
  void* left;
  void* right;
} test_pair_t;

static struct {
  SKIP_gc_type_t hdr;
  SkipInt refMask[1];
} pair_gc_type_storage = {
    .hdr =
        {
            .m_refsHintMask = 1,
            .m_kind = 0,
            .m_unused_tilesPerMask = 0,
            .m_hasName = 0,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_unused_internedMetadataByteSize = 2 * sizeof(void*),
            .m_userByteSize = sizeof(test_pair_t),
            .m_typeIdentity = 0,
        },
    .refMask = {0x3},
};

static void* pair_vtable_slots[2] = {NULL, &pair_gc_type_storage.hdr};

static test_pair_t* make_obstack_pair(void* left, void* right) {
  size_t total = sizeof(void*) + sizeof(test_pair_t);
  char* mem = SKIP_Obstack_alloc(total);
  *(void**)mem = &pair_vtable_slots[0];
  test_pair_t* p = (test_pair_t*)(mem + sizeof(void*));
  p->left = left;
  p->right = right;
  return p;
}

uint32_t SKIP_is_string(char* obj) {
  if (obj == NULL) return 0;
  void* vtable = *((void**)obj - 1);
  return vtable != &pair_vtable_slots[0];
}

uint32_t SKIP_String_byteSize(char* obj) {
  return get_sk_string(obj)->size;
}

SkipInt SKIP_isEq(char* obj1, char* obj2) {
  if (obj1 == obj2) return 0;
  if (obj1 == NULL || obj2 == NULL) return 1;
  uint32_t s1 = SKIP_String_byteSize(obj1);
  uint32_t s2 = SKIP_String_byteSize(obj2);
  if (s1 != s2) return 1;
  return memcmp(obj1, obj2, s1) == 0 ? 0 : 1;
}

static char* make_obstack_string(const char* s) {
  uint32_t len = (uint32_t)strlen(s);
  size_t total = sk_string_header_size + len + 1;
  char* mem = SKIP_Obstack_alloc(total);
  char* data = mem + sk_string_header_size;
  sk_string_t* hdr = get_sk_string(data);
  hdr->size = len;
  hdr->hash = 0;
  memcpy(data, s, len + 1);
  return data;
}

static int in_current_persistent_heap(void* ptr) {
  return !sk_is_static(ptr);
}

static int run_in_child(void (*fn)(const char*), const char* path) {
  pid_t pid = fork();
  if (pid == 0) {
    fn(path);
    _exit(0);
  }
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
}

static void child_create_and_persist(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  // Also test the legacy backend's SKIP_register_const_slot path.
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  SKIP_register_const_slot(&slot2);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  assert(sk_is_nofile_mode());
  void* old_slot1 = slot1;
  void* old_slot2 = slot2;
  // Simulate a CLI-era local variable still holding an anonymous-heap const.
  void* cli_ref = old_slot1;

  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  assert(!sk_is_nofile_mode());

  // Both const global slots must now point into the persistent mapping.
  assert(slot1 != old_slot1);
  assert(slot2 != old_slot2);
  assert(in_current_persistent_heap(slot1));
  assert(in_current_persistent_heap(slot2));
  assert(strcmp((char*)slot1, "const-alpha") == 0);
  assert(strcmp((char*)slot2, "const-beta-longer-string") == 0);

  // Old bootstrap reference remains readable AND gets deep-copied into the
  // persistent file when interned (no dangling anonymous-heap pointer).
  // Wrapping it twice in an obstack pair also verifies DAG sharing via sk_bfwd
  // without mutating the PROT_READ bootstrap pages.
  assert(strcmp((char*)cli_ref, "const-alpha") == 0);
  sk_saved_obstack_t* saved2 = SKIP_new_Obstack();
  test_pair_t* cli_pair = make_obstack_pair(cli_ref, cli_ref);
  sk_global_lock();
  test_pair_t* persisted_pair = (test_pair_t*)SKIP_intern_shared(cli_pair);
  sk_global_unlock();
  SKIP_destroy_Obstack(saved2);
  assert(in_current_persistent_heap(persisted_pair));
  assert(persisted_pair->left != cli_ref);
  assert(persisted_pair->left == persisted_pair->right);
  assert(in_current_persistent_heap(persisted_pair->left));
  assert(sk_get_ref_count(persisted_pair->left) == 2);
  assert(strcmp((char*)persisted_pair->left, "const-alpha") == 0);

  // Stash it in ginfo->contexts so the reload child verifies cross-process
  // persistence without the anonymous bootstrap heap existing.
  sk_contexts_set((Contexts)persisted_pair);
}

static void child_reload_and_verify(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  SKIP_register_const_slot(&slot2);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  void* old_slot1 = slot1;
  void* old_slot2 = slot2;

  sk_open_persistent_heap(path, 0, 0);
  assert(!sk_is_nofile_mode());
  assert(slot1 != old_slot1);
  assert(slot2 != old_slot2);
  assert(in_current_persistent_heap(slot1));
  assert(in_current_persistent_heap(slot2));
  assert(strcmp((char*)slot1, "const-alpha") == 0);
  assert(strcmp((char*)slot2, "const-beta-longer-string") == 0);

  test_pair_t* loaded = (test_pair_t*)SKIP_contexts_get();
  assert(loaded != NULL);
  assert(in_current_persistent_heap(loaded));
  assert(loaded->left == loaded->right);
  assert(in_current_persistent_heap(loaded->left));
  assert(strcmp((char*)loaded->left, "const-alpha") == 0);
}

static void child_changing_const_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-DIFFERENT"), &slot1);
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  SKIP_register_const_slot(&slot2);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  // Must exit with ERROR_CHANGING_CONST.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_double_open_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_open_persistent_heap(path, 0, 0);
  // Second call must fail with ERROR_MAPPING_FAILED.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_open_after_context_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  ginfo->contexts = (void*)0x1234;
  // Must fail with ERROR_MAPPING_FAILED.
  sk_open_persistent_heap(path, 0, 0);
}

int main(void) {
  char path[] = "/tmp/test-deferred-persistent-heap-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  close(fd);
  unlink(path);

  if (run_in_child(child_create_and_persist, path) != 0) {
    unlink(path);
    return 2;
  }
  if (run_in_child(child_reload_and_verify, path) != 0) {
    unlink(path);
    return 3;
  }
  if (run_in_child(child_changing_const_fails, path) != ERROR_CHANGING_CONST) {
    unlink(path);
    return 4;
  }
  if (run_in_child(child_double_open_fails, path) != ERROR_MAPPING_FAILED) {
    unlink(path);
    return 5;
  }
  if (run_in_child(child_open_after_context_fails, path) !=
      ERROR_MAPPING_FAILED) {
    unlink(path);
    return 6;
  }

  unlink(path);
  return 0;
}
