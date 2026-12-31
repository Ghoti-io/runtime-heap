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
 * Marking: from the roots to every reachable object, without recursion.
 *
 * Roots, in order: the registered root slots, the handles, the pinned
 * objects, then whatever the context's root sources report (precise slots,
 * decoded with the value codec, and conservative ranges). Marking uses an
 * explicit stack of payloads. The stack grows through the context's allocator,
 * and a collection must never fail, so when it cannot grow the push is dropped
 * and an overflow flag is set: the object stays marked, and after the stack
 * has drained every marked object is traced again until a whole pass finishes
 * with no overflow. Each overflow means an object was newly marked, so the
 * passes terminate; they are slow only when the allocator is failing.
 *
 * Precise slots are never guessed at. A word that decodes to anything other
 * than the exact start of a live payload is counted and skipped. Only a
 * conservative range accepts an interior pointer.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
/* A conservative scan reads whatever words a range covers, and a range over a
 * stack covers memory ASan has poisoned (redzones, dead frames). That is the
 * point of the scan, not an error in it. */
#define GRHEAP_NO_ASAN __attribute__((no_sanitize("address")))
#else
#define GRHEAP_NO_ASAN
#endif

bool grheap_decode_with(const GRHEAP_ValueCodec * c, uint64_t word, uint64_t * out) {
  if ((word & c->tag_mask) != c->tag_value) {
    return false;
  }
  *out = ((word & c->mask) >> c->shift) + c->base;
  return true;
}

uint64_t grheap_encode_with(
    const GRHEAP_ValueCodec * c, uint64_t old_word, uint64_t address) {
  uint64_t low = c->shift == 0 ? 0 : (UINT64_C(1) << c->shift) - 1u;
  uint64_t field = c->mask & ~low;
  return (old_word & ~field) | (((address - c->base) << c->shift) & field);
}

static void push(GRHEAP_Heap * heap, void * payload) {
  if (heap->mark_top == heap->mark_cap) {
    size_t cap = heap->mark_cap == 0 ? 256u : heap->mark_cap * 2u;
    void ** grown = NULL;
    if (cap > heap->mark_cap && cap <= SIZE_MAX / sizeof(void *)) {
      grown = heap->allocator->realloc_fn(
          heap->allocator->ctx, heap->mark_stack, cap * sizeof(void *));
    }
    if (grown == NULL) {
      heap->mark_overflow = true;
      return;
    }
    heap->mark_stack = grown;
    heap->mark_cap = cap;
  }
  heap->mark_stack[heap->mark_top++] = payload;
}

/* Marks one allocated cell and queues it for tracing, if it has anything to
 * trace. An already marked cell is left alone: that is what ends cycles. */
static void mark_cell(GRHEAP_Heap * heap, GRHEAP_Span * span, size_t index) {
  if (grheap_bit_get(span->mark, index)) {
    return;
  }
  grheap_bit_set(span->mark, index);
  void * payload = grheap_payload(span, index);
  if (heap->precise_phase && heap->state.nweakly_dead != 0) {
    grheap_weakly_dead_check(heap, payload, "a precise root");
  }
  if (grheap_header(payload)->type->trace != NULL) {
    push(heap, payload);
  }
  if (heap->mark_hook != NULL) {
    heap->mark_hook(heap->mark_hook_user, payload);
  }
}

/* A decoded address that must be exactly a live payload start. */
static void mark_precise(GRHEAP_Heap * heap, uint64_t address) {
  if (address == 0) {
    return;
  }
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(heap, (uintptr_t)address, true, &span, &index)) {
    heap->state.stats.invalid_pointers++;
    return;
  }
  mark_cell(heap, span, index);
}

static void trace_payload(GRHEAP_Heap * heap, void * payload) {
  const GRHEAP_Type * type = grheap_header(payload)->type;
  if (type->trace != NULL) {
    GRHEAP_Tracer tracer = {.heap = heap, .mode = GRHEAP_TRACE_MARK,
        .codec = grheap_type_codec(heap, type)};
    type->trace(&tracer, payload);
  }
}

static void drain(GRHEAP_Heap * heap) {
  while (heap->mark_top > 0) {
    trace_payload(heap, heap->mark_stack[--heap->mark_top]);
  }
}

/* Traces every marked object again. What it newly marks is pushed, or sets the
 * overflow flag again if the stack still cannot grow. */
static void rescan(GRHEAP_Heap * heap) {
  for (size_t i = 0; i < heap->nspans; i++) {
    GRHEAP_Span * s = heap->spans[i];
    size_t words = grheap_bit_words(s->bump);
    for (size_t w = 0; w < words; w++) {
      uint64_t bits = s->alloc[w] & s->mark[w];
      for (unsigned b = 0; bits != 0; b++, bits >>= 1) {
        if (bits & 1u) {
          trace_payload(heap, grheap_payload(s, w * 64u + b));
        }
      }
    }
  }
}

static void finish(GRHEAP_Heap * heap) {
  drain(heap);
  while (heap->mark_overflow) {
    heap->mark_overflow = false;
    rescan(heap);
    drain(heap);
  }
}

void grheap_mark_extra(GRHEAP_Heap * heap, GRHEAP_Span * span, size_t index) {
  mark_cell(heap, span, index);
  finish(heap);
}

/* FORGET mode: drops the shadow of a slot a dead object reports. A slot inside
 * the object's own cell was dropped with the cell's range already, so only the
 * slots outside it cost a lookup (a big store would otherwise be forgotten
 * twice). `payload` and `size` name the cell's payload. */
static void forget_slot(const GRHEAP_Tracer * tracer, const void * slot) {
  uintptr_t at = (uintptr_t)slot;
  uintptr_t first = (uintptr_t)tracer->payload;
  /* Only a pointer-aligned slot was dropped with the cell's range, which
   * probes every pointer-aligned address; one at another offset (a packed
   * payload) is not. */
  if (at % GRHEAP_SLOT_ALIGN == 0 && at >= first && at - first < tracer->size) {
    return;
  }
  grheap_shadow_set(tracer->heap, at, 0); /* zero removes it */
}

void grheap_trace_slot(GRHEAP_Tracer * tracer, void ** slot) {
  if (tracer == NULL || slot == NULL) {
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_STEP) {
    grheap_inc_visit(tracer, slot, false);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_DIGEST) {
    grheap_trace_digest(tracer, slot, false);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_VERIFY) {
    grheap_verify_slot(tracer, slot, GRHEAP_PTR_SLOT_BYTES);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_IMAGE) {
    grheap_image_trace(tracer, slot, false);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_SHADOW) {
    grheap_shadow_set(tracer->heap, (uintptr_t)slot, (uint64_t)(uintptr_t)*slot);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_FORGET) {
    forget_slot(tracer, slot);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_RETAIN) {
    grheap_retention_trace(tracer, slot, false);
    return;
  }
#ifdef GRHEAP_RELOCATE
  if (tracer->mode == GRHEAP_TRACE_RELOCATE) {
    grheap_reloc_slot(tracer, slot, false);
    return;
  }
#endif
  if (tracer->heap->state.weak_mask != 0) {
    grheap_weak_poison_check(
        tracer->heap, NULL, (uint64_t)(uintptr_t)*slot, GRHEAP_PTR_SLOT_BYTES);
  }
  mark_precise(tracer->heap, (uint64_t)(uintptr_t)*slot);
}

void grheap_trace_word(GRHEAP_Tracer * tracer, uint64_t * slot) {
  if (tracer == NULL || slot == NULL) {
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_STEP) {
    grheap_inc_visit(tracer, slot, true);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_DIGEST) {
    grheap_trace_digest(tracer, slot, true);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_VERIFY) {
    grheap_verify_slot(tracer, slot, GRHEAP_WORD_SLOT_BYTES);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_IMAGE) {
    grheap_image_trace(tracer, slot, true);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_SHADOW) {
    grheap_shadow_set(tracer->heap, (uintptr_t)slot, *slot);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_FORGET) {
    forget_slot(tracer, slot);
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_RETAIN) {
    grheap_retention_trace(tracer, slot, true);
    return;
  }
#ifdef GRHEAP_RELOCATE
  if (tracer->mode == GRHEAP_TRACE_RELOCATE) {
    grheap_reloc_slot(tracer, slot, true);
    return;
  }
#endif
  if (tracer->heap->state.weak_mask != 0) {
    grheap_weak_poison_check(
        tracer->heap, tracer->codec, *slot, GRHEAP_WORD_SLOT_BYTES);
  }
  uint64_t address;
  if (grheap_decode_with(tracer->codec, *slot, &address)) {
    mark_precise(tracer->heap, address);
  }
}

void grheap_trace_word_with(
    GRHEAP_Tracer * tracer, uint64_t * slot, const GRHEAP_ValueCodec * codec) {
  if (tracer == NULL || slot == NULL || !grcore_value_codec_valid(codec)) {
    return;
  }
  if (tracer->mode == GRHEAP_TRACE_MARK) {
    /* The hot path: no state to save, the word is decoded where it is. */
    uint64_t address;
    if (grheap_decode_with(codec, *slot, &address)) {
      mark_precise(tracer->heap, address);
    }
    return;
  }
  const GRHEAP_ValueCodec * saved = tracer->codec;
  bool saved_explicit = tracer->codec_explicit;
  tracer->codec = codec;
  tracer->codec_explicit = true;
  grheap_trace_word(tracer, slot);
  tracer->codec = saved;
  tracer->codec_explicit = saved_explicit;
}

static void visit_slot(void * user, uint64_t * slot) {
  GRHEAP_Heap * heap = user;
  uint64_t address;
  if (grheap_decode_with(grheap_root_codec(heap), *slot, &address)) {
    mark_precise(heap, address);
  }
}

/* A conservative word: anything inside an allocated cell counts, interior and
 * one-past-the-end included. In a non-moving heap marking is all the pinning
 * there is to do; a relocation build also records that the cell must stay. */
static void mark_conservative(GRHEAP_Heap * heap, uint64_t address) {
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(heap, (uintptr_t)address, false, &span, &index)) {
    return;
  }
  heap->state.stats.conservative_hits++;
#ifdef GRHEAP_RELOCATE
  grheap_reloc_stay(span, index);
#endif
  mark_cell(heap, span, index);
}

GRHEAP_NO_ASAN unsigned grheap_range_candidates(
    const GRCORE_ConservativeRange * range, uint64_t at, uint64_t out[2]) {
  unsigned n = 0;
  if (range->hi - at >= sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, (const void *)(uintptr_t)at, sizeof word);
    out[n++] = ((word & range->mask) >> range->shift) + range->base;
  }
  if (sizeof(void *) < sizeof(uint64_t)) {
    uintptr_t word;
    __builtin_memcpy(&word, (const void *)(uintptr_t)at, sizeof word);
    uint64_t address = (((uint64_t)word & range->mask) >> range->shift) + range->base;
    if (n == 0 || out[0] != address) {  /* one position names an object once */
      out[n++] = address;
    }
  }
  return n;
}

GRHEAP_NO_ASAN static void visit_range(
    void * user, const GRCORE_ConservativeRange * range) {
  GRHEAP_Heap * heap = user;
  if (range->shift >= 64u || range->hi <= range->lo) {
    return;
  }
  /* Every pointer-aligned position (a word in a frame is only four-aligned
   * on i386). */
  uint64_t lo, count;
  if (!grheap_range_words(range, &lo, &count)) {
    return;
  }
  for (uint64_t i = 0; i < count; i++) {
    uint64_t candidate[2];
    unsigned n = grheap_range_candidates(range, lo + i * GRHEAP_SLOT_ALIGN, candidate);
    for (unsigned k = 0; k < n; k++) {
      mark_conservative(heap, candidate[k]);
    }
  }
}

/* A pin group's object (pingroup.c). */
static bool mark_group_pin(void * payload, void * user) {
  GRHEAP_Heap * heap = user;
  GRHEAP_Span * s;
  size_t index;
  if (grheap_locate(heap, (uintptr_t)payload, true, &s, &index)) {
    mark_cell(heap, s, index);
  }
  return true;
}

void grheap_mark_pinned(GRHEAP_Heap * heap) {
  grheap_owners_each(heap, mark_group_pin, heap);
  for (size_t i = 0; i < heap->nspans; i++) {
    GRHEAP_Span * s = heap->spans[i];
    if (s->kind != GRHEAP_SPAN_BLOCK || s->npinned == 0) {
      continue;
    }
    for (size_t c = 0; c < s->ncells; c++) {
      if (s->pins[c] != 0) {
        mark_cell(heap, s, c);
      }
    }
  }
}

/* Marks from the heap's own roots and then the context's sources, reporting
 * slots and ranges as `visitor` asks: both in one walk for an ordinary
 * collection, slots alone for a deterministic one's precise phase. */
static void mark_roots(GRHEAP_Heap * heap, const GRCORE_RootVisitor * visitor) {
  heap->mark_top = 0;
  heap->mark_overflow = false;
#ifdef GRHEAP_RELOCATE
  if (heap->relocate) {
    for (size_t i = 0; i < heap->nspans; i++) {
      GRHEAP_Span * s = heap->spans[i];
      if (s->stay != NULL) {
        memset(s->stay, 0, grheap_bit_words(s->ncells) * sizeof(uint64_t));
      }
    }
  }
#endif

  for (size_t i = 0; i < heap->nroots; i++) {
    mark_precise(heap, (uint64_t)(uintptr_t)*heap->roots[i]);
  }
  finish(heap);

  for (struct GRHEAP_Handle * h = heap->handles; h != NULL; h = h->next) {
    mark_precise(heap, (uint64_t)(uintptr_t)h->object);
  }
  finish(heap);

  grheap_mark_pinned(heap);
  finish(heap);

  /* A restore between the heap's APPLY and its COMMIT holds what it made only
   * in its own list: another key's APPLY may allocate here and collect, and the
   * root slots that will name these objects are not written until COMMIT. */
  for (size_t i = 0, n = grheap_pending_count(heap); i < n; i++) {
    mark_precise(heap, (uint64_t)(uintptr_t)grheap_pending_object(heap, i));
  }
  finish(heap);

  grheap_roots_enumerate(heap, visitor);
  finish(heap);

  grheap_roots_enumerate_persistent(heap, visitor);
  finish(heap);
}

void grheap_mark(GRHEAP_Heap * heap) {
  /* One walk over the sources: a source may be costly to walk (a stack). */
  GRCORE_RootVisitor visitor = {heap, visit_slot, visit_range};
  mark_roots(heap, &visitor);
}

void grheap_mark_precise_roots(GRHEAP_Heap * heap) {
  /* A source skips a NULL member (roots.h), so this walk reports slots alone. */
  GRCORE_RootVisitor visitor = {heap, visit_slot, NULL};
  mark_roots(heap, &visitor);
}

void grheap_mark_conservative_roots(GRHEAP_Heap * heap) {
  GRCORE_RootVisitor visitor = {heap, NULL, visit_range};
  grheap_roots_enumerate(heap, &visitor);
  finish(heap);
}

void grheap_mark_stack_free(GRHEAP_Heap * heap) {
  if (heap->mark_stack != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->mark_stack);
  }
  heap->mark_stack = NULL;
  heap->mark_top = 0;
  heap->mark_cap = 0;
}
