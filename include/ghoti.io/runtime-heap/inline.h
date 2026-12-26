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
 * @file inline.h
 * @stability stable
 *
 * Inline forms of the two heap operations an interpreter does most: reading an
 * object's type, and storing a word into a root slot.
 *
 * The checked forms (::grheap_type_of, ::grheap_store_word) look the object up
 * in the heap and check the calling thread on every call. These do neither, so
 * each states what its caller must already know. A caller that cannot say so
 * uses the checked form.
 *
 * The heap keeps the decision about its barrier: ::grheap_store_root_word asks
 * the heap's own state (::grheap_barrier_needed) and goes to the checked store
 * whenever an instrument or a marking cycle has to see the write, so a later
 * collection mode changes this header and no caller.
 *
 * Every heap begins with a ::GRHEAP_InlineState. Only these functions read it;
 * its fields are not for a caller, and a consumer is built against the version
 * it runs with.
 *
 * Threads: owner only, as everything in the heap.
 */

#ifndef GHOTI_IO_GRHEAP_INLINE_H
#define GHOTI_IO_GRHEAP_INLINE_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/heap.h>
#include <ghoti.io/runtime-heap/options.h>
#include <ghoti.io/runtime-heap/store.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The first member of every heap: what the inline forms read. */
typedef struct GRHEAP_InlineState {
  GRHEAP_Stats stats;         ///< The heap's statistics (::grheap_stats).
  uint64_t weak_mask;         ///< Non-zero while weak slots are poisoned.
  size_t nweakly_dead;        ///< Objects a deciding collection counted dead and a range kept.
  struct GRHEAP_Incremental * inc; ///< The marking cycle's state, or NULL.
  GRHEAP_Verify verify;       ///< Barrier-verify mode.
  bool torture;               ///< Collect at every GC point.
} GRHEAP_InlineState;

/** @brief The inline state of a heap. @param heap A heap, not NULL. */
static inline GRHEAP_InlineState * grheap_inline_state(GRHEAP_Heap * heap) {
  return (GRHEAP_InlineState *)(void *)heap;
}

/**
 * @brief Whether a store has to go through the checked entries: barrier-verify,
 *   the weak poison arm, the safeguard of a deterministic heap or a marking
 *   cycle's state wants to see it.
 *
 * @param heap A heap, not NULL.
 */
static inline bool grheap_barrier_needed(GRHEAP_Heap * heap) {
  const GRHEAP_InlineState * state = grheap_inline_state(heap);
  return state->verify != GRHEAP_VERIFY_OFF || state->weak_mask != 0 || state->nweakly_dead != 0 ||
      state->inc != NULL;
}

/**
 * @brief Whether any instrument is on, torture included: a caller that reads
 *   types inline takes the checked read while one is, so that a stale reference
 *   is caught there.
 *
 * @param heap A heap, not NULL.
 */
static inline bool grheap_instrumented(GRHEAP_Heap * heap) {
  return grheap_inline_state(heap)->torture || grheap_barrier_needed(heap);
}

/**
 * @brief The type of a live object, read from its header.
 *
 * The same as ::grheap_type_of for a pointer that is one. For anything else
 * (NULL, an interior or foreign address, a freed object) the read is undefined
 * behaviour: there is no search and no check.
 *
 * @param object The payload start of a live object of a heap, not NULL.
 */
static inline const GRHEAP_Type * grheap_live_type(const void * object) {
  return *(const GRHEAP_Type * const *)(const void *)((const unsigned char *)object - GRHEAP_HEADER_BYTES);
}

/**
 * @brief Stores a word into a root slot: a slot a root source reports or a
 *   registered one, never a slot inside a heap object.
 *
 * As ::grheap_store_word with a NULL holder, which it calls whenever
 * ::grheap_barrier_needed says so; otherwise the slot is written and the store
 * counted here.
 *
 * @param heap The heap, not NULL, on its owner thread.
 * @param slot The slot, not NULL.
 * @param value The word, in the heap's value encoding.
 */
static inline void grheap_store_root_word(GRHEAP_Heap * heap, uint64_t * slot, uint64_t value) {
  if (grheap_barrier_needed(heap)) {
    (void)grheap_store_word(heap, NULL, slot, value);
    return;
  }
  *slot = value;
  grheap_inline_state(heap)->stats.stores++;
}

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_INLINE_H */
