/*
 * SPDX-License-Identifier: LGPL-3.0-only
 * Copyright (C) 2026 Corey Pennycuff
 */

/**
 * @file
 *
 * Fuzz harness for reading a heap image (image.h): the bytes go through
 * grheap_image_from_bytes, and an image it accepts is instantiated into a
 * fresh heap whose types the harness knows, collected, and taken again.
 *
 * An image begins with this build's identity, which changes with every edit
 * of the library, so a seed holding one would be refused at the prefix after
 * the next build and reach nothing. The first input byte therefore chooses:
 * even, the rest is the whole image as it is (the prefix is fuzzed too); odd,
 * the harness writes this build's real prefix and the rest follows it (the
 * header and the sections are fuzzed). In that form every offset the body
 * holds (the header's ten and each type's name and layout) counts from the
 * start of the header, and the harness adds the prefix's length, so a seed
 * also survives a version string of another length.
 * tests/fuzz/make_image_seeds.py writes the seeds, and `make test` replays
 * them.
 *
 * GRHEAP_FUZZ_TRACE=1 prints how far each input got, which is how the seeds
 * are shown to reach the stage each was written for.
 */

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/group.h>
#include <ghoti.io/runtime-core/b/options.h>
#include <ghoti.io/runtime-core/b/roots.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the types an image may name ---------------------------------------- */

typedef struct Node {
  void * a;
  void * b;
  uint64_t id;
} Node;

static void node_trace(GRHEAP_Tracer * t, void * payload) {
  Node * n = payload;
  grheap_trace_slot(t, &n->a);
  grheap_trace_slot(t, &n->b);
}

static const GRHEAP_LayoutField node_fields[] = {
    {offsetof(Node, a), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, b), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, id), 8, GRHEAP_FIELD_UINT}};
static const GRHEAP_Layout node_layout = {sizeof(Node), node_fields, 3, 0, NULL, 0};

static const GRHEAP_Type plain_type =
    GRHEAP_TYPE_INIT("plain", sizeof(Node), node_trace, NULL, NULL, NULL, NULL);
static const GRHEAP_Type laid_type = GRHEAP_TYPE_INIT_ALL("laid-node", sizeof(Node),
    node_trace, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &node_layout);
static const GRHEAP_Type leaf_type =
    GRHEAP_TYPE_INIT("leaf", 16, NULL, NULL, NULL, NULL, NULL);

static const GRHEAP_LayoutField str_head[] = {
    {0, 4, GRHEAP_FIELD_UINT}, {4, 2, GRHEAP_FIELD_UINT}, {6, 2, GRHEAP_FIELD_PAD}};
static const GRHEAP_LayoutField str_unit[] = {{0, 2, GRHEAP_FIELD_UINT}};
static const GRHEAP_Layout str_layout = {8, str_head, 3, 2, str_unit, 1};
static const GRHEAP_Type str_type = GRHEAP_TYPE_INIT_ALL("str", 8, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, &str_layout);

typedef struct WCell {
  void * target;
} WCell;
static const GRHEAP_WeakSpec wcell_spec = {
    GRHEAP_WEAK_CELL, offsetof(WCell, target), 0, 0, false, NULL};
static const GRHEAP_Type wcell_type =
    GRHEAP_TYPE_INIT("wcell", sizeof(WCell), NULL, NULL, &wcell_spec, NULL, NULL);

/* A length its restore hook checks: the heap knows where bytes are, the type
 * what they mean. */
typedef struct Counted {
  uint32_t length;
  uint32_t pad;
  unsigned char bytes[16];
} Counted;
static const GRHEAP_LayoutField counted_fields[] = {
    {0, 4, GRHEAP_FIELD_UINT}, {4, 4, GRHEAP_FIELD_PAD}, {8, 16, GRHEAP_FIELD_BYTES}};
static const GRHEAP_Layout counted_layout = {sizeof(Counted), counted_fields, 3, 0, NULL, 0};
static GRHEAP_Result counted_restore(
    GRCORE_Context * context, void * payload, GRHEAP_ImageReader * reader, void * user) {
  (void)context;
  (void)reader;
  (void)user;
  return ((Counted *)payload)->length <= sizeof ((Counted *)payload)->bytes
      ? GRHEAP_OK
      : GRHEAP_ERR_INVALID;
}
static const GRHEAP_Type counted_type = GRHEAP_TYPE_INIT_ALL("counted", sizeof(Counted), NULL,
    NULL, NULL, NULL, counted_restore, NULL, NULL, NULL, &counted_layout);

static const GRHEAP_Type * const known[] = {
    &plain_type, &laid_type, &leaf_type, &str_type, &wcell_type, &counted_type};

static const GRHEAP_Type * resolve(void * user, const char * name) {
  (void)user;
  for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
    if (strcmp(known[i]->name, name) == 0) {
      return known[i];
    }
  }
  return NULL;
}

/* The one external a merge resolves: "x", a leaf the destination holds. */
static void * resolve_external(void * user, const void * name, size_t length) {
  return length == 1 && memcmp(name, "x", 1) == 0 ? user : NULL;
}

/* ---- the roots ----------------------------------------------------------- */

#define MAX_ROOTS 64

typedef struct Box {
  uint64_t words[MAX_ROOTS];
  size_t count;
} Box;

static void box_enumerate(
    GRCORE_Context * context, void * value, const GRCORE_RootVisitor * visitor) {
  (void)context;
  Box * box = value;
  if (visitor->slot != NULL) {
    for (size_t i = 0; i < box->count; i++) {
      visitor->slot(visitor->user, &box->words[i]);
    }
  }
}
static const GRCORE_RootSource box_source = GRCORE_ROOT_SOURCE_INIT("box", box_enumerate);

/* ---- this build's prefix --------------------------------------------------- */

static unsigned char prefix[600];
static size_t prefix_size;

/* The prefix of an image of an empty heap: magic, kind, version, producer
 * and identity, up to where the header begins. */
static void learn_prefix(void) {
  GRCORE_Group * group = NULL;
  GRCORE_Context * context = NULL;
  GRHEAP_Heap * heap = NULL;
  GRHEAP_Image * image = NULL;
  if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK ||
      grcore_context_create(group, NULL, &context) != GRCORE_OK ||
      grheap_heap_create(context, NULL, &heap) != GRHEAP_OK ||
      grheap_image_take(heap, NULL, &image) != GRHEAP_OK) {
    abort();
  }
  size_t size = 0;
  const unsigned char * b = grheap_image_bytes(image, &size);
  size_t end = 14u + b[12] + b[13u + b[12]];
  if (end > size || end > sizeof prefix) {
    abort();
  }
  memcpy(prefix, b, end);
  prefix_size = end;
  grheap_image_release(image);
  grcore_context_destroy(context);
  grcore_group_destroy(group);
}

/* ---- the body form ------------------------------------------------------------ */

static uint64_t get64(const unsigned char * p) {
  uint64_t v = 0;
  for (size_t i = 0; i < 8; i++) {
    v |= (uint64_t)p[i] << (8u * i);
  }
  return v;
}

static void put64(unsigned char * p, uint64_t v) {
  for (size_t i = 0; i < 8; i++) {
    p[i] = (unsigned char)(v >> (8u * i));
  }
}

/* Adds the prefix's length to the offsets a body holds, as far as the body
 * has room for them; whatever does not fit is left for the reader to refuse. */
static void rebase(unsigned char * body, size_t length) {
  enum { HEADER = 20 * 8, TYPE = 80, EXTERNAL = 16, TYPES = 8, OBJECTS = 9, ROOTS = 12,
      EXTERNALS = 19 };
  if (length < HEADER) {
    return;
  }
  uint64_t types = get64(body + 8u * TYPES), objects = get64(body + 8u * OBJECTS);
  uint64_t externals = get64(body + 8u * EXTERNALS), roots = get64(body + 8u * ROOTS);
  for (size_t f = 8; f < 18; f++) {
    put64(body + 8u * f, get64(body + 8u * f) + prefix_size);
  }
  put64(body + 8u * EXTERNALS, externals + prefix_size);
  /* The externals' name offsets, while their records lie inside the body. */
  if (externals <= roots && roots <= length) {
    for (uint64_t at = externals; roots - at >= EXTERNAL; at += EXTERNAL) {
      put64(body + at, get64(body + at) + prefix_size);
    }
  }
  /* The types' records, while they lie inside the body. */
  if (types > objects || objects > length) {
    return;
  }
  for (uint64_t at = types; objects - at >= TYPE; at += TYPE) {
    put64(body + at, get64(body + at) + prefix_size);
    uint64_t layout = get64(body + at + 64);
    if (layout != 0) {
      put64(body + at + 64, layout + prefix_size);
    }
  }
}

/* ---- one input --------------------------------------------------------------- */

static void trace(const char * stage, int result) {
  static int on = -1;
  if (on < 0) {
    const char * env = getenv("GRHEAP_FUZZ_TRACE");
    on = env != NULL && env[0] == '1';
  }
  if (on) {
    fprintf(stderr, "%s=%d ", stage, result);
  }
}

int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
  if (prefix_size == 0) {
    learn_prefix();
  }
  if (size == 0) {
    return 0;
  }
  const unsigned char * bytes = data + 1;
  size_t length = size - 1;
  unsigned char * joined = NULL;
  if ((data[0] & 1u) != 0) {
    joined = malloc(prefix_size + length);
    if (joined == NULL) {
      return 0;
    }
    memcpy(joined, prefix, prefix_size);
    if (length != 0) {
      memcpy(joined + prefix_size, bytes, length);
    }
    rebase(joined + prefix_size, length);
    bytes = joined;
    length += prefix_size;
  }
  GRHEAP_Image * image = NULL;
  const char * reason = NULL;
  GRHEAP_Result r = grheap_image_from_bytes(bytes, length, NULL, &image, &reason);
  trace("read", r);
  free(joined);
  if (r != GRHEAP_OK) {
    if (reason == NULL) {
      abort(); /* every refusal of bytes says why */
    }
    trace("end", 0);
    return 0;
  }
  size_t roots = grheap_image_root_count(image);
  if (roots <= MAX_ROOTS) {
    GRCORE_Group * group = NULL;
    GRCORE_Context * context = NULL;
    GRCORE_Options * options = NULL;
    GRHEAP_Heap * heap = NULL;
    Box box;
    memset(&box, 0, sizeof box);
    box.count = roots;
    /* A budget, so a claimed object count costs a LIMIT and not the host. */
    if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK ||
        grcore_options_create(NULL, &options) != GRCORE_OK) {
      abort();
    }
    grcore_options_set_memory_bytes(options, 64u << 20);
    if (grcore_context_create(group, options, &context) != GRCORE_OK ||
        grheap_heap_create(context, NULL, &heap) != GRHEAP_OK ||
        grcore_context_add_root_source(context, &box_source, &box) != GRCORE_OK) {
      abort();
    }
    grcore_options_destroy(options);
    GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, NULL);
    r = grheap_image_instantiate(heap, image, &env);
    trace("instantiate", r);
    GRHEAP_ImageFailure failure;
    if (grheap_image_failure(heap, &failure) != GRHEAP_OK || failure.result != r) {
      abort(); /* the record is the call's result */
    }
    if (r != GRHEAP_OK && getenv("GRHEAP_FUZZ_TRACE") != NULL) {
      fprintf(stderr, "(%s: %s) ", failure.type != NULL ? failure.type : "-",
          failure.reason != NULL ? failure.reason : "-");
    }
    if (r == GRHEAP_OK) {
      trace("collect", grheap_collect(heap));
      GRHEAP_Image * again = NULL;
      r = grheap_image_take(heap, NULL, &again);
      trace("retake", r);
      grheap_image_release(again);
    }
    grcore_context_destroy(context);
    grcore_group_destroy(group);

    /* The merge (RH-16), into a heap that already holds the external "x" and
     * an object with a stable ID: either kind of image is offered to it. */
    if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK ||
        grcore_options_create(NULL, &options) != GRCORE_OK) {
      abort();
    }
    grcore_options_set_memory_bytes(options, 64u << 20);
    void * x = NULL;
    uint64_t id = 0;
    if (grcore_context_create(group, options, &context) != GRCORE_OK ||
        grheap_heap_create(context, NULL, &heap) != GRHEAP_OK ||
        grheap_alloc(heap, &leaf_type, &x) != GRHEAP_OK ||
        grheap_root_add(heap, &x) != GRHEAP_OK || grheap_id_of(heap, x, &id) != GRHEAP_OK) {
      abort();
    }
    grcore_options_destroy(options);
    void * out[MAX_ROOTS];
    GRHEAP_RestoreEnv merge_env = GRHEAP_RESTORE_ENV_INIT(resolve, x);
    r = grheap_image_instantiate_subgraph(heap, image, &merge_env, resolve_external, out, roots);
    trace("merge", r);
    if (grheap_image_failure(heap, &failure) != GRHEAP_OK || failure.result != r) {
      abort();
    }
    void * back = NULL;
    trace("collect", grheap_collect(heap));
    if (grheap_object_of_id(heap, id, &back) != GRHEAP_OK || back != x) {
      abort(); /* the heap's own object, and its ID, survive any merge */
    }
    grcore_context_destroy(context);
    grcore_group_destroy(group);
  }
  grheap_image_release(image);
  trace("end", 0);
  return 0;
}
