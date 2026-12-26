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
 * Collection: when it runs, and what a run does.
 *
 * Stop-the-world and non-moving: mark everything reachable, sweep the rest.
 * It runs on `grheap_collect` and `grheap_reclaim`, in the allocation path when the bytes allocated
 * since the last collection reach the threshold (and then again, once, if a
 * block or mapping cannot be had), and in the key's ACT poll handler when the
 * poll says the context is over its memory budget and asks to reclaim, so a
 * budget overage gets its collection before the verdict (AD-21).
 *
 * The heap is *busy* for the whole run: an allocation, a handle, a pin or a
 * second collection attempted from a `trace` or `destroy` function is refused
 * with ERR_INVALID rather than corrupting the walk.
 *
 * The order of a run (weak.c, id.c, verify.c, sweep.c):
 *
 *   verify walk -> mark roots -> ephemeron fixpoint -> clear weak slots
 *     -> drop dead IDs -> [relocate: a build made with RELOCATE=yes, when it
 *     is switched on] -> sweep (forget shadow, destroy, poison)
 *     -> `cleared` callbacks
 *
 * A deterministic heap (RH-9, ::GRHEAP_TRIGGER_ALLOCATED) runs two kinds.
 * A *deciding* one marks from the precise roots, runs the ephemeron fixpoint,
 * keeps a copy of those marks, then marks from the conservative ranges and
 * runs the fixpoint again by rescanning; weak targets are judged by the copy,
 * so what a conservative range alone reaches is kept in memory and counted
 * dead. Any other collection marks everything, holds every weak target of a
 * marked weak object as if strong, and clears nothing.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Copies every block's marks into its `precise` bits; false when the memory
 * cannot be had, and then the collection does not decide (it holds weak
 * targets instead, which is always safe). */
static bool keep_precise(GRHEAP_Heap * heap) {
  for (size_t i = 0; i < heap->nspans; i++) {
    GRHEAP_Span * s = heap->spans[i];
    if (s->kind != GRHEAP_SPAN_BLOCK) {
      continue;
    }
    size_t bytes = grheap_bit_words(s->ncells) * sizeof(uint64_t);
    s->precise = heap->allocator->malloc_fn(heap->allocator->ctx, bytes);
    if (s->precise == NULL) {
      return false;
    }
    memcpy(s->precise, s->mark, bytes);
  }
  return true;
}

static void drop_precise(GRHEAP_Heap * heap) {
  for (size_t i = 0; i < heap->nspans; i++) {
    GRHEAP_Span * s = heap->spans[i];
    if (s->kind == GRHEAP_SPAN_BLOCK && s->precise != NULL) {
      heap->allocator->free_fn(heap->allocator->ctx, s->precise);
      s->precise = NULL;
    }
  }
}

void grheap_collect_now(GRHEAP_Heap * heap, GRHEAP_CollectionReason reason) {
  grheap_collect_run(heap, true, reason);
}

/* The report's kind for a collection asked to decide or not. */
static GRHEAP_CollectionKind report_kind(const GRHEAP_Heap * heap, bool deciding) {
  if (!heap->deterministic) {
    return GRHEAP_COLLECTION_FULL;
  }
  return deciding ? GRHEAP_COLLECTION_DECIDING : GRHEAP_COLLECTION_HOLDING;
}

static uint64_t report_clock(const GRHEAP_Heap * heap) {
  return heap->clock != NULL ? heap->clock(heap->clock_user) : 0;
}

void grheap_collect_run(GRHEAP_Heap * heap, bool deciding, GRHEAP_CollectionReason reason) {
  grheap_inc_collected(heap);
  heap->busy++;
  /* RH-10: what a report needs is read only when one is set. */
  GRHEAP_CollectionReport report;
  uint64_t started = 0;
  uint64_t frees_before = 0;
  uint64_t cleared_before = 0;
  bool asked_to_decide = deciding;
  if (heap->report != NULL) {
    memset(&report, 0, sizeof report);
    report.size = sizeof report;
    report.phase = GRHEAP_COLLECTION_START;
    report.reason = reason;
    report.kind = report_kind(heap, deciding);
    report.sequence = heap->state.stats.collections + 1;
    report.live_objects_before = heap->state.stats.live_objects;
    report.live_bytes_before = heap->state.stats.live_bytes;
    report.mapped_bytes_before = heap->state.stats.mapped_bytes;
    frees_before = heap->state.stats.frees;
    cleared_before = heap->state.stats.weak_cleared + heap->state.stats.ephemerons_cleared;
    heap->report(&report, heap->report_user);
    /* The duration is the collection's, not the report functions'. */
    started = report_clock(heap);
  }
  if (heap->state.verify != GRHEAP_VERIFY_OFF && !heap->shadow_lost) {
    (void)grheap_verify_walk(heap);
  } else if (heap->state.verify != GRHEAP_VERIFY_OFF) {
    heap->state.stats.verify_skipped++; /* the instrument is off, and says so */
  }
  if (!heap->deterministic) {
    grheap_mark(heap);
    grheap_weak_process(heap);
  } else {
    /* Precise roots first: what they reach is what a program can observe,
     * and a weakly dead object reached again is the safeguard's defect. */
    heap->precise_phase = true;
    grheap_mark_precise_roots(heap);
    heap->precise_phase = false;
    if (deciding) {
      grheap_weak_fixpoint(heap);
      deciding = keep_precise(heap);
      if (!deciding) {
        drop_precise(heap);
      }
    }
    grheap_mark_conservative_roots(heap);
    if (deciding) {
      heap->deciding_split = true;
      grheap_weak_fixpoint_scan(heap);
      grheap_weak_process(heap);
      heap->deciding_split = false;
      drop_precise(heap);
      heap->state.stats.deciding_collections++;
      heap->since_decide = 0;
    } else {
      grheap_weak_hold_all(heap);
      grheap_weak_drop_unmarked(heap);
    }
    grheap_weakly_dead_prune(heap);
  }
  grheap_ids_drop_dead(heap);
#ifdef GRHEAP_RELOCATE
  if (heap->relocate) {
    grheap_reloc_run(heap);
  }
#endif
  grheap_sweep(heap);
  grheap_mark_stack_free(heap);
  heap->busy--;

  heap->state.stats.collections++;
  heap->since_collect = 0;
  /* A heap that is mostly live must not be collected on every allocation. */
  heap->next_threshold = heap->state.stats.live_bytes > heap->threshold
      ? heap->state.stats.live_bytes
      : heap->threshold;

  /* After the sweep, with the heap busy again: the weak cells that lost a
   * target are told. They are live, and the free lists are not touched. */
  grheap_weak_run_cleared(heap);

  if (heap->report != NULL) {
    report.phase = GRHEAP_COLLECTION_END;
    report.kind = report_kind(heap, deciding);
    if (heap->deterministic && asked_to_decide && !deciding) {
      report.kind = GRHEAP_COLLECTION_HOLDING_NO_MEMORY;
    }
    report.live_objects_after = heap->state.stats.live_objects;
    report.live_bytes_after = heap->state.stats.live_bytes;
    report.mapped_bytes_after = heap->state.stats.mapped_bytes;
    report.objects_freed = heap->state.stats.frees - frees_before;
    report.weak_cleared =
        heap->state.stats.weak_cleared + heap->state.stats.ephemerons_cleared - cleared_before;
    uint64_t ended = report_clock(heap);
    report.duration_ns = ended > started ? ended - started : 0;
    heap->busy++;
    heap->report(&report, heap->report_user);
    heap->busy--;
  }
}

/* ---- The safeguard (RH-9) ---------------------------------------------- */

void grheap_weakly_dead_add(GRHEAP_Heap * heap, void * payload) {
  for (size_t i = 0; i < heap->state.nweakly_dead; i++) {
    if (heap->weakly_dead[i] == payload) {
      return;
    }
  }
  if (heap->state.nweakly_dead == heap->weakly_dead_cap) {
    size_t cap = heap->weakly_dead_cap == 0 ? 16u : heap->weakly_dead_cap * 2u;
    void ** grown = cap > SIZE_MAX / sizeof *grown
        ? NULL
        : heap->allocator->malloc_fn(heap->allocator->ctx, cap * sizeof *grown);
    if (grown == NULL) {
      heap->weakly_dead_lost = true; /* it checks less, and says so */
      return;
    }
    if (heap->state.nweakly_dead != 0) {
      memcpy(grown, heap->weakly_dead, heap->state.nweakly_dead * sizeof *grown);
    }
    heap->allocator->free_fn(heap->allocator->ctx, heap->weakly_dead);
    heap->weakly_dead = grown;
    heap->weakly_dead_cap = cap;
  }
  heap->weakly_dead[heap->state.nweakly_dead++] = payload;
}

void grheap_weakly_dead_check(
    GRHEAP_Heap * heap, const void * payload, const char * how) {
  for (size_t i = 0; i < heap->state.nweakly_dead; i++) {
    if (heap->weakly_dead[i] != payload) {
      continue;
    }
    heap->state.stats.rooting_defects++;
    /* Reported once: it is no longer weakly dead, it is reachable. */
    heap->weakly_dead[i] = heap->weakly_dead[--heap->state.nweakly_dead];
    if (heap->state.verify == GRHEAP_VERIFY_ABORT) {
      fprintf(stderr,
          "runtime-heap: native rooting defect: object %p, counted dead by a "
          "deciding collection while only a conservative range held it, was "
          "reached again by %s. A native kept it across an allocation without "
          "a handle or a precise root.\n",
          payload, how);
      abort();
    }
    return;
  }
}

void grheap_weakly_dead_prune(GRHEAP_Heap * heap) {
  size_t kept = 0;
  for (size_t i = 0; i < heap->state.nweakly_dead; i++) {
    GRHEAP_Span * s;
    size_t index;
    void * payload = heap->weakly_dead[i];
    /* Unmarked now means the sweep frees it: it can never be reached again. */
    if (grheap_locate(heap, (uintptr_t)payload, true, &s, &index) &&
        grheap_bit_get(s->mark, index)) {
      heap->weakly_dead[kept++] = payload;
    }
  }
  heap->state.nweakly_dead = kept;
}

void grheap_weakly_dead_free(GRHEAP_Heap * heap) {
  heap->allocator->free_fn(heap->allocator->ctx, heap->weakly_dead);
  heap->weakly_dead = NULL;
  heap->state.nweakly_dead = 0;
  heap->weakly_dead_cap = 0;
}

GRHEAP_Result grheap_collect(GRHEAP_Heap * heap) {
  if (!grheap_usable(heap) || heap->busy != 0) {
    return GRHEAP_ERR_INVALID;
  }
  if (heap->mode == GRHEAP_MODE_ARENA) {
    return GRHEAP_OK;
  }
  grheap_collect_now(heap, GRHEAP_COLLECTION_EXPLICIT);
  return GRHEAP_OK;
}

GRHEAP_Result grheap_reclaim(GRHEAP_Heap * heap) {
  if (!grheap_usable(heap) || heap->busy != 0) {
    return GRHEAP_ERR_INVALID;
  }
  if (heap->mode == GRHEAP_MODE_ARENA) {
    return GRHEAP_OK;
  }
  /* Never a deciding point: a refusal's timing is the budget's or the host's
   * (RH-9), as a poll's is (heap_poll). */
  grheap_collect_run(heap, !heap->deterministic, GRHEAP_COLLECTION_RECLAIM);
  return GRHEAP_OK;
}
