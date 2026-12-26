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
 * `gc_store`: the sanctioned pointer stores.
 *
 * In this mode, a stop-the-world non-moving full mark, a store needs no
 * barrier work, so each one writes and counts. They are real functions so that
 * a later mode with a barrier changes this file and no caller (AD-11). With
 * barrier-verify on, each also checks its holder and records the value in the
 * shadow table (verify.c).
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

/* heap_internal.h does not include store.h, and the definitions below take
 * their export attribute from the declarations there; without it they are
 * hidden by -fvisibility=hidden and the shared library lacks them while every
 * test, which links the archive, stays green. */
#include <ghoti.io/runtime-heap/store.h>

#include <string.h>

/* The safeguard (RH-9): a store of an object a deciding collection counted
 * dead is a native rooting defect. Only a deterministic heap under an
 * instrument records any, so the common case is one test of a zero count. */
static void check_stored(GRHEAP_Heap * heap, const void * holder, uint64_t word,
    bool encoded) {
  uint64_t address = word;
  if (encoded) {
    const GRHEAP_Type * type =
        holder != NULL && grheap_contains(heap, holder) ? grheap_type_of(heap, holder) : NULL;
    if (!grheap_decode_with(type != NULL ? grheap_type_codec(heap, type) : &heap->codec,
            word, &address)) {
      return;
    }
  }
  grheap_weakly_dead_check(heap, (const void *)(uintptr_t)address, "a barrier store");
}

GRHEAP_Result grheap_store(
    GRHEAP_Heap * heap, void * holder, void ** slot, void * value) {
  if (!grheap_usable(heap) || slot == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  grheap_inc_barrier(heap, holder, slot, 1, GRHEAP_PTR_SLOT_BYTES, true);
  if (heap->state.weak_mask != 0 && grheap_weak_slot_of(heap, holder, slot)) {
    /* A weak slot is kept masked while the poison arm is on (weak.h). */
    *slot = (void *)(uintptr_t)grheap_weak_flip(
        heap, (uint64_t)(uintptr_t)value, GRHEAP_PTR_SLOT_BYTES);
  } else {
    *slot = value;
  }
  if (heap->state.nweakly_dead != 0) {
    check_stored(heap, holder, (uint64_t)(uintptr_t)value, false);
  }
  grheap_inc_barrier(heap, holder, slot, 1, GRHEAP_PTR_SLOT_BYTES, false);
  heap->state.stats.stores++;
  /* The holder is for a barrier, which this mode does not have; verify checks
   * it, and records what was written. */
  if (heap->state.verify != GRHEAP_VERIFY_OFF) {
    grheap_verify_store(heap, holder, slot, 1, GRHEAP_PTR_SLOT_BYTES);
  }
  return GRHEAP_OK;
}

GRHEAP_Result grheap_store_range(GRHEAP_Heap * heap, void * holder,
    void ** dst, void * const * src, size_t count) {
  if (!grheap_usable(heap) || (count != 0 && (dst == NULL || src == NULL)) ||
      count > SIZE_MAX / sizeof(void *)) {
    return GRHEAP_ERR_INVALID;
  }
  if (count != 0) {
    grheap_inc_barrier(heap, holder, dst, count, GRHEAP_PTR_SLOT_BYTES, true);
    memmove(dst, src, count * sizeof(void *));
    for (size_t i = 0; heap->state.nweakly_dead != 0 && i < count; i++) {
      check_stored(heap, holder, (uint64_t)(uintptr_t)dst[i], false);
    }
    if (heap->state.weak_mask != 0) {
      for (size_t i = 0; i < count; i++) {
        if (grheap_weak_slot_of(heap, holder, dst + i)) {
          dst[i] = (void *)(uintptr_t)grheap_weak_flip(
              heap, (uint64_t)(uintptr_t)dst[i], GRHEAP_PTR_SLOT_BYTES);
        }
      }
    }
    grheap_inc_barrier(heap, holder, dst, count, GRHEAP_PTR_SLOT_BYTES, false);
  }
  heap->state.stats.stores += count;
  if (heap->state.verify != GRHEAP_VERIFY_OFF && count != 0) {
    grheap_verify_store(heap, holder, dst, count, GRHEAP_PTR_SLOT_BYTES);
  }
  return GRHEAP_OK;
}

GRHEAP_Result grheap_store_word(
    GRHEAP_Heap * heap, void * holder, uint64_t * slot, uint64_t value) {
  if (!grheap_usable(heap) || slot == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  grheap_inc_barrier(heap, holder, slot, 1, GRHEAP_WORD_SLOT_BYTES, true);
  uint64_t stored = value;
  if (heap->state.weak_mask != 0 && grheap_weak_slot_of(heap, holder, slot)) {
    stored = grheap_weak_flip(heap, value, GRHEAP_WORD_SLOT_BYTES);
  }
  /* A word slot is only pointer-aligned on a 32-bit target (i386 lays out a
   * uint64_t member at a multiple of four). */
  grheap_slot_write(slot, GRHEAP_WORD_SLOT_BYTES, stored);
  if (heap->state.nweakly_dead != 0) {
    check_stored(heap, holder, value, true);
  }
  grheap_inc_barrier(heap, holder, slot, 1, GRHEAP_WORD_SLOT_BYTES, false);
  heap->state.stats.stores++;
  if (heap->state.verify != GRHEAP_VERIFY_OFF) {
    grheap_verify_store(heap, holder, slot, 1, GRHEAP_WORD_SLOT_BYTES);
  }
  return GRHEAP_OK;
}

GRHEAP_Result grheap_clear_range(
    GRHEAP_Heap * heap, void * holder, void * first, size_t bytes) {
  if (!grheap_usable(heap) ||
      (bytes != 0 && (first == NULL || (uintptr_t)first % GRHEAP_SLOT_ALIGN != 0)) ||
      bytes % GRHEAP_SLOT_ALIGN != 0) {
    return GRHEAP_ERR_INVALID;
  }
  if (bytes == 0) {
    return GRHEAP_OK;
  }
  /* The range is walked as pointer-wide slots, the finest a slot of either
   * kind is laid out at: the barrier sees the values leaving (a snapshot
   * barrier shades them), so an edge the cleared slots held survives a cycle
   * that is marking, and verify forgets each one. */
  size_t count = bytes / GRHEAP_SLOT_ALIGN;
  grheap_inc_barrier(heap, holder, first, count, GRHEAP_PTR_SLOT_BYTES, true);
  memset(first, 0, bytes);
  grheap_inc_barrier(heap, holder, first, count, GRHEAP_PTR_SLOT_BYTES, false);
  heap->state.stats.stores += count;
  if (heap->state.verify != GRHEAP_VERIFY_OFF) {
    grheap_verify_store(heap, holder, first, count, GRHEAP_PTR_SLOT_BYTES);
  }
  return GRHEAP_OK;
}
