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
 * Weak cells and ephemerons.
 *
 * A type with a `weak` spec (type.h) has one weak slot or one key and value
 * slot, which its `trace` function does not report. The heap keeps a registry
 * of such objects, appended to at allocation (in an array grown *before* the
 * cell is taken, so an allocation that fails changes nothing), and handles
 * them between marking and sweeping, so that a collection runs:
 *
 *   mark -> ephemeron fixpoint -> clear weak slots -> drop dead cells and IDs
 *        -> sweep -> `cleared` callbacks
 *
 * The fixpoint marks the value of every live ephemeron whose key is marked
 * (each pair of an ephemeron table is an ephemeron of its own here),
 * which can mark another ephemeron's key, so it repeats until a pass marks
 * nothing. Only then is a weak slot judged: a weak cell must never see a
 * target that an ephemeron value was about to keep. A slot that is cleared is
 * stored as zero, and its object is flagged *pending*, which is the callback
 * queue: it lives in the registry entry, so the collector allocates nothing.
 * The callbacks run after the sweep, with the heap busy, so they only ever see
 * live cells and cannot disturb the free lists.
 *
 * Arena mode never collects, so nothing here ever runs for an arena.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

/* The definitions take their export attribute from the declarations. */
#include <ghoti.io/runtime-heap/weak.h>

#include <stdlib.h>
#include <string.h>

/* How a weak slot reads. */
typedef enum {
  REF_NULL,      ///< Empty.
  REF_IMMEDIATE, ///< An encoded word that is not a pointer.
  REF_INVALID,   ///< Not the start of a live payload.
  REF_LIVE       ///< The start of a live payload.
} RefState;

static uint64_t load(
    const GRHEAP_WeakSpec * spec, const unsigned char * payload, size_t offset) {
  return grheap_slot_load(payload + offset, grheap_weak_slot_bytes(spec));
}

static RefState classify(const GRHEAP_Heap * heap, const GRHEAP_WeakSpec * spec,
    const unsigned char * payload, size_t offset, GRHEAP_Span ** out_span,
    size_t * out_index) {
  uint64_t address =
      grheap_weak_flip(heap, load(spec, payload, offset), grheap_weak_slot_bytes(spec));
  /* An encoded weak slot is decoded by the codec of the object's own type. */
  if (spec->encoded &&
      !grheap_decode_with(
          grheap_type_codec(heap, grheap_header((void *)(uintptr_t)payload)->type),
          address, &address)) {
    return REF_IMMEDIATE;
  }
  if (address == 0) {
    return REF_NULL;
  }
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(heap, (uintptr_t)address, true, out_span, out_index)) {
    return REF_INVALID;
  }
  return REF_LIVE;
}

static bool marked(const GRHEAP_Heap * heap, const void * payload) {
  GRHEAP_Span * s;
  size_t i;
  return grheap_locate(heap, (uintptr_t)payload, true, &s, &i) &&
      grheap_bit_get(s->mark, i);
}

/* Whether a weak target counts as live. In a deciding collection of a
 * deterministic heap that is what the precise roots alone reached (RH-9): an
 * object only a conservative range kept is counted dead, and recorded for the
 * safeguard when an instrument is on. */
static bool weak_live(GRHEAP_Heap * heap, GRHEAP_Span * s, size_t i) {
  if (!heap->deciding_split || s->precise == NULL) {
    return grheap_bit_get(s->mark, i);
  }
  if (grheap_bit_get(s->precise, i)) {
    return true;
  }
  if (grheap_bit_get(s->mark, i) &&
      (heap->state.verify != GRHEAP_VERIFY_OFF || heap->state.torture ||
       heap->mark_torture != GRHEAP_MARK_TORTURE_OFF)) {
    grheap_weakly_dead_add(heap, grheap_payload(s, i));
  }
  return false;
}

/* Stores zero in a slot the collector is clearing, and tells the shadow. */
static void clear_slot(GRHEAP_Heap * heap, const GRHEAP_WeakSpec * spec,
    unsigned char * payload, size_t offset) {
  memset(payload + offset, 0, grheap_weak_slot_bytes(spec));
  if (heap->state.verify != GRHEAP_VERIFY_OFF) {
    grheap_shadow_set(heap, (uintptr_t)(payload + offset), 0);
  }
}

size_t grheap_weak_array_count(const GRHEAP_WeakSpec * w, size_t bytes) {
  return bytes >= w->target_offset
      ? (bytes - w->target_offset) / grheap_weak_slot_bytes(w) : 0;
}

bool grheap_weak_run(const GRHEAP_Type * type, const void * payload,
    size_t bytes, size_t * out_first, size_t * out_count) {
  const GRHEAP_WeakSpec * w = grheap_type_weak(type);
  size_t width = grheap_weak_slot_bytes(w);
  *out_first = 0;
  *out_count = 0;
  if (w->kind == GRHEAP_WEAK_ARRAY || w->kind == GRHEAP_EPHEMERON_TABLE) {
    *out_first = w->target_offset;
    *out_count = w->kind == GRHEAP_WEAK_ARRAY
        ? grheap_weak_array_count(w, bytes)
        : 2u * grheap_weak_pairs(w, bytes);
    return true;
  }
  GRHEAP_WeakRangeFn range = grheap_type_weak_range(type);
  if (w->kind != GRHEAP_WEAK_RANGE || range == NULL) {
    return false;
  }
  size_t first = 0;
  size_t count = 0;
  range(payload, bytes, &first, &count);
  if (count == 0) {
    return true;
  }
  if (first % GRHEAP_SLOT_ALIGN != 0 || first > bytes ||
      count > (bytes - first) / width) {
    return false;
  }
  *out_first = first;
  *out_count = count;
  return true;
}

size_t grheap_weak_report_slots(const GRHEAP_WeakSpec * w, size_t bytes) {
  if (w->kind == GRHEAP_WEAK_ARRAY) {
    return grheap_weak_array_count(w, bytes);
  }
  if (w->kind == GRHEAP_EPHEMERON_TABLE) {
    return grheap_weak_pairs(w, bytes);
  }
  return w->kind == GRHEAP_WEAK_RANGE ? bytes / grheap_weak_slot_bytes(w) : 0;
}

bool grheap_weak_spec_fits(const GRHEAP_Type * type, size_t bytes) {
  const GRHEAP_WeakSpec * w = grheap_type_weak(type);
  if (w == NULL) {
    return true;
  }
  if (w->kind == GRHEAP_WEAK_RANGE) {
    /* Where the slots are is the object's to say, once it is written. */
    return grheap_type_weak_range(type) != NULL;
  }
  if (w->kind == GRHEAP_WEAK_ARRAY) {
    /* The slots run from the offset to the end of the payload, so the tail
     * must be whole slots: the count has no other source. */
    return w->target_offset % GRHEAP_SLOT_ALIGN == 0 &&
        w->target_offset <= bytes &&
        (bytes - w->target_offset) % grheap_weak_slot_bytes(w) == 0;
  }
  if (w->kind == GRHEAP_EPHEMERON_TABLE) {
    /* Whole pairs, for the same reason. */
    return w->target_offset % GRHEAP_SLOT_ALIGN == 0 &&
        w->target_offset <= bytes &&
        (bytes - w->target_offset) % (2u * grheap_weak_slot_bytes(w)) == 0;
  }
  size_t offsets[2];
  size_t n;
  if (w->kind == GRHEAP_WEAK_CELL) {
    offsets[0] = w->target_offset;
    n = 1;
  } else if (w->kind == GRHEAP_EPHEMERON) {
    offsets[0] = w->key_offset;
    offsets[1] = w->value_offset;
    n = 2;
    if (w->key_offset == w->value_offset) {
      return false;
    }
  } else {
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    if (offsets[i] % GRHEAP_SLOT_ALIGN != 0 || offsets[i] > bytes ||
        bytes - offsets[i] < grheap_weak_slot_bytes(w)) {
      return false;
    }
  }
  return true;
}

void grheap_weak_each_slot(const GRHEAP_Type * type, void * payload,
    size_t bytes, void (*fn)(void * user, const void * slot, size_t slot_bytes),
    void * user) {
  const GRHEAP_WeakSpec * w = grheap_type_weak(type);
  unsigned char * p = payload;
  size_t width = grheap_weak_slot_bytes(w);
  if (grheap_weak_has_run(w)) {
    size_t first;
    size_t n;
    (void)grheap_weak_run(type, payload, bytes, &first, &n);
    for (size_t i = 0; i < n; i++) {
      fn(user, p + first + i * width, width);
    }
  } else if (w->kind == GRHEAP_WEAK_CELL) {
    fn(user, p + w->target_offset, width);
  } else {
    fn(user, p + w->key_offset, width);
    fn(user, p + w->value_offset, width);
  }
}

bool grheap_weak_reserve(GRHEAP_Heap * heap, const GRHEAP_Type * type,
    size_t bytes, GRHEAP_WeakRoom * room) {
  room->grown = NULL;
  room->cap = 0;
  room->bits = NULL;
  const GRHEAP_WeakSpec * w = grheap_type_weak(type);
  if (w != NULL && grheap_weak_has_run(w)) {
    /* The report of which slots were cleared is kept in bits made now, with
     * the object, so that clearing a slot during a collection allocates
     * nothing. */
    size_t words = (grheap_weak_report_slots(w, bytes) + 63u) / 64u;
    if (words != 0) {
      room->bits = heap->allocator->calloc_fn(
          heap->allocator->ctx, words, sizeof *room->bits);
      if (room->bits == NULL) {
        return false;
      }
    }
  }
  if (heap->nweak < heap->weak_cap) {
    return true;
  }
  size_t cap = heap->weak_cap == 0 ? 16u : heap->weak_cap * 2u;
  if (cap > SIZE_MAX / sizeof(GRHEAP_WeakEntry)) {
    grheap_weak_release(heap, room);
    return false;
  }
  room->grown = heap->allocator->malloc_fn(
      heap->allocator->ctx, cap * sizeof *room->grown);
  room->cap = cap;
  if (room->grown == NULL) {
    grheap_weak_release(heap, room);
    return false;
  }
  return true;
}

void grheap_weak_release(GRHEAP_Heap * heap, GRHEAP_WeakRoom * room) {
  if (room->grown != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, room->grown);
    room->grown = NULL;
  }
  if (room->bits != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, room->bits);
    room->bits = NULL;
  }
}

void grheap_weak_register(
    GRHEAP_Heap * heap, void * payload, GRHEAP_WeakRoom * room) {
  if (room->grown != NULL) {
    /* The entries are copied now, not when the room was made: a collection in
     * between may have compacted them. */
    if (heap->weak != NULL) {
      memcpy(room->grown, heap->weak, heap->nweak * sizeof *room->grown);
      grheap_table_replaced(heap, heap->weak);
    }
    heap->weak = room->grown;
    heap->weak_cap = room->cap;
    room->grown = NULL;
  }
  heap->weak[heap->nweak].object = payload;
  heap->weak[heap->nweak].pending = false;
  heap->weak[heap->nweak].cleared_bits = room->bits;
  room->bits = NULL;
  heap->nweak++;
}

/* Whether a key keeps its ephemeron's value alive right now. */
static bool key_holds(GRHEAP_Heap * heap, const GRHEAP_WeakSpec * spec,
    const unsigned char * payload, size_t key_offset) {
  GRHEAP_Span * s;
  size_t i;
  switch (classify(heap, spec, payload, key_offset, &s, &i)) {
    case REF_IMMEDIATE:
      return true; /* an integer key never dies */
    case REF_LIVE:
      return weak_live(heap, s, i);
    default:
      return false;
  }
}

/* The fixpoint by rescanning: each pass looks at every registered entry, and
 * it passes until one marks nothing. Correct always, but a chain registered in
 * the opposite order to its links resolves one link per pass, which is
 * quadratic in the chain. It is what runs when the indexed version below
 * cannot get its memory. */
static void fixpoint_scan(GRHEAP_Heap * heap) {
  bool changed;
  do {
    changed = false;
    for (size_t e = 0; e < heap->nweak; e++) {
      unsigned char * payload = heap->weak[e].object;
      const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
      size_t pairs = grheap_weak_pairs(spec, grheap_header(payload)->size);
      if (pairs == 0 || !marked(heap, payload)) {
        continue;
      }
      for (size_t k = 0; k < pairs; k++) {
        if (!key_holds(heap, spec, payload, grheap_weak_pair_key(spec, k))) {
          continue;
        }
        GRHEAP_Span * s;
        size_t i;
        if (classify(heap, spec, payload, grheap_weak_pair_value(spec, k), &s,
                &i) == REF_LIVE &&
            !grheap_bit_get(s->mark, i)) {
          grheap_mark_extra(heap, s, i);
          changed = true;
        }
      }
    }
  } while (changed);
}

/* The fixpoint by what marking reaches. The unit is a pair: a single
 * ephemeron is one, and an ephemeron table has one per pair. A pair's value is
 * marked when its owner is marked and its key holds, so a pair becomes ready
 * at exactly two events: its key being marked, or its owner being marked. Two
 * tables sorted by address say which pairs a newly marked cell is the key of,
 * and which entry it owns; the marker reports every cell it newly marks
 * through `mark_hook`, which only queues what has become ready. Each pair is
 * queued once, so the work is the pairs times log, plus the log of the pairs
 * for each cell the fixpoint itself marks. */
typedef struct {
  uintptr_t address;
  uint32_t entry;
  uint32_t pair;
} Link;

typedef struct {
  uint32_t entry;
  uint32_t pair;
} Unit;

typedef struct {
  GRHEAP_Heap * heap;
  Link * keys;         ///< Pairs with a live key, by the key's address.
  size_t nkeys;
  Link * owners;       ///< Every entry with pairs, by its own address.
  size_t nowners;
  Unit * queue;        ///< Ready pairs, each at most once.
  size_t head;
  size_t tail;
  uint32_t * base;     ///< Per registry entry: its first pair's unit.
  unsigned char * queued; ///< Per unit.
} Fix;

static int link_order(const void * a, const void * b) {
  const Link * x = a;
  const Link * y = b;
  if (x->address != y->address) {
    return x->address < y->address ? -1 : 1;
  }
  if (x->entry != y->entry) {
    return x->entry < y->entry ? -1 : 1;
  }
  return (x->pair > y->pair) - (x->pair < y->pair);
}

static size_t first_at(const Link * links, size_t n, uintptr_t address) {
  size_t lo = 0;
  size_t hi = n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (links[mid].address < address) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

/* Queues pair `k` of entry `e` if it is ready now. */
static void consider(Fix * f, uint32_t e, uint32_t k) {
  size_t unit = (size_t)f->base[e] + k;
  if (f->queued[unit]) {
    return;
  }
  unsigned char * payload = f->heap->weak[e].object;
  const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
  if (marked(f->heap, payload) &&
      key_holds(f->heap, spec, payload, grheap_weak_pair_key(spec, k))) {
    f->queued[unit] = 1;
    f->queue[f->tail++] = (Unit){e, k};
  }
}

/* Considers every pair of entry `e`. */
static void consider_all(Fix * f, uint32_t e) {
  unsigned char * payload = f->heap->weak[e].object;
  const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
  size_t pairs = grheap_weak_pairs(spec, grheap_header(payload)->size);
  for (size_t k = 0; k < pairs; k++) {
    consider(f, e, (uint32_t)k);
  }
}

static void fix_on_mark(void * user, void * payload) {
  Fix * f = user;
  uintptr_t address = (uintptr_t)payload;
  for (size_t i = first_at(f->keys, f->nkeys, address);
      i < f->nkeys && f->keys[i].address == address; i++) {
    consider(f, f->keys[i].entry, f->keys[i].pair);
  }
  size_t o = first_at(f->owners, f->nowners, address);
  if (o < f->nowners && f->owners[o].address == address) {
    consider_all(f, f->owners[o].entry);
  }
}

/* False, with nothing marked and the hook off, if the tables cannot be had. */
static bool fixpoint_indexed(GRHEAP_Heap * heap) {
  size_t units = 0;
  size_t entries = 0;
  if (heap->nweak > UINT32_MAX) {
    return false;
  }
  for (size_t e = 0; e < heap->nweak; e++) {
    unsigned char * payload = heap->weak[e].object;
    size_t pairs = grheap_weak_pairs(
        grheap_type_weak(grheap_header(payload)->type), grheap_header(payload)->size);
    if (pairs > UINT32_MAX - units) {
      return false;
    }
    units += pairs;
    entries += pairs != 0;
  }
  if (units == 0) {
    return true;
  }
  /* keys: up to `units` links; owners: `entries` links; queue: `units`
   * units; base: one per registry entry; queued: one byte per unit. */
  size_t per_unit = sizeof(Link) + sizeof(Unit) + 1u;
  if (units > SIZE_MAX / 4u / (per_unit + sizeof(Link)) ||
      heap->nweak > SIZE_MAX / 4u / sizeof(uint32_t)) {
    return false;
  }
  size_t bytes = units * per_unit + entries * sizeof(Link) +
      heap->nweak * sizeof(uint32_t);
  unsigned char * block = heap->allocator->malloc_fn(heap->allocator->ctx, bytes);
  if (block == NULL) {
    return false;
  }
  Fix f = {.heap = heap};
  /* One block, carved by byte offsets so that each part is only ever read as
   * its own type. The Links come first (pointer-aligned, a multiple of it in
   * size), then the 4-byte arrays, then the bytes. */
  f.keys = (Link *)(void *)block;
  f.owners = (Link *)(void *)(block + units * sizeof(Link));
  unsigned char * after = block + (units + entries) * sizeof(Link);
  f.queue = (Unit *)(void *)after;
  f.base = (uint32_t *)(void *)(after + units * sizeof(Unit));
  f.queued = after + units * sizeof(Unit) + heap->nweak * sizeof(uint32_t);
  memset(f.queued, 0, units);
  uint32_t next = 0;
  for (size_t e = 0; e < heap->nweak; e++) {
    unsigned char * payload = heap->weak[e].object;
    const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
    size_t pairs = grheap_weak_pairs(spec, grheap_header(payload)->size);
    f.base[e] = next;
    next += (uint32_t)pairs;
    if (pairs == 0) {
      continue;
    }
    f.owners[f.nowners++] = (Link){(uintptr_t)payload, (uint32_t)e, 0};
    for (size_t k = 0; k < pairs; k++) {
      GRHEAP_Span * s;
      size_t i;
      if (classify(heap, spec, payload, grheap_weak_pair_key(spec, k), &s, &i) ==
          REF_LIVE) {
        f.keys[f.nkeys++] =
            (Link){(uintptr_t)grheap_payload(s, i), (uint32_t)e, (uint32_t)k};
      }
    }
  }
  qsort(f.keys, f.nkeys, sizeof(Link), link_order);
  qsort(f.owners, f.nowners, sizeof(Link), link_order);

  heap->mark_hook = fix_on_mark;
  heap->mark_hook_user = &f;
  for (size_t o = 0; o < f.nowners; o++) {
    consider_all(&f, f.owners[o].entry);
  }
  while (f.head < f.tail) {
    Unit u = f.queue[f.head++];
    unsigned char * payload = heap->weak[u.entry].object;
    const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
    GRHEAP_Span * s;
    size_t i;
    if (classify(heap, spec, payload, grheap_weak_pair_value(spec, u.pair), &s,
            &i) == REF_LIVE &&
        !grheap_bit_get(s->mark, i)) {
      grheap_mark_extra(heap, s, i);
    }
  }
  heap->mark_hook = NULL;
  heap->mark_hook_user = NULL;
  heap->allocator->free_fn(heap->allocator->ctx, block);
  return true;
}

static void fixpoint(GRHEAP_Heap * heap) {
  if (!fixpoint_indexed(heap)) {
    fixpoint_scan(heap);
  }
}

void grheap_weak_fixpoint_scan(GRHEAP_Heap * heap) {
  if (heap->nweak != 0) {
    fixpoint_scan(heap);
  }
}

/* A non-deciding collection of a deterministic heap (RH-9): every weak target
 * of a marked weak object is marked as if the slot were strong, and what that
 * marks may be weak objects in turn, so it runs to a fixpoint. Nothing is
 * cleared. */
typedef struct {
  GRHEAP_Heap * heap;
  const GRHEAP_WeakSpec * spec;
  unsigned char * payload;
  bool changed;
} HoldAll;

static void hold_slot(void * user, const void * slot, size_t slot_bytes) {
  (void)slot_bytes;
  HoldAll * h = user;
  GRHEAP_Span * s;
  size_t i;
  size_t offset = (size_t)((const unsigned char *)slot - h->payload);
  if (classify(h->heap, h->spec, h->payload, offset, &s, &i) == REF_LIVE &&
      !grheap_bit_get(s->mark, i)) {
    grheap_mark_extra(h->heap, s, i);
    h->changed = true;
  }
}

void grheap_weak_hold_all(GRHEAP_Heap * heap) {
  HoldAll h = {heap, NULL, NULL, false};
  do {
    h.changed = false;
    for (size_t e = 0; e < heap->nweak; e++) {
      unsigned char * payload = heap->weak[e].object;
      if (!marked(heap, payload)) {
        continue;
      }
      const GRHEAP_Type * type = grheap_header(payload)->type;
      h.spec = grheap_type_weak(type);
      h.payload = payload;
      grheap_weak_each_slot(type, payload, grheap_header(payload)->size, hold_slot, &h);
    }
  } while (h.changed);
}

void grheap_weak_fixpoint(GRHEAP_Heap * heap) {
  if (heap->nweak != 0) {
    fixpoint(heap);
  }
}

static void clear_weak_cell(GRHEAP_Heap * heap, GRHEAP_WeakEntry * entry,
    const GRHEAP_WeakSpec * spec, unsigned char * payload) {
  GRHEAP_Span * s;
  size_t i;
  switch (classify(heap, spec, payload, spec->target_offset, &s, &i)) {
    case REF_LIVE:
      if (weak_live(heap, s, i)) {
        return;
      }
      break;
    case REF_INVALID:
      heap->state.stats.invalid_pointers++;
      break;
    default:
      return;
  }
  clear_slot(heap, spec, payload, spec->target_offset);
  entry->pending = true;
  heap->state.stats.weak_cleared++;
}

/* Clears every slot of a weak array or range whose referent is dead, and
 * records which in the bits made with the object. Nothing is allocated. */
static void clear_weak_run(GRHEAP_Heap * heap, GRHEAP_WeakEntry * entry,
    const GRHEAP_WeakSpec * spec, unsigned char * payload) {
  size_t first;
  size_t n;
  (void)grheap_weak_run(grheap_header(payload)->type, payload,
      grheap_header(payload)->size, &first, &n);
  for (size_t i = 0; i < n; i++) {
    size_t offset = first + i * grheap_weak_slot_bytes(spec);
    GRHEAP_Span * s;
    size_t index;
    switch (classify(heap, spec, payload, offset, &s, &index)) {
      case REF_LIVE:
        if (weak_live(heap, s, index)) {
          continue;
        }
        break;
      case REF_INVALID:
        heap->state.stats.invalid_pointers++;
        break;
      default:
        continue;
    }
    clear_slot(heap, spec, payload, offset);
    entry->cleared_bits[i / 64u] |= UINT64_C(1) << (i % 64u);
    entry->pending = true;
    heap->state.stats.weak_cleared++;
  }
}

/* Clears one pair (a single ephemeron, or one pair of a table) as its key and
 * value read now. Returns whether a slot was cleared. */
static bool clear_pair(GRHEAP_Heap * heap, const GRHEAP_WeakSpec * spec,
    unsigned char * payload, size_t key_offset, size_t value_offset) {
  GRHEAP_Span * ks;
  size_t ki;
  RefState key = classify(heap, spec, payload, key_offset, &ks, &ki);
  bool holds = key == REF_IMMEDIATE || (key == REF_LIVE && weak_live(heap, ks, ki));
  bool cleared = false;

  if (key == REF_INVALID) {
    heap->state.stats.invalid_pointers++;
  }
  if (!holds) {
    if (key != REF_NULL) {
      clear_slot(heap, spec, payload, key_offset);
      cleared = true;
    }
  }
  GRHEAP_Span * vs;
  size_t vi;
  RefState value = classify(heap, spec, payload, value_offset, &vs, &vi);
  if (!holds) {
    /* Whatever the value is, nothing keeps it for this entry any more. */
    if (value != REF_NULL) {
      if (value == REF_INVALID) {
        heap->state.stats.invalid_pointers++;
      }
      clear_slot(heap, spec, payload, value_offset);
      cleared = true;
    }
  } else if (value == REF_INVALID) {
    heap->state.stats.invalid_pointers++;
    clear_slot(heap, spec, payload, value_offset);
    cleared = true;
  }
  if (cleared) {
    heap->state.stats.ephemerons_cleared++;
  }
  return cleared;
}

static void clear_ephemeron(GRHEAP_Heap * heap, GRHEAP_WeakEntry * entry,
    const GRHEAP_WeakSpec * spec, unsigned char * payload) {
  if (clear_pair(heap, spec, payload, spec->key_offset, spec->value_offset)) {
    entry->pending = true;
  }
}

/* Clears each pair of an ephemeron table as a single ephemeron is cleared, and
 * records which in the bits made with the object. Nothing is allocated. */
static void clear_ephemeron_table(GRHEAP_Heap * heap, GRHEAP_WeakEntry * entry,
    const GRHEAP_WeakSpec * spec, unsigned char * payload) {
  size_t pairs = grheap_weak_pairs(spec, grheap_header(payload)->size);
  for (size_t k = 0; k < pairs; k++) {
    if (clear_pair(heap, spec, payload, grheap_weak_pair_key(spec, k),
            grheap_weak_pair_value(spec, k))) {
      entry->cleared_bits[k / 64u] |= UINT64_C(1) << (k % 64u);
      entry->pending = true;
    }
  }
}

void grheap_weak_process(GRHEAP_Heap * heap) {
  if (heap->nweak == 0) {
    return;
  }
  fixpoint(heap);
  size_t kept = 0;
  for (size_t e = 0; e < heap->nweak; e++) {
    GRHEAP_WeakEntry entry = heap->weak[e];
    if (!marked(heap, entry.object)) {
      /* the cell is dead: dropped, with no callback */
      if (entry.cleared_bits != NULL) {
        heap->allocator->free_fn(heap->allocator->ctx, entry.cleared_bits);
      }
      continue;
    }
    unsigned char * payload = entry.object;
    const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
    if (grheap_weak_is_run(spec)) {
      clear_weak_run(heap, &entry, spec, payload);
    } else if (spec->kind == GRHEAP_EPHEMERON_TABLE) {
      clear_ephemeron_table(heap, &entry, spec, payload);
    } else if (spec->kind == GRHEAP_WEAK_CELL) {
      clear_weak_cell(heap, &entry, spec, payload);
    } else {
      clear_ephemeron(heap, &entry, spec, payload);
    }
    heap->weak[kept++] = entry;
  }
  heap->nweak = kept;
}

void grheap_weak_run_cleared(GRHEAP_Heap * heap) {
  heap->busy++;
  for (size_t e = 0; e < heap->nweak; e++) {
    if (!heap->weak[e].pending) {
      continue;
    }
    heap->weak[e].pending = false;
    void * payload = heap->weak[e].object;
    const GRHEAP_WeakSpec * spec = grheap_type_weak(grheap_header(payload)->type);
    heap->report_payload = payload;
    heap->report_bits = heap->weak[e].cleared_bits;
    if (spec->cleared != NULL) {
      spec->cleared(heap, payload);
    }
    heap->report_payload = NULL;
    heap->report_bits = NULL;
    if (heap->weak[e].cleared_bits != NULL) {
      /* The report is over: the bits are for the next collection. */
      size_t words = (grheap_weak_report_slots(spec, grheap_header(payload)->size) + 63u) / 64u;
      memset(heap->weak[e].cleared_bits, 0, words * sizeof(uint64_t));
    }
  }
  heap->busy--;
}

#ifdef GRHEAP_RELOCATE
/* A moving collection: every registered cell is at its new address. (The slots
 * inside the payloads are rewritten with the other precise slots.) */
void grheap_weak_relocate(GRHEAP_Heap * heap) {
#ifndef GRHEAP_PLANT_RELOC_WEAK_STALE
  for (size_t e = 0; e < heap->nweak; e++) {
    heap->weak[e].object = grheap_reloc_forward(heap, heap->weak[e].object);
  }
#else
  (void)heap;
#endif
}
#endif

void grheap_weak_free(GRHEAP_Heap * heap) {
  for (size_t e = 0; e < heap->nweak; e++) {
    if (heap->weak[e].cleared_bits != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, heap->weak[e].cleared_bits);
    }
  }
  if (heap->weak != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->weak);
  }
  heap->weak = NULL;
  heap->nweak = 0;
  heap->weak_cap = 0;
}

void grheap_weak_drop_unmarked(GRHEAP_Heap * heap) {
  size_t kept = 0;
  for (size_t e = 0; e < heap->nweak; e++) {
    GRHEAP_Span * s;
    size_t i;
    if (grheap_locate(heap, (uintptr_t)heap->weak[e].object, true, &s, &i) &&
        grheap_bit_get(s->mark, i)) {
      heap->weak[kept++] = heap->weak[e];
    } else if (heap->weak[e].cleared_bits != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, heap->weak[e].cleared_bits);
    }
  }
  heap->nweak = kept;
}

bool grheap_weak_cleared_next(const GRHEAP_Heap * heap, const void * payload,
    size_t * cursor, size_t * out_index) {
  /* Valid only for the object whose report is running: the registry entry's
   * bits are handed over by grheap_weak_run_cleared, so there is no search. */
  if (heap == NULL || payload == NULL || cursor == NULL || out_index == NULL ||
      heap->report_payload != payload || heap->report_bits == NULL) {
    return false;
  }
  const GRHEAP_Header * header = grheap_header((void *)(uintptr_t)payload);
  const GRHEAP_WeakSpec * spec = grheap_type_weak(header->type);
  if (spec == NULL || !grheap_weak_has_run(spec)) {
    return false;
  }
  size_t first;
  size_t n;
  (void)grheap_weak_run(header->type, payload, header->size, &first, &n);
  if (spec->kind == GRHEAP_EPHEMERON_TABLE) {
    n /= 2u; /* the report is by pair */
  }
  for (size_t i = *cursor; i < n; i++) {
    if ((heap->report_bits[i / 64u] >> (i % 64u)) & 1u) {
      *out_index = i;
      *cursor = i + 1u;
      return true;
    }
  }
  *cursor = n;
  return false;
}
