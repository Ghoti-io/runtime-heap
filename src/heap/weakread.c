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
 * Weak reads (E-2) and the poison arm (V-4).
 *
 * Every read of a weak slot is a call here, so that a collector that marks
 * while the program runs can keep a referent alive, and so that a slot read
 * any other way can be told apart: with the arm on, the heap keeps each weak
 * slot's non-zero word XORed with a mask of its own, which only this file, the
 * collector and the image and relocation code remove.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

#include <ghoti.io/runtime-heap/weak.h>

#include <string.h>

uint64_t grheap_weak_mask_for(const GRHEAP_Heap * heap) {
  /* The low bit makes a masked pointer unaligned, so never a payload; the top
   * bit of each width takes it out of a 64-bit user address space (a 32-bit
   * one has no such bit, and the low bit is what keeps it from being read as
   * an object there); the heap's own address varies the rest. */
  uint64_t h = (uint64_t)(uintptr_t)heap * UINT64_C(0x9E3779B97F4A7C15);
  return (h << 8) | UINT64_C(0x8000000080000001);
}

/* Whether the byte offset names a weak slot of the spec within `bytes`. */
static bool offset_is_weak(const GRHEAP_Type * type, const GRHEAP_WeakSpec * w,
    const void * payload, size_t bytes, size_t offset) {
  switch (w->kind) {
    case GRHEAP_WEAK_CELL:
      return offset == w->target_offset;
    case GRHEAP_EPHEMERON:
      return offset == w->key_offset || offset == w->value_offset;
    case GRHEAP_WEAK_ARRAY:
    case GRHEAP_WEAK_RANGE:
    case GRHEAP_EPHEMERON_TABLE: {
      size_t first;
      size_t n;
      (void)grheap_weak_run(type, payload, bytes, &first, &n);
      return offset >= first &&
          (offset - first) % grheap_weak_slot_bytes(w) == 0 &&
          (offset - first) / grheap_weak_slot_bytes(w) < n;
    }
  }
  return false;
}

bool grheap_weak_slot_of(
    const GRHEAP_Heap * heap, const void * holder, const void * slot) {
  uintptr_t payload;
  uintptr_t end;
  if (holder == NULL || !grheap_object_containing(
          heap, (uintptr_t)holder, &payload, &end) ||
      payload != (uintptr_t)holder) {
    return false;
  }
  const GRHEAP_Header * header = grheap_header((void *)payload);
  const GRHEAP_WeakSpec * w = grheap_type_weak(header->type);
  uintptr_t at = (uintptr_t)slot;
  return w != NULL && at >= payload && at - payload < header->size &&
      offset_is_weak(header->type, w, (const void *)payload, (size_t)header->size, at - payload);
}

void grheap_weak_poison_check(GRHEAP_Heap * heap,
    const GRHEAP_ValueCodec * codec, uint64_t word, size_t slot_bytes) {
  if (word == 0) {
    return;
  }
  uint64_t address = grheap_weak_flip(heap, word, slot_bytes);
  if (codec != NULL && !grheap_decode_with(codec, address, &address)) {
    return;
  }
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address == address &&
      grheap_locate(heap, (uintptr_t)address, true, &span, &index)) {
    grheap_verify_report(heap, NULL, grheap_payload(span, index),
        "a weak slot was loaded without grheap_weak_read and stored", 0, 0,
        word);
  }
}

typedef enum { WR_EMPTY, WR_IMMEDIATE, WR_DEAD, WR_LIVE } ReadState;

/* Resolves a weak slot. `*out_word` is the stored word with the mask off;
 * `*out_referent` the live payload for WR_LIVE. NULL for a slot that is not a
 * weak slot of its holder, after reporting it. */
static bool resolve(GRHEAP_Heap * heap, const void * holder, const void * slot,
    ReadState * out_state, uint64_t * out_word, void ** out_referent) {
  if (!grheap_usable(heap) || slot == NULL) {
    return false;
  }
  if (holder == NULL) {
    uintptr_t payload;
    uintptr_t end;
    if (!grheap_object_containing(heap, (uintptr_t)slot, &payload, &end)) {
      grheap_verify_report(heap, NULL, NULL,
          "a weak read of a slot that is in no heap object", (uintptr_t)slot, 0, 0);
      return false;
    }
    holder = (const void *)payload;
  }
  /* The hot path: with verify and the poison arm off, nothing is checking the
   * caller's holder and it is taken as the payload it must be. With either on,
   * it and the slot are checked, as the stores check theirs. */
  bool checked = heap->state.verify != GRHEAP_VERIFY_OFF || heap->state.weak_mask != 0;
  if (checked && !grheap_weak_slot_of(heap, holder, slot)) {
    grheap_verify_report(heap, NULL, holder,
        "a weak read of a slot that is not a weak slot of its holder",
        (uintptr_t)slot, 0, 0);
    return false;
  }
  const GRHEAP_Type * type = grheap_header((void *)(uintptr_t)holder)->type;
  const GRHEAP_WeakSpec * w = grheap_type_weak(type);
  size_t width = grheap_weak_slot_bytes(w);
  uint64_t word = grheap_weak_flip(heap, grheap_slot_load(slot, width), width);
  *out_word = word;
  *out_referent = NULL;
  /* Before the decode: 0 is what clearing stores, and a codec whose references
   * carry a tag would take it for an immediate. */
  if (word == 0) {
    *out_state = WR_EMPTY;
    return true;
  }
  uint64_t address = word;
  if (w->encoded && !grheap_decode_with(grheap_type_codec(heap, type), word, &address)) {
    *out_state = WR_IMMEDIATE;
    return true;
  }
  if (address == 0) {
    *out_state = WR_EMPTY;
    return true;
  }
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(heap, (uintptr_t)address, true, &span, &index)) {
    *out_state = WR_DEAD;
    return true;
  }
  *out_state = WR_LIVE;
  *out_referent = grheap_payload(span, index);
  return true;
}

void * grheap_weak_read(
    GRHEAP_Heap * heap, const void * holder, const void * slot) {
  ReadState state;
  uint64_t word;
  void * referent;
  if (!resolve(heap, holder, slot, &state, &word, &referent) ||
      state != WR_LIVE) {
    return NULL;
  }
  grheap_inc_weak_kept(heap, referent);
  return referent;
}

uint64_t grheap_weak_read_word(
    GRHEAP_Heap * heap, const void * holder, const uint64_t * slot) {
  ReadState state;
  uint64_t word;
  void * referent;
  if (!resolve(heap, holder, slot, &state, &word, &referent)) {
    return 0;
  }
  if (state == WR_LIVE) {
    grheap_inc_weak_kept(heap, referent);
    return word;
  }
  return state == WR_IMMEDIATE ? word : 0;
}

bool grheap_weak_equals(
    GRHEAP_Heap * heap, const void * slot, const void * object) {
  ReadState state;
  uint64_t word;
  void * referent;
  if (!resolve(heap, NULL, slot, &state, &word, &referent)) {
    return false;
  }
  if (object == NULL) {
    return state == WR_EMPTY || state == WR_DEAD;
  }
  return state == WR_LIVE && referent == object;
}
