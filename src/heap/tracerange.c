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
 * The ranged trace of a type (`trace_range`): the comparison with `trace`
 * that barrier-verify makes at every walk, and ::grheap_trace_range_check.
 *
 * A tracer in DIGEST mode counts each slot reported at a payload offset in
 * its range and sums a mix of the offset, whether the slot is an encoded
 * word, and the codec it is decoded with. The sum does not depend on the
 * order of reporting, which a ranged trace is free to change; a slot reported
 * twice (a sum, not an exclusive or), missed, or reported with another codec
 * changes it.
 */

#include "heap_internal.h"

static uint64_t mix(uint64_t z) {
  z += UINT64_C(0x9e3779b97f4a7c15);
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

void grheap_trace_digest(GRHEAP_Tracer * tracer, const void * slot, bool encoded) {
  uintptr_t at = (uintptr_t)slot;
  uintptr_t base = (uintptr_t)tracer->payload;
  if (at < base) {
    return; /* a buffer the object owns lies in no range */
  }
  uintptr_t offset = at - base;
  if (offset < tracer->range_first || offset > tracer->range_last) {
    return;
  }
  uint64_t codec = encoded ? (uint64_t)(uintptr_t)tracer->codec : 0;
  tracer->digest += mix(((uint64_t)offset << 1) | (encoded ? 1u : 0u)) ^ mix(codec);
}

static uint64_t digest_of(GRHEAP_Heap * heap, void * payload, size_t first,
    size_t last, bool ranged) {
  const GRHEAP_Type * type = grheap_header(payload)->type;
  /* `trace` is filtered to the range; `trace_range` is not, so a slot it
   * reports outside the range is counted against it. */
  GRHEAP_Tracer tracer = {.heap = heap, .mode = GRHEAP_TRACE_DIGEST,
      .payload = payload, .codec = grheap_type_codec(heap, type),
      .range_first = ranged ? 0 : first, .range_last = ranged ? SIZE_MAX : last};
  heap->busy++;
  if (ranged) {
    grheap_type_trace_range(type)(&tracer, payload, first, last);
  } else {
    type->trace(&tracer, payload);
  }
  heap->busy--;
  return tracer.digest;
}

bool grheap_trace_range_agrees(GRHEAP_Heap * heap, void * payload,
    size_t first, size_t last, uint64_t * out_trace, uint64_t * out_range) {
  *out_trace = digest_of(heap, payload, first, last, false);
  *out_range = digest_of(heap, payload, first, last, true);
  return *out_trace == *out_range;
}

GRHEAP_Result grheap_trace_range_check(
    GRHEAP_Heap * heap, void * object, uint64_t * out_mismatches) {
  if (!grheap_usable(heap) || out_mismatches == NULL || heap->busy != 0 ||
      !grheap_contains(heap, object)) {
    return GRHEAP_ERR_INVALID;
  }
  *out_mismatches = 0;
  const GRHEAP_Type * type = grheap_header(object)->type;
  size_t bytes = grheap_header(object)->size;
  if (grheap_type_trace_range(type) == NULL || bytes == 0) {
    return GRHEAP_OK;
  }
  uint64_t a;
  uint64_t b;
  uint64_t found = 0;
  /* The whole payload: a ranged trace that stops early, or repeats a slot. */
  found += !grheap_trace_range_agrees(heap, object, 0, bytes - 1, &a, &b);
  /* Every single byte, the finest partition: a slot reported where only some
   * other byte of it is in the range (an end excluded, a slot tested by its
   * second or last byte), or reported outside the range. */
  for (size_t at = 0; at < bytes; at++) {
    found += !grheap_trace_range_agrees(heap, object, at, at, &a, &b);
  }
  *out_mismatches = found;
  return GRHEAP_OK;
}
