/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Runtime-heap.
 *
 * Ghoti.io Runtime-heap is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Runtime-heap is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * A consumer of the shared library, as an engine is one: a C program built
 * against the installed headers without GRHEAP_STATIC, linked to the shared
 * library, with its host-instance types in static initializers.
 *
 * The unit tests link the archive, where a hook named in a static initializer
 * is the hook. A consumer of a Windows DLL gets the address of its import
 * thunk instead, so anything that knows a type by its hooks' addresses works
 * in every other test and fails here (`make check-shared-consumer`). It
 * allocates from both types, and takes an image and restores it with the
 * header's pointer width changed, which a heap accepts only when it laid every
 * object out itself.
 *
 * Built with PLANT_UNMARKED, the types lose the mark that says
 * ::GRHEAP_HOST_INSTANCE_TYPE made them, and the program must fail: the gate's
 * proof that it reports a refused type.
 */

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/group.h>
#include <ghoti.io/runtime-core/b/roots.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "shared consumer failed: %s (line %d)\n", #condition,    \
          __LINE__);                                                           \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static int finalized = 0;

static void count_final(const GRCORE_HostType * type, void * bytes, size_t n) {
  (void)type;
  (void)bytes;
  (void)n;
  finalized++;
}

static GRCORE_Result copy_encode(const GRCORE_HostType * type,
    const void * bytes, uint8_t * out, size_t capacity, size_t * out_length) {
  *out_length = type->byte_count;
  if (capacity < type->byte_count) {
    return GRCORE_ERR_LIMIT;
  }
  memcpy(out, bytes, type->byte_count);
  return GRCORE_OK;
}

static GRCORE_Result copy_decode(const GRCORE_HostType * type,
    const uint8_t * in, size_t length, void * bytes) {
  if (length != type->byte_count) {
    return GRCORE_ERR_CORRUPT;
  }
  memcpy(bytes, in, length);
  return GRCORE_OK;
}

#ifdef PLANT_UNMARKED
static GRHEAP_Type plain_type =
#else
static const GRHEAP_Type plain_type =
#endif
    GRHEAP_HOST_INSTANCE_TYPE("consumer plain", NULL, false, NULL);
static const GRHEAP_Type final_type =
    GRHEAP_HOST_INSTANCE_TYPE("consumer final", NULL, true, NULL);

static uint64_t roots[2];

static void enumerate(GRCORE_Context * context, void * value,
    const GRCORE_RootVisitor * visitor) {
  (void)context;
  (void)value;
  if (visitor->slot != NULL) {
    visitor->slot(visitor->user, &roots[0]);
    visitor->slot(visitor->user, &roots[1]);
  }
}

static const GRCORE_RootSource root_source =
    GRCORE_ROOT_SOURCE_INIT("shared consumer", enumerate);

static const GRHEAP_Type * resolve(void * user, const char * name) {
  (void)user;
  if (strcmp(name, plain_type.name) == 0) {
    return &plain_type;
  }
  return strcmp(name, final_type.name) == 0 ? &final_type : NULL;
}

typedef struct {
  GRCORE_Group * group;
  GRCORE_Context * context;
  GRHEAP_Heap * heap;
} World;

static void world_open(World * w, const GRCORE_HostType * plain,
    const GRCORE_HostType * with_finalizer) {
  CHECK(grcore_group_create(NULL, NULL, &w->group) == GRCORE_OK);
  CHECK(grcore_context_create(w->group, NULL, &w->context) == GRCORE_OK);
  CHECK(grheap_heap_create(w->context, NULL, &w->heap) == GRHEAP_OK);
  CHECK(grcore_context_add_root_source(w->context, &root_source, w) ==
      GRCORE_OK);
  CHECK(grheap_host_type_register(w->heap, plain) == GRHEAP_OK);
  CHECK(grheap_host_type_register(w->heap, with_finalizer) == GRHEAP_OK);
}

static void world_close(World * w) {
  CHECK(grcore_context_destroy(w->context) == GRCORE_OK);
  CHECK(grcore_group_destroy(w->group) == GRCORE_OK);
}

int main(void) {
  static GRCORE_HostType plain = GRCORE_HOST_TYPE_INIT("consumer_plain", 1);
  static GRCORE_HostType with_finalizer =
      GRCORE_HOST_TYPE_INIT("consumer_final", 1);
  plain.byte_count = with_finalizer.byte_count = 8;
  plain.encode = with_finalizer.encode = copy_encode;
  plain.decode = with_finalizer.decode = copy_decode;
  with_finalizer.finalizer = count_final;
#ifdef PLANT_UNMARKED
  plain_type.host_instance = false;
#endif

  World source;
  world_open(&source, &plain, &with_finalizer);
  GRHEAP_HostInstance * a = NULL;
  GRHEAP_HostInstance * b = NULL;
  CHECK(grheap_host_instance_alloc(source.heap, &plain_type, &plain, 1, &a) ==
      GRHEAP_OK);
  roots[0] = (uint64_t)(uintptr_t)a;
  CHECK(grheap_host_instance_alloc(
            source.heap, &final_type, &with_finalizer, 2, &b) == GRHEAP_OK);
  roots[1] = (uint64_t)(uintptr_t)b;
  memcpy(grheap_host_instance_bytes(a), "consumer", 8);
  CHECK(grheap_collect(source.heap) == GRHEAP_OK);

  GRHEAP_Image * image = NULL;
  CHECK(grheap_image_take(source.heap, NULL, &image) == GRHEAP_OK);
  size_t size = 0;
  const unsigned char * taken = grheap_image_bytes(image, &size);
  unsigned char * copy = malloc(size);
  CHECK(copy != NULL);
  memcpy(copy, taken, size);
  grheap_image_release(image);
  /* The header follows the prefix (the producer's and identity's lengths are
   * at bytes 12 and 13 + producer); its second field is the pointer width. */
  size_t producer = copy[12];
  unsigned char * header = copy + 14 + producer + copy[13 + producer];
  header[8] = (unsigned char)(12u - sizeof(void *));

  roots[0] = 0;
  roots[1] = 0;
  CHECK(grheap_collect(source.heap) == GRHEAP_OK);
  CHECK(finalized == 1);
  world_close(&source);

  World restored;
  world_open(&restored, &plain, &with_finalizer);
  GRHEAP_Image * read = NULL;
  CHECK(grheap_image_from_bytes(copy, size, NULL, &read, NULL) == GRHEAP_OK);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, NULL);
  CHECK(grheap_image_instantiate(restored.heap, read, &env) == GRHEAP_OK);
  grheap_image_release(read);
  free(copy);
  GRHEAP_HostInstance * again = (GRHEAP_HostInstance *)(uintptr_t)roots[0];
  CHECK(again != NULL && again->type == &plain && again->engine_word == 1);
  CHECK(memcmp(grheap_host_instance_bytes(again), "consumer", 8) == 0);
  world_close(&restored);
  CHECK(finalized == 2);
  printf("shared consumer: host instances allocate and restore\n");
  return 0;
}
