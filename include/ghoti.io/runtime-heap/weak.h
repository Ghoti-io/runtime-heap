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
 * @file weak.h
 * @stability stable
 *
 * Reading weak slots, and the report of which slots of a weak array a
 * collection cleared.
 *
 * **A weak slot is read through the heap.** A weak cell's slot, a weak array's
 * element and an ephemeron's key and value are written with the `grheap_store`
 * family like any slot, but never loaded directly: a collector that marks
 * while the program runs may find the referent unmarked, and a reference
 * loaded from the slot and then stored into an object the marker has already
 * finished would be freed while reachable. The entries below return the
 * referent and, when a cycle needs it, keep it alive. A collection clears all
 * the dead slots of a cycle at once, so a read never sees a half-cleared
 * table.
 *
 * **A weak read is not a GC point**: it allocates nothing, collects nothing and
 * leaves every other reference where it was, so a raw reference held across it
 * stays valid. The entries are queries on the owner's side: any call from a
 * `trace`, `destroy` or `cleared` function is allowed.
 *
 * **The poison arm** (::grheap_options_set_weak_poison) makes a plain load
 * visible. With it on, the heap keeps every non-zero weak slot XORed with a
 * mask of its own in memory, which only these entries remove (and the
 * collector, image and relocation code, which know it). A direct load then
 * yields a word that is not a reference, and one stored into a traced slot is
 * reported when marking reaches it, as a violation (counted in
 * `verify_violations`, and fatal under ::GRHEAP_VERIFY_ABORT). Stores through
 * `grheap_store*` to a weak slot apply the mask themselves, so engine code is
 * the same with the arm on or off. A copy from one weak slot to another goes
 * through ::grheap_weak_read_word, never a block copy.
 *
 * Threads: owner only.
 */

#ifndef GHOTI_IO_GRHEAP_WEAK_H
#define GHOTI_IO_GRHEAP_WEAK_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/heap.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The referent of a weak slot, as a strong reference.
 *
 * `slot` must be a weak slot of `holder`'s type (a weak cell's target, an
 * element of a weak array, an ephemeron's key or value). When it is not, the
 * call is a verify violation and returns NULL. For a slot of a type whose
 * weak spec is `encoded` the word is decoded with the type's codec first.
 *
 * With the mark-step torture on and a snapshot cycle running, a live referent
 * is shaded, so the reference may be stored into a finished object.
 *
 * @param heap The heap.
 * @param holder The object containing `slot`; NULL finds it from the slot.
 * @param slot The weak slot.
 * @return The referent's payload; NULL when the slot is empty, was cleared or
 *   names a dead object, or holds an immediate (see ::grheap_weak_read_word).
 */
GRHEAP_API void * grheap_weak_read(
    GRHEAP_Heap * heap, const void * holder, const void * slot);

/**
 * @brief The word of a weak slot, in the form it was stored.
 *
 * As ::grheap_weak_read, but returns the stored word (the encoded value for an
 * `encoded` slot, an immediate included), for engine code that keeps values
 * as words. A slot that is empty, cleared or names a dead object reads 0.
 *
 * @param heap The heap.
 * @param holder The object containing `slot`; NULL finds it from the slot.
 * @param slot The weak slot.
 * @return The word, or 0.
 */
GRHEAP_API uint64_t grheap_weak_read_word(
    GRHEAP_Heap * heap, const void * holder, const uint64_t * slot);

/**
 * @brief Whether a weak slot holds a reference to `object`, without making a
 *   strong one.
 *
 * Nothing is kept alive: a compare that goes no further than a guard needs no
 * reference. `object` NULL asks whether the slot is empty or cleared.
 *
 * @param heap The heap.
 * @param slot The weak slot.
 * @param object The payload to compare with, or NULL.
 * @return true when they are the same.
 */
GRHEAP_API bool grheap_weak_equals(
    GRHEAP_Heap * heap, const void * slot, const void * object);

/**
 * @brief From a weak array's, weak range's or ephemeron table's `cleared`
 *   function: the next slot (or pair) the collection cleared.
 *
 * A weak array's, range's or ephemeron table's spec has `cleared(heap,
 * payload)` called once after a sweep that cleared any of its slots. The slots
 * are then found here, by index, in increasing order, from a cursor that
 * starts at 0; a range's indices count from the first slot its `weak_range`
 * names, and an ephemeron table's are pair indices, both of whose slots are
 * cleared. The report is
 * kept in memory made with the object, so a collection allocates nothing to
 * make it; the slots are already zero, and the report is gone when `cleared`
 * returns. Valid only for the object whose `cleared` is running.
 *
 * @code
 * static void table_cleared(GRHEAP_Heap * heap, void * payload) {
 *   size_t cursor = 0, index;
 *   while (grheap_weak_cleared_next(heap, payload, &cursor, &index)) {
 *     unlink_entry(payload, index);
 *   }
 * }
 * @endcode
 *
 * @param heap The heap.
 * @param payload The array passed to `cleared`.
 * @param cursor The position to look from; updated.
 * @param out_index Receives the index of a cleared slot.
 * @return true with an index, or false when there are no more (or the call is
 *   not from that array's `cleared`).
 */
GRHEAP_API bool grheap_weak_cleared_next(const GRHEAP_Heap * heap,
    const void * payload, size_t * cursor, size_t * out_index);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_WEAK_H */
