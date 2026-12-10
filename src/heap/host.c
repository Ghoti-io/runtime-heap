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

/*
 * The instance of a host-defined type (host.h): its hooks, the registry of
 * host types, and the torture checks of its raw bytes.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

#include <ghoti.io/runtime-heap/host.h>
#include <ghoti.io/runtime-heap/image.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** A registered type and the header as this version reads it. */
struct GRHEAP_HostEntry {
  const GRCORE_HostType * type;
  GRCORE_HostType view;
};

#define HOST_HEADER_BYTES GRHEAP_HOST_HEADER_BYTES

/* ---- reading a header -------------------------------------------------
 *
 * A registered header was accepted by grcore_host_type_check, so the members
 * through `user` are there; a member past them is read only where `size`
 * covers it, as the check reads it. */

#define HOST_HAS(t, member)                                                  \
  ((t)->size >= offsetof(GRCORE_HostType, member) + sizeof((t)->member))

static size_t weak_count(const GRCORE_HostType * t) {
  return HOST_HAS(t, weak_slot_count) && HOST_HAS(t, weak_slots) &&
          t->weak_slots != NULL
      ? t->weak_slot_count
      : 0u;
}

static GRCORE_HostFinalizeFn finalizer_of(const GRCORE_HostType * t) {
  return HOST_HAS(t, finalizer) ? t->finalizer : NULL;
}

static size_t round8(size_t n) {
  return (n + 7u) & ~(size_t)7u;
}

/** The payload bytes of an instance of `t`, with or without a canary. */
static size_t instance_bytes(const GRCORE_HostType * t, bool canary) {
  return HOST_HEADER_BYTES + 8u * (size_t)t->slot_count +
      round8(t->byte_count) + (canary ? GRHEAP_HOST_CANARY_BYTES : 0u);
}

static unsigned char * raw_of(GRHEAP_HostInstance * inst) {
  return (unsigned char *)(void *)&grheap_host_instance_words(inst)[inst->slot_count];
}

/* ---- the registry ----------------------------------------------------- */

static const struct GRHEAP_HostEntry * entry_of(
    const GRHEAP_Heap * heap, const GRCORE_HostType * type) {
  for (size_t i = 0; i < heap->nhost_types; i++) {
    if (heap->host_types[i].type == type) {
      return &heap->host_types[i];
    }
  }
  return NULL;
}

const GRCORE_HostType * grheap_host_type_find(
    const GRHEAP_Heap * heap, const char * name, uint32_t version) {
  if (heap == NULL || name == NULL) {
    return NULL;
  }
  for (size_t i = 0; i < heap->nhost_types; i++) {
    const GRCORE_HostType * v = &heap->host_types[i].view;
    if (v->version == version && strcmp(v->name, name) == 0) {
      return heap->host_types[i].type;
    }
  }
  return NULL;
}

GRHEAP_Result grheap_host_type_register(
    GRHEAP_Heap * heap, const GRCORE_HostType * type) {
  if (heap == NULL || type == NULL || !grheap_usable(heap) || heap->busy) {
    return GRHEAP_ERR_INVALID;
  }
  GRCORE_HostType view;
  if (grcore_host_type_check(type, &view) != GRCORE_OK) {
    return GRHEAP_ERR_INVALID;
  }
  if (entry_of(heap, type) != NULL) {
    return GRHEAP_OK;
  }
  if (grheap_host_type_find(heap, view.name, view.version) != NULL) {
    return GRHEAP_ERR_INVALID;
  }
  if (heap->nhost_types == heap->host_types_cap) {
    size_t cap = heap->host_types_cap == 0 ? 8u : heap->host_types_cap * 2u;
    struct GRHEAP_HostEntry * grown = heap->allocator->malloc_fn(
        heap->allocator->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      return GRHEAP_ERR_OOM;
    }
    if (heap->nhost_types != 0) {
      memcpy(grown, heap->host_types, heap->nhost_types * sizeof *grown);
    }
    if (heap->host_types != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, heap->host_types);
    }
    heap->host_types = grown;
    heap->host_types_cap = cap;
  }
  heap->host_types[heap->nhost_types].type = type;
  heap->host_types[heap->nhost_types].view = view;
  heap->nhost_types++;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_host_type_hold(
    GRHEAP_Heap * heap, void (*release)(void * user), void * user) {
  if (heap == NULL || release == NULL || !grheap_usable(heap) || heap->busy) {
    return GRHEAP_ERR_INVALID;
  }
  if (heap->nhost_holds == heap->host_holds_cap) {
    size_t cap = heap->host_holds_cap == 0 ? 4u : heap->host_holds_cap * 2u;
    struct GRHEAP_HostHold * grown = heap->allocator->malloc_fn(
        heap->allocator->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      return GRHEAP_ERR_OOM;
    }
    if (heap->nhost_holds != 0) {
      memcpy(grown, heap->host_holds, heap->nhost_holds * sizeof *grown);
    }
    if (heap->host_holds != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, heap->host_holds);
    }
    heap->host_holds = grown;
    heap->host_holds_cap = cap;
  }
  heap->host_holds[heap->nhost_holds].release = release;
  heap->host_holds[heap->nhost_holds].user = user;
  heap->nhost_holds++;
  return GRHEAP_OK;
}

void grheap_host_free(GRHEAP_Heap * heap) {
  /* Last in, first out, and only now: every finalizer has run, so nothing
   * reads a type any more. A release may not call back into the heap. */
  while (heap->nhost_holds > 0) {
    struct GRHEAP_HostHold h = heap->host_holds[--heap->nhost_holds];
    h.release(h.user);
  }
  if (heap->host_holds != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->host_holds);
  }
  heap->host_holds = NULL;
  heap->host_holds_cap = 0;
  if (heap->host_types != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->host_types);
  }
  heap->host_types = NULL;
  heap->nhost_types = 0;
  heap->host_types_cap = 0;
}

/* ---- fitting a heap type to a host type ------------------------------- */

/** Whether `heap_type` is one ::GRHEAP_HOST_INSTANCE_TYPE makes for `view`. */
static bool heap_type_fits(
    const GRHEAP_Type * heap_type, const GRCORE_HostType * view) {
  if (heap_type == NULL || !grheap_type_valid(heap_type) ||
      heap_type->trace != grheap_host_instance_trace ||
      grheap_type_snapshot(heap_type) != grheap_host_instance_snapshot ||
      grheap_type_restore(heap_type) != grheap_host_instance_restore ||
      grheap_type_weak_range(heap_type) != grheap_host_instance_weak_range) {
    return false;
  }
  bool finalizable = finalizer_of(view) != NULL;
  if ((heap_type->destroy == grheap_host_instance_destroy) != finalizable ||
      (!finalizable && heap_type->destroy != NULL)) {
    return false;
  }
  const GRHEAP_WeakSpec * w = grheap_type_weak(heap_type);
  if (weak_count(view) == 0) {
    return w == NULL;
  }
  return w != NULL && w->kind == GRHEAP_WEAK_RANGE && w->encoded;
}

/* ---- making one ------------------------------------------------------- */

GRHEAP_Result grheap_host_instance_alloc(GRHEAP_Heap * heap,
    const GRHEAP_Type * heap_type, const GRCORE_HostType * type,
    uint32_t engine_word, GRHEAP_HostInstance ** out_instance) {
  if (heap == NULL || type == NULL || out_instance == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const struct GRHEAP_HostEntry * e = entry_of(heap, type);
  if (e == NULL || !heap_type_fits(heap_type, &e->view)) {
    return GRHEAP_ERR_INVALID;
  }
  bool canary = heap->torture;
  size_t bytes = instance_bytes(&e->view, canary);
  void * payload = NULL;
  GRHEAP_Result r = grheap_alloc_sized(heap, heap_type, bytes, &payload);
  if (r != GRHEAP_OK) {
    return r;
  }
  /* Cells are zero-filled (alloc.c), so every slot is null and every raw
   * byte zero; the header and the canary are what is written here. */
  GRHEAP_HostInstance * inst = payload;
  inst->engine_word = engine_word;
  inst->engine_flags = 0;
  inst->heap_flags = canary ? GRHEAP_HOST_CANARY : 0u;
  inst->type = type;
  inst->slot_count = e->view.slot_count;
  inst->weak_count = (uint32_t)weak_count(&e->view);
  if (canary) {
    memset((unsigned char *)payload + bytes - GRHEAP_HOST_CANARY_BYTES,
        GRHEAP_HOST_CANARY_BYTE, GRHEAP_HOST_CANARY_BYTES);
  }
  *out_instance = inst;
  return GRHEAP_OK;
}

uint64_t * grheap_host_instance_slot(
    GRHEAP_HostInstance * instance, uint32_t index) {
  if (instance == NULL || instance->type == NULL ||
      index >= instance->slot_count) {
    return NULL;
  }
  uint32_t place = 0;
  if (grcore_host_type_slot_place(instance->type, index, &place) !=
      GRCORE_OK) {
    return NULL;
  }
  return &grheap_host_instance_words(instance)[place];
}

void * grheap_host_instance_bytes(GRHEAP_HostInstance * instance) {
  if (instance == NULL || instance->type == NULL) {
    return NULL;
  }
  return raw_of(instance);
}

/* ---- tracing ---------------------------------------------------------- */

static void torture_finding(GRHEAP_Heap * heap, const GRHEAP_HostInstance * inst,
    const char * what, size_t offset, uint64_t word) {
  if (heap->verify == GRHEAP_VERIFY_ABORT) {
    fprintf(stderr,
        "host-instance torture: %s: type \"%s\" version %u at %p, raw byte "
        "offset %zu: 0x%llx\n",
        what, inst->type->name, (unsigned)inst->type->version,
        (const void *)inst, offset, (unsigned long long)word);
    fflush(stderr);
    abort();
  }
}

/** The canary and the stray-word scan of one instance (torture only). */
static void torture_check(GRHEAP_Tracer * tracer, GRHEAP_HostInstance * inst) {
  GRHEAP_Heap * heap = tracer->heap;
  const unsigned char * raw = raw_of(inst);
  size_t raw_bytes = round8(inst->type->byte_count);
  const unsigned char * canary = raw + raw_bytes;
  for (size_t i = 0; i < GRHEAP_HOST_CANARY_BYTES; i++) {
    if (canary[i] != GRHEAP_HOST_CANARY_BYTE) {
      heap->stats.host_canary_violations++;
      torture_finding(heap, inst, "canary overwritten", raw_bytes + i,
          canary[i]);
      break;
    }
  }
  const GRHEAP_ValueCodec * codec = tracer->codec;
  for (size_t off = 0; off < raw_bytes; off += 8u) {
    uint64_t word;
    memcpy(&word, raw + off, sizeof word);
    uint64_t address = 0;
    if (word == 0 || codec == NULL || !grheap_decode_with(codec, word, &address) ||
        address == 0) {
      continue;
    }
    GRHEAP_Span * span = NULL;
    size_t index = 0;
    if (grheap_locate(heap, (uintptr_t)address, true, &span, &index)) {
      heap->stats.host_stray_words++;
      torture_finding(heap, inst, "a live reference in raw bytes", off, word);
    }
  }
}

void grheap_host_instance_trace(GRHEAP_Tracer * tracer, void * payload) {
  GRHEAP_HostInstance * inst = payload;
  /* The counts, not the type: an image's copy has no type until its restore
   * hook runs, and its slots are patched through this trace before then. */
  size_t strong = (size_t)inst->slot_count - inst->weak_count;
  for (size_t i = 0; i < strong; i++) {
    grheap_trace_word(tracer, &grheap_host_instance_words(inst)[i]);
  }
  if ((inst->heap_flags & GRHEAP_HOST_CANARY) != 0 && inst->type != NULL &&
      tracer->mode == GRHEAP_TRACE_MARK) {
    torture_check(tracer, inst);
  }
}

void grheap_host_instance_weak_range(const void * payload, size_t bytes,
    size_t * out_first_offset, size_t * out_count) {
  (void)bytes;
  const GRHEAP_HostInstance * inst = payload;
  *out_first_offset =
      HOST_HEADER_BYTES + 8u * ((size_t)inst->slot_count - inst->weak_count);
  *out_count = inst->weak_count;
}

/* ---- finalizing ------------------------------------------------------- */

void grheap_host_instance_destroy(void * payload) {
  GRHEAP_HostInstance * inst = payload;
  const GRCORE_HostType * type = inst->type;
  if (type == NULL) {
    /* A restore that was refused before it set the type, or one already
     * finalized: nothing to run. */
    return;
  }
  unsigned char * raw = raw_of(inst);
  /* Detach the bytes first: from here nothing reaches the instance through
   * its type or a slot. */
  inst->type = NULL;
  memset(grheap_host_instance_words(inst), 0, 8u * (size_t)inst->slot_count);
  GRCORE_HostFinalizeFn fin = finalizer_of(type);
  if (fin != NULL) {
    fin(type, raw, type->byte_count);
  }
}

/* ---- images ----------------------------------------------------------- */

/* The header's integers, then its type pointer as padding: the snapshot hook
 * clears the pointer and the restore hook sets it, so the image carries no
 * address and the layout is the same on every pointer width. Every byte after
 * the header is an 8-byte word: a value slot, a word of raw bytes (cleared in
 * an image; the host type's encode carries them), or the canary, a repeated
 * byte. */
static const GRHEAP_LayoutField host_header_fields[] = {
    {offsetof(GRHEAP_HostInstance, engine_word), 4, GRHEAP_FIELD_UINT},
    {offsetof(GRHEAP_HostInstance, engine_flags), 2, GRHEAP_FIELD_UINT},
    {offsetof(GRHEAP_HostInstance, heap_flags), 2, GRHEAP_FIELD_UINT},
    {offsetof(GRHEAP_HostInstance, slot_count), 4, GRHEAP_FIELD_UINT},
    {offsetof(GRHEAP_HostInstance, weak_count), 4, GRHEAP_FIELD_UINT},
    {offsetof(GRHEAP_HostInstance, type), GRHEAP_HOST_HEADER_BYTES - offsetof(GRHEAP_HostInstance, type),
        GRHEAP_FIELD_PAD}};
static const GRHEAP_LayoutField host_word_fields[] = {{0, 8, GRHEAP_FIELD_UINT}};
static const GRHEAP_Layout host_layout = {GRHEAP_HOST_HEADER_BYTES, host_header_fields,
    sizeof host_header_fields / sizeof host_header_fields[0], 8, host_word_fields, 1};

const GRHEAP_Layout * grheap_host_instance_layout(void) {
  return &host_layout;
}

static GRHEAP_Result write_u32(GRHEAP_ImageWriter * w, uint32_t v) {
  unsigned char b[4] = {(unsigned char)v, (unsigned char)(v >> 8),
      (unsigned char)(v >> 16), (unsigned char)(v >> 24)};
  return grheap_image_writer_write(w, b, sizeof b);
}

static GRHEAP_Result read_u32(GRHEAP_ImageReader * r, uint32_t * out) {
  unsigned char b[4];
  GRHEAP_Result res = grheap_image_reader_read(r, b, sizeof b);
  if (res == GRHEAP_OK) {
    *out = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
        (uint32_t)b[3] << 24;
  }
  return res;
}

static GRHEAP_Result from_core(GRCORE_Result r) {
  if (r == GRCORE_ERR_OOM) {
    return GRHEAP_ERR_OOM;
  }
  return r == GRCORE_ERR_CORRUPT ? GRHEAP_ERR_CORRUPT : GRHEAP_ERR_INVALID;
}

GRHEAP_Result grheap_host_instance_snapshot(
    GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer) {
  GRHEAP_HostInstance * inst = payload;
  const GRCORE_HostType * type = inst->type;
  GRHEAP_Heap * heap = grheap_heap_get(context);
  if (type == NULL || heap == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const struct GRHEAP_HostEntry * e = entry_of(heap, type);
  if (e == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const GRCORE_HostType * v = &e->view;
  GRHEAP_Result r = grheap_image_writer_string(writer, v->name);
  uint32_t counts[3] = {v->version, v->slot_count, v->byte_count};
  for (size_t i = 0; r == GRHEAP_OK && i < 3; i++) {
    r = write_u32(writer, counts[i]);
  }
  size_t weak = weak_count(v);
  if (r == GRHEAP_OK) {
    r = write_u32(writer, (uint32_t)weak);
  }
  for (size_t i = 0; r == GRHEAP_OK && i < weak; i++) {
    r = write_u32(writer, v->weak_slots[i]);
  }
  if (r != GRHEAP_OK) {
    return r;
  }
  unsigned char * raw = raw_of(inst);
  if (v->byte_count != 0) {
    if (v->encode == NULL) {
      /* Bytes with no encoding may name host addresses. */
      return GRHEAP_ERR_INVALID;
    }
    unsigned char small[256];
    unsigned char * buffer = small;
    size_t length = 0;
    GRCORE_Result cr = v->encode(type, raw, small, sizeof small, &length);
    if (cr == GRCORE_ERR_LIMIT) {
      if (length <= sizeof small) {
        return GRHEAP_ERR_INVALID;
      }
      buffer = heap->allocator->malloc_fn(heap->allocator->ctx, length);
      if (buffer == NULL) {
        return GRHEAP_ERR_OOM;
      }
      size_t again = 0;
      cr = v->encode(type, raw, buffer, length, &again);
      if (cr == GRCORE_OK && again != length) {
        cr = GRCORE_ERR_INVALID;
      }
    }
    if (cr != GRCORE_OK) {
      r = from_core(cr);
    } else if (length > UINT32_MAX) {
      r = GRHEAP_ERR_LIMIT;
    } else {
      r = write_u32(writer, (uint32_t)length);
      if (r == GRHEAP_OK && length != 0) {
        r = grheap_image_writer_write(writer, buffer, length);
      }
    }
    if (buffer != small) {
      heap->allocator->free_fn(heap->allocator->ctx, buffer);
    }
    if (r != GRHEAP_OK) {
      return r;
    }
  }
  /* The copy keeps no host pointer and no host bytes. */
  memset(raw, 0, round8(v->byte_count));
  inst->type = NULL;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_host_instance_restore(GRCORE_Context * context,
    void * payload, GRHEAP_ImageReader * reader, void * user) {
  (void)user;
  GRHEAP_HostInstance * inst = payload;
  GRHEAP_Heap * heap = grheap_heap_get(context);
  if (heap == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const char * name = NULL;
  GRHEAP_Result r = grheap_image_reader_string(reader, &name, NULL);
  uint32_t counts[4] = {0, 0, 0, 0};
  for (size_t i = 0; r == GRHEAP_OK && i < 4; i++) {
    r = read_u32(reader, &counts[i]);
  }
  if (r != GRHEAP_OK) {
    return r;
  }
  const GRCORE_HostType * type = grheap_host_type_find(heap, name, counts[0]);
  const struct GRHEAP_HostEntry * e = type != NULL ? entry_of(heap, type) : NULL;
  if (e == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const GRCORE_HostType * v = &e->view;
  size_t weak = weak_count(v);
  if (counts[1] != v->slot_count || counts[2] != v->byte_count ||
      counts[3] != weak || inst->slot_count != v->slot_count ||
      inst->weak_count != weak) {
    return GRHEAP_ERR_INVALID;
  }
  for (size_t i = 0; i < weak; i++) {
    uint32_t index = 0;
    r = read_u32(reader, &index);
    if (r != GRHEAP_OK) {
      return r;
    }
    if (index != v->weak_slots[i]) {
      return GRHEAP_ERR_INVALID;
    }
  }
  /* The object must be the size and the heap type an instance of this type
   * is made with, or its slots and finalizer would be read wrongly. */
  size_t size = 0;
  bool canary = (inst->heap_flags & GRHEAP_HOST_CANARY) != 0;
  if (grheap_size_of(heap, payload, &size) != GRHEAP_OK ||
      size != instance_bytes(v, canary) ||
      !heap_type_fits(grheap_type_of(heap, payload), v)) {
    return GRHEAP_ERR_INVALID;
  }
  unsigned char * raw =
      (unsigned char *)(void *)&grheap_host_instance_words(inst)[v->slot_count];
  if (v->byte_count != 0) {
    uint32_t length = 0;
    r = read_u32(reader, &length);
    if (r != GRHEAP_OK) {
      return r;
    }
    if (v->decode == NULL) {
      return GRHEAP_ERR_INVALID;
    }
    unsigned char * buffer = NULL;
    if (length != 0) {
      buffer = heap->allocator->malloc_fn(heap->allocator->ctx, length);
      if (buffer == NULL) {
        return GRHEAP_ERR_OOM;
      }
      r = grheap_image_reader_read(reader, buffer, length);
    }
    if (r == GRHEAP_OK) {
      memset(raw, 0, round8(v->byte_count));
      GRCORE_Result cr = v->decode(type, buffer, length, raw);
      if (cr != GRCORE_OK) {
        r = from_core(cr);
      }
    }
    if (buffer != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, buffer);
    }
    if (r != GRHEAP_OK) {
      return r;
    }
  }
  inst->type = type;
  return GRHEAP_OK;
}
