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
 * Private declarations shared by the files under src/heap/: the heap, its
 * spans, the size classes and the helpers that locate an object by address.
 *
 * Layout (AD-11). An object is a 16-byte header `{type, payload size}`, the
 * payload, and at least one pad byte, rounded up to a 16-byte *cell*. The pad
 * byte is what makes a pointer one past the end of the payload land inside
 * the object's own cell and never on the next object. A payload starts 16
 * bytes into its cell, so it is 16-byte aligned.
 *
 * A *span* is one contiguous mapping from the context's page provider, kept in
 * an array sorted by base address so that an address resolves to its span by
 * binary search. There are two kinds. A BLOCK is cut into equal cells of one
 * size class and has an allocated-bit map and a mark-bit map, a free list
 * threaded through its free cells, and a bump index: cells at or above it have
 * never been touched and are still the zero pages the provider gave. An
 * oversized object is a BLOCK with a single cell, so lookup, marking and
 * sweeping treat it like any other. An ARENA chunk is bump allocated, with
 * objects of any size one after another; a bit per 16 bytes marks where each
 * object's cell starts.
 */

#ifndef GHOTI_IO_GRHEAP_SRC_HEAP_HEAP_INTERNAL_H
#define GHOTI_IO_GRHEAP_SRC_HEAP_HEAP_INTERNAL_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/core.h>
#include <ghoti.io/runtime-heap/heap.h>
#include <ghoti.io/runtime-heap/inline.h>
#include <ghoti.io/runtime-heap/id.h>
#include <ghoti.io/runtime-heap/host.h>
#include <ghoti.io/runtime-heap/image.h>
#include <ghoti.io/runtime-heap/options.h>
#include <ghoti.io/runtime-heap/roots.h>
#include <ghoti.io/runtime-heap/store.h>
#include <ghoti.io/runtime-heap/type.h>

#include <ghoti.io/runtime-core/b/budget.h>
#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/key.h>
#include <ghoti.io/runtime-core/b/page.h>
#include <ghoti.io/runtime-core/b/poll.h>
#include <ghoti.io/runtime-core/b/roots.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#ifdef GRHEAP_RELOCATE
#include <ghoti.io/runtime-heap/relocate.h>
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <string.h>

/* ---- slots ------------------------------------------------------------- */

/* A slot is of one of two kinds, and its kind says its width: a raw pointer
 * (`void *`, reported with grheap_trace_slot) is pointer-wide, and an encoded
 * word (`uint64_t`, reported with grheap_trace_word) is eight bytes on every
 * target. On a 64-bit target the two are the same width; on a 32-bit one they
 * are not, and every place that reads, writes, shadows or walks slots takes
 * the width from the kind. A slot of either kind is at least pointer-aligned:
 * a `uint64_t` member of a struct is only four-aligned on i386, so that is
 * the alignment a word slot may have, and the step a walk over possible slot
 * addresses takes. */
#define GRHEAP_PTR_SLOT_BYTES ((size_t)sizeof(void *))
#define GRHEAP_WORD_SLOT_BYTES ((size_t)sizeof(uint64_t))
#define GRHEAP_SLOT_ALIGN ((size_t)sizeof(void *))

_Static_assert(sizeof(void *) == 4 || sizeof(void *) == 8,
    "a pointer is four or eight bytes");
_Static_assert(sizeof(uintptr_t) == sizeof(void *), "uintptr_t is pointer-wide");

/** The positions of a conservative range: each pointer-aligned address from
 *  `*out_lo` with a whole pointer-wide word inside the range, `*out_count` of
 *  them, `GRHEAP_SLOT_ALIGN` apart. False if there is none. The count is
 *  taken first so that a range ending near the top of the address space
 *  cannot wrap a loop. */
static inline bool grheap_range_words(
    const GRCORE_ConservativeRange * range, uint64_t * out_lo, uint64_t * out_count) {
  uint64_t lo = (range->lo + (GRHEAP_SLOT_ALIGN - 1u)) & ~(uint64_t)(GRHEAP_SLOT_ALIGN - 1u);
  if (range->hi <= range->lo || lo < range->lo || lo >= range->hi ||
      range->hi - lo < GRHEAP_SLOT_ALIGN) {
    return false;
  }
  *out_lo = lo;
  *out_count = (range->hi - lo) / GRHEAP_SLOT_ALIGN;
  return true;
}

/** The addresses the word at position `at` of a conservative range may name,
 *  each decoded by the range: the 64-bit word there, if eight bytes fit, and
 *  on a 32-bit target also the pointer-wide word there, since a raw pointer
 *  in a native frame is four bytes and need not be the low half of any 8-byte
 *  word the scan reads (big-endian, or the last in the range). A candidate
 *  that names nothing costs nothing but a lookup; one never read would be an
 *  object freed while reachable. Returns how many were written to `out`. Not
 *  instrumented by ASan: a frame is read whole, padding included. */
GRHEAP_INTERNAL_API unsigned grheap_range_candidates(
    const GRCORE_ConservativeRange * range, uint64_t at, uint64_t out[2]);

/** The width of a slot of a kind. */
static inline size_t grheap_slot_bytes(bool encoded) {
  return encoded ? GRHEAP_WORD_SLOT_BYTES : GRHEAP_PTR_SLOT_BYTES;
}

/** What a slot of `bytes` width holds, widened to 64 bits (a pointer is
 *  zero-extended). Read through memcpy: a word slot need not be 8-aligned. */
static inline uint64_t grheap_slot_load(const void * slot, size_t bytes) {
  if (bytes == sizeof(uint64_t)) {
    uint64_t v;
    memcpy(&v, slot, sizeof v);
    return v;
  }
  uintptr_t p;
  memcpy(&p, slot, sizeof p);
  return (uint64_t)p;
}

/** Writes a value to a slot of `bytes` width; a pointer slot takes the low
 *  pointer-wide bits, which is all a pointer value has. */
static inline void grheap_slot_write(void * slot, size_t bytes, uint64_t value) {
  if (bytes == sizeof(uint64_t)) {
    memcpy(slot, &value, sizeof value);
  } else {
    uintptr_t p = (uintptr_t)value;
    memcpy(slot, &p, sizeof p);
  }
}

/** Size classes: 32 to 128 in steps of 16, then four per doubling to 8192.
 *  (A 16-byte cell cannot exist: the header alone is 16 and a pad byte is
 *  required.) */
#define GRHEAP_CLASS_COUNT 31u

/** The smallest block, in bytes. A block is the larger of this and a page. */
#define GRHEAP_BLOCK_MIN 65536u

/** The first object header: what an object is, and how big its payload is. */
typedef struct GRHEAP_Header {
  _Alignas(16) const GRHEAP_Type * type;
  uint64_t size;
} GRHEAP_Header;

_Static_assert(sizeof(GRHEAP_Header) == GRHEAP_HEADER_BYTES,
    "the header must be exactly the 16 bytes the payload offset assumes");

typedef enum {
  GRHEAP_SPAN_BLOCK = 0, ///< Equal cells; also an oversized object alone.
  GRHEAP_SPAN_ARENA      ///< Bump-allocated chunk of an arena heap.
} GRHEAP_SpanKind;

/** One mapping, with the metadata that describes it. */
typedef struct GRHEAP_Span {
  uintptr_t base;    ///< First byte of the mapping.
  size_t size;       ///< Bytes mapped.
  GRHEAP_SpanKind kind;
  bool large;        ///< A BLOCK holding one oversized object.
  unsigned cls;      ///< Size class of a small BLOCK.
  size_t cell;       ///< Cell size in bytes (BLOCK only).
  size_t ncells;     ///< BLOCK: cells that fit. ARENA: 16-byte granules.
  size_t bump;       ///< BLOCK: first never-used cell. ARENA: bytes used.
  size_t live;       ///< Objects allocated and not freed.
  size_t npinned;    ///< BLOCK: cells with a non-zero pin count.
  void * free_list;  ///< BLOCK: first free cell, threaded through the cells.
  uint64_t * alloc;  ///< One bit per cell (BLOCK) or granule (ARENA).
  uint64_t * mark;   ///< BLOCK: one bit per cell. NULL for an ARENA.
  /** BLOCK: during a deterministic deciding collection, the marks the precise
   *  roots alone reached; NULL otherwise (RH-9, collect.c). */
  uint64_t * precise;
  uint8_t * pins;    ///< A pin count per cell (BLOCK) or granule (ARENA), made on the first pin.
#ifdef GRHEAP_RELOCATE
  uint64_t * stay;   ///< BLOCK: cells a conservative hit or a pin keeps in place this collection.
#endif
  struct GRHEAP_Span * next_avail; ///< The class's list of blocks with room.
  uint64_t bits[];   ///< Storage for `alloc` and `mark`.
} GRHEAP_Span;

/** A handle. A doubly linked list, so that destroying one is O(1). */
struct GRHEAP_Handle {
  struct GRHEAP_Heap * heap;
  void * object;
  struct GRHEAP_Handle * prev;
  struct GRHEAP_Handle * next;
};

/** What a tracer is doing with the slots a `trace` function reports. */
typedef enum {
  GRHEAP_TRACE_MARK = 0, ///< Marking: decode the slot and mark its target.
  GRHEAP_TRACE_VERIFY,   ///< Barrier-verify: compare the slot with its shadow.
  GRHEAP_TRACE_IMAGE,    ///< An image take: turn the slot into an index.
  GRHEAP_TRACE_SHADOW,   ///< After a restore: record the slot as stored.
  GRHEAP_TRACE_RETAIN,   ///< A retention query: record the reference found.
  GRHEAP_TRACE_FORGET,   ///< A dead object: drop the shadow of every slot it reports.
  GRHEAP_TRACE_STEP,     ///< Mark-step torture: shade the target.
  GRHEAP_TRACE_DIGEST,   ///< Ranged-trace check: sum the slots in a range.
#ifdef GRHEAP_RELOCATE
  GRHEAP_TRACE_RELOCATE  ///< Relocation: rewrite the slot to its target's new address.
#endif
} GRHEAP_TraceMode;

struct GRHEAP_Take; /* image.c */
struct GRHEAP_Pending; /* image.c */
struct GRHEAP_Retain; /* retention.c */

/** What a `trace` function is handed. */
struct GRHEAP_Tracer {
  struct GRHEAP_Heap * heap;
  GRHEAP_TraceMode mode;
  const GRHEAP_Type * type; ///< VERIFY: the object being walked.
  void * payload;           ///< VERIFY, FORGET: its payload.
  uint64_t found;           ///< VERIFY: violations found by this walk.
  struct GRHEAP_Take * take; ///< IMAGE: the take in progress.
  unsigned char * base;     ///< IMAGE: the copy of the payload being walked.
  size_t size;              ///< IMAGE, FORGET: its size.
  bool codec_explicit;      ///< `codec` was given for one slot by
                            ///< grheap_trace_word_with, not by the type.
  const GRHEAP_ValueCodec * codec; ///< The codec of the encoded words this
                            ///< tracer is shown: the walked object's type's,
                            ///< else the heap's. Set where the tracer is made.
  struct GRHEAP_Retain * retain; ///< RETAIN: the query in progress. `payload`
                            ///< is the holder being expanded.
  size_t range_first;       ///< DIGEST: the first payload offset counted.
  size_t range_last;        ///< DIGEST: the last payload offset counted.
  uint64_t digest;          ///< DIGEST: the sum of the slots counted.
};

/** One shadow slot: where, and the last value stored through a grheap_store. */
typedef struct GRHEAP_ShadowEntry {
  uintptr_t slot;  ///< Zero marks an empty entry.
  uint64_t value;  ///< Never zero (a zero value is an absent entry).
  uint64_t seen;   ///< The verify walk (`verify_epoch`) whose trace last reported the slot.
} GRHEAP_ShadowEntry;

/** What a restore's tables were when it started. While `active`, a table that
 * grows keeps these arrays instead of freeing them, so that a restore that
 * fails can give back every byte its growth took without asking the allocator
 * for anything. */
typedef struct GRHEAP_TableHold {
  bool active;
  struct GRHEAP_Span ** spans;
  size_t spans_cap;
  struct GRHEAP_WeakEntry * weak;
  size_t weak_cap;
  struct GRHEAP_IdEntry * ids;
  size_t ids_cap;
  size_t * id_index;
  size_t id_index_cap;
  uint64_t since_collect;
} GRHEAP_TableHold;

/** A registered weak cell or ephemeron. */
typedef struct GRHEAP_WeakEntry {
  void * object;   ///< Its payload.
  bool pending;    ///< A slot was cleared; `cleared` is due after the sweep.
  /** A weak array's cleared slots, one bit each, made with the object so that
   *  clearing allocates nothing; NULL for every other kind. */
  uint64_t * cleared_bits;
} GRHEAP_WeakEntry;

/** A stable ID and its object. The array is sorted by `id`. `hash` is the
 *  number the identity hash mixes: the ID itself, except for an object a
 *  subgraph restore merged in, which keeps the one it had (RH-16). */
typedef struct GRHEAP_IdEntry {
  uint64_t id;
  void * object;
  uint64_t hash;
} GRHEAP_IdEntry;

/** The options object. */
struct GRHEAP_Options {
  const GRHEAP_Allocator * allocator;
  GRHEAP_Mode mode;
  GRHEAP_ValueCodec codec;
  uint64_t threshold;
  bool auto_collect;
  bool torture;
  GRHEAP_Verify verify;
  unsigned address_bits;
  GRHEAP_MarkTorture mark_torture;
  bool weak_poison;
  GRHEAP_Trigger trigger;
  GRHEAP_CollectionReportFn report;
  void * report_user;
  GRHEAP_ClockFn clock;
  void * clock_user;
#ifdef GRHEAP_RELOCATE
  bool relocate;
#endif
};

#ifdef GRHEAP_RELOCATE
/** One object moved by a collection: where it was and where it is. */
typedef struct GRHEAP_RelocMove {
  uintptr_t from; ///< The old payload.
  uintptr_t to;   ///< The new payload, or zero if no cell could be had.
} GRHEAP_RelocMove;
#endif

/** The heap. */
struct GRHEAP_Heap {
  /** First: what the inline forms of inline.h read, so that a heap pointer
   *  is a pointer to it. */
  GRHEAP_InlineState state;
  GRCORE_Context * context;
  /** While a root source's roots are being visited: the codec its precise
   *  slots are decoded by (NULL: `codec`). Set by grheap_roots_enumerate. */
  const GRHEAP_ValueCodec * root_codec;
  const GRCORE_Allocator * allocator; ///< The context's counting allocator.
  const GRCORE_PageProvider * pages;  ///< The context's counting provider.
  size_t block_size;                  ///< max(64 KiB, a page).
  GRHEAP_Mode mode;
  GRHEAP_ValueCodec codec;
  uint64_t threshold;                 ///< The option.
  bool auto_collect;

  GRHEAP_Span ** spans;               ///< Sorted by base address.
  size_t nspans;
  size_t spans_cap;
  GRHEAP_Span * avail[GRHEAP_CLASS_COUNT]; ///< Blocks with room, per class.
  GRHEAP_Span * arena_cur;            ///< The chunk being bump allocated.

  void *** roots;                     ///< Registered root slots.
  size_t nroots;
  size_t roots_cap;
  struct GRHEAP_Handle * handles;     ///< Head of the handle list.
  struct GRHEAP_PinOwner * owners;    ///< Pin-group owners (pingroup.c).

  void ** mark_stack;                 ///< Payloads waiting to be traced.
  size_t mark_top;
  size_t mark_cap;
  bool mark_overflow;                 ///< A push was dropped; rescan.
  /** Called with `mark_hook_user` and the payload of every cell the marker
   *  newly marks, or NULL. The ephemeron fixpoint uses it to learn what its
   *  own marking reached; it must only record, never mark. */
  void (*mark_hook)(void * user, void * payload);
  void * mark_hook_user;

  GRHEAP_CollectionReportFn report;   ///< The option (RH-10); NULL for none.
  void * report_user;
  GRHEAP_ClockFn clock;               ///< The option; NULL for none.
  void * clock_user;
  unsigned address_bits;              ///< Every block lies below 2^address_bits.
  uint64_t gc_seen[8];                ///< GC points seen, by GRHEAP_GcPointKind.
  uint64_t gc_acted[8];               ///< Those a torture mode acted on.
  GRHEAP_MarkTorture mark_torture;    ///< The option.
  GRHEAP_ShadowEntry * shadow;        ///< Open-addressing table, or NULL.
  size_t shadow_cap;                  ///< A power of two, or 0.
  size_t shadow_count;
  bool shadow_lost;                   ///< An insert failed; no comparison holds.
  uint64_t verify_epoch;              ///< Counts verify walks; tags the shadow entries each one saw.

  GRHEAP_TableHold hold;              ///< Set for the length of a restore.

  GRHEAP_WeakEntry * weak;            ///< Registered weak cells, ephemerons.
  const void * report_payload;        ///< The weak array whose report runs.
  const uint64_t * report_bits;       ///< Its cleared-slot bits.
  size_t nweak;
  size_t weak_cap;

  GRHEAP_IdEntry * ids;               ///< Stable IDs, sorted by ID.
  size_t nids;
  size_t ids_cap;
  size_t * id_index;                  ///< Object -> position + 1; open addressing.
  size_t id_index_cap;                ///< A power of two, or 0.
  uint64_t next_id;                   ///< The last ID issued.

  struct GRHEAP_Pending * pending;    ///< A restore between APPLY and COMMIT.
  GRHEAP_ImageFailure image_failure; ///< The last image take or restore (image.h).
  /** A copy of a type name the destination did not resolve, which
   *  `image_failure.type` points at: the image's own bytes may be gone by
   *  the time the host reads the record. NULL otherwise. */
  char * image_failure_name;
  /** The same for an external name a subgraph restore did not resolve, which
   *  `image_failure.external` points at. */
  char * image_failure_external;

  struct GRHEAP_HostEntry * host_types; ///< Registered host types (host.c).
  size_t nhost_types;
  size_t host_types_cap;
  /** What the host asked kept until after the last finalizer (host.c). */
  struct GRHEAP_HostHold {
    void (*release)(void * user);
    void * user;
  } * host_holds;
  size_t nhost_holds;
  size_t host_holds_cap;

#ifdef GRHEAP_RELOCATE
  bool relocate;                      ///< Every collection moves what it may.
  GRHEAP_RelocationStats reloc_stats;
  GRHEAP_RelocMove * reloc_moves;     ///< During a collection: sorted by `from`.
  size_t reloc_count;
#endif

  unsigned busy;                      ///< Inside a collection, trace or destroy.
  uint64_t since_collect;             ///< Cell bytes allocated since the last.
  uint64_t next_threshold;            ///< The threshold now in force.
  /** Deterministic (RH-9): the trigger is allocated bytes only, and only a
   *  deciding collection decides weak references (collect.c). */
  bool deterministic;
  uint64_t since_decide;              ///< Cell bytes since the last deciding one.
  /** A deciding collection of a deterministic heap is between its precise
   *  and its conservative marks: weak targets are judged by `precise`. */
  bool deciding_split;
  /** Marking from precise roots only, so a weakly dead object marked now is
   *  the safeguard's defect. */
  bool precise_phase;
  /** The safeguard (RH-9): objects a deciding collection counted dead while
   *  a conservative range kept them, recorded under verify or torture. A
   *  later precise mark or barrier store that reaches one is a native rooting
   *  defect. Unordered; an entry leaves when its object is freed. */
  void ** weakly_dead;
  size_t weakly_dead_cap;
  bool weakly_dead_lost;              ///< The set could not grow: it checks less.
};

/** The heap's key (cardinality one, ACT phase). Its address is the identity. */
GRHEAP_INTERNAL_API extern const GRCORE_Key grheap_key;

/* ---- bit maps --------------------------------------------------------- */

static inline bool grheap_bit_get(const uint64_t * map, size_t i) {
  return (map[i >> 6] >> (i & 63u)) & 1u;
}

static inline void grheap_bit_set(uint64_t * map, size_t i) {
  map[i >> 6] |= UINT64_C(1) << (i & 63u);
}

static inline void grheap_bit_clear(uint64_t * map, size_t i) {
  map[i >> 6] &= ~(UINT64_C(1) << (i & 63u));
}

static inline size_t grheap_bit_words(size_t bits) {
  return (bits + 63u) / 64u;
}

/* ---- heap state ------------------------------------------------------- */

/** Whether the calling thread may use the heap. */
static inline bool grheap_usable(const GRHEAP_Heap * heap) {
  return heap != NULL && grcore_context_is_owner(heap->context);
}

/** The environment's default for torture (`GRHEAP_TORTURE=1`). */
GRHEAP_INTERNAL_API bool grheap_env_torture(void);

/** The environment's default for verify (`GRHEAP_VERIFY=1` or `count`). */
GRHEAP_INTERNAL_API GRHEAP_Verify grheap_env_verify(void);

/** The environment's default for the weak-slot poison arm. */
GRHEAP_INTERNAL_API bool grheap_env_weak_poison_default(void);

/** Maps a runtime-core result onto this library's (same numbering, no GUEST). */
GRHEAP_INTERNAL_API GRHEAP_Result grheap_from_core(GRCORE_Result result);

/** The result for an allocation that failed: LIMIT if the context's budget
 *  refused anything since `refusals_before`, else OOM. */
GRHEAP_INTERNAL_API GRHEAP_Result grheap_failure(
    const GRHEAP_Heap * heap, uint64_t refusals_before);

/* ---- span.c ----------------------------------------------------------- */

/** The cell size for a payload of `payload` bytes; false if it overflows. */
GRHEAP_INTERNAL_API bool grheap_cell_size(size_t payload, size_t * out_cell);

/** The size class of a cell of at most GRHEAP_SMALL_CELL_MAX bytes: its index,
 *  and the class's own cell size. */
GRHEAP_INTERNAL_API unsigned grheap_class_of(size_t cell, size_t * out_class_cell);

/** The span containing `addr`, or NULL. */
GRHEAP_INTERNAL_API GRHEAP_Span * grheap_span_find(
    const GRHEAP_Heap * heap, uintptr_t addr);

/**
 * Makes a span: its metadata through the allocator, its pages from the
 * provider, and an entry in the sorted array (reserved first, so that the
 * insert cannot fail). A failure leaves no span and no mapping behind; the
 * sorted array may stay grown, which is memory the heap keeps for its next span.
 *
 * @param cell For a BLOCK, the cell size; for a large one, the object's cell.
 */
GRHEAP_INTERNAL_API GRHEAP_Span * grheap_span_create(
    GRHEAP_Heap * heap, GRHEAP_SpanKind kind, size_t cell, bool large);

/** Unmaps and frees a span. The caller removes it from the array. */
GRHEAP_INTERNAL_API void grheap_span_free(GRHEAP_Heap * heap, GRHEAP_Span * span);

/**
 * Resolves an address to an allocated cell.
 *
 * @param exact Require the address to be the payload start; otherwise any
 *   address inside the cell counts (a BLOCK only: an arena is never scanned
 *   conservatively).
 */
GRHEAP_INTERNAL_API bool grheap_locate(const GRHEAP_Heap * heap, uintptr_t addr,
    bool exact, GRHEAP_Span ** out_span, size_t * out_index);

/** The payload start of cell `index` of `span`. */
static inline void * grheap_payload(const GRHEAP_Span * span, size_t index) {
  size_t stride = span->kind == GRHEAP_SPAN_ARENA ? 16u : span->cell;
  return (void *)(span->base + index * stride + GRHEAP_HEADER_BYTES);
}

/** The header of a payload. */
static inline GRHEAP_Header * grheap_header(void * payload) {
  return (GRHEAP_Header *)((unsigned char *)payload - GRHEAP_HEADER_BYTES);
}

/* ---- Reading a type -------------------------------------------------------
 *
 * A type states how large it is (type.h). A member after `destroy` is read
 * only through these, which treat a member the type's `struct_size` does not
 * cover as NULL. Allocation has already refused a type too small to hold the
 * members before it, so `name`, `size`, `trace` and `destroy` are read
 * directly. */
static inline const GRHEAP_WeakSpec * grheap_type_weak(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, weak) ? t->weak : NULL;
}
static inline GRHEAP_SnapshotFn grheap_type_snapshot(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, snapshot) ? t->snapshot : NULL;
}
static inline GRHEAP_RestoreFn grheap_type_restore(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, restore) ? t->restore : NULL;
}

static inline GRHEAP_TraceRangeFn grheap_type_trace_range(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, trace_range) ? t->trace_range : NULL;
}
static inline GRHEAP_WeakRangeFn grheap_type_weak_range(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, weak_range) ? t->weak_range : NULL;
}
static inline bool grheap_type_host_instance(const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, host_instance) && t->host_instance;
}

/** The layout of a host instance (host.h), whatever its host type: the
 *  heap's own header, then 8-byte words (value slots, the raw bytes, which
 *  the snapshot hook clears and carries encoded, and the canary). Defined in
 *  host.c. */
const GRHEAP_Layout * grheap_host_instance_layout(void);

/** A type's layout: its own, or for a type made with
 *  ::GRHEAP_HOST_INSTANCE_TYPE the heap's, since the heap defines that
 *  payload; NULL for a host-order type. */
static inline const GRHEAP_Layout * grheap_type_layout(const GRHEAP_Type * t) {
  if (GRHEAP_TYPE_HAS(t, layout) && t->layout != NULL) {
    return t->layout;
  }
  return grheap_type_host_instance(t)
      ? grheap_host_instance_layout()
      : NULL;
}

/** Whether a layout covers its head and its element exactly once with fields
 *  of a known kind (type.h). NULL is not valid. */
GRHEAP_INTERNAL_API bool grheap_layout_valid(const GRHEAP_Layout * layout);

/* Frees the copy of an unresolved type name the image failure record holds
 * (image.c); the heap's teardown calls it. */
void grheap_image_failure_free(GRHEAP_Heap * heap);

/** DIGEST mode: counts a slot `trace` or `trace_range` reported, if it lies in
 *  the tracer's range (tracerange.c). */
GRHEAP_INTERNAL_API void grheap_trace_digest(
    GRHEAP_Tracer * tracer, const void * slot, bool encoded);

/** Whether a type's `trace_range` over the whole payload reports what its
 *  `trace` does (the verify walk's comparison). `out_trace` and `out_range`
 *  receive the two digests. */
GRHEAP_INTERNAL_API bool grheap_trace_range_agrees(GRHEAP_Heap * heap,
    void * payload, size_t first, size_t last, uint64_t * out_trace,
    uint64_t * out_range);

/** The codec of the encoded words of a type's objects: its own, else the
 *  heap's. */
static inline const GRHEAP_ValueCodec * grheap_type_codec(
    const GRHEAP_Heap * heap, const GRHEAP_Type * t) {
  return GRHEAP_TYPE_HAS(t, codec) && t->codec != NULL ? t->codec : &heap->codec;
}

/** The codec of the precise root slot being visited: the one the source says
 *  is in force for this slot (the guest stack reports a frame per engine),
 *  else the source's, else the heap's. Meaningful only inside
 *  grheap_roots_enumerate. */
static inline const GRHEAP_ValueCodec * grheap_root_codec(const GRHEAP_Heap * heap) {
  const GRHEAP_ValueCodec * slot = grcore_context_root_codec(heap->context);
  if (slot != NULL) {
    return slot;
  }
  return heap->root_codec != NULL ? heap->root_codec : &heap->codec;
}

/** The cell size of an object with `size` payload bytes. */
static inline size_t grheap_cell_of_size(uint64_t size) {
  return ((size_t)size + GRHEAP_HEADER_BYTES + 1u + 15u) & ~(size_t)15u;
}

/* ---- alloc.c / arena.c ------------------------------------------------ */

/** Takes a cell for an object (collected mode): from a free list, the bump
 *  index, a new block, or a large mapping. NULL if no memory could be had. */
GRHEAP_INTERNAL_API void * grheap_take_cell(GRHEAP_Heap * heap, size_t cell);

/** Takes a cell in arena mode. */
GRHEAP_INTERNAL_API void * grheap_arena_take(GRHEAP_Heap * heap, size_t cell);

/** Runs the `destroy` hook of every live object, frees nothing. */
GRHEAP_INTERNAL_API void grheap_run_all_destroys(GRHEAP_Heap * heap);

/** Unmaps every span and empties the array. The hooks have run already. */
GRHEAP_INTERNAL_API void grheap_release_all_spans(GRHEAP_Heap * heap);

/* ---- mark.c / sweep.c / collect.c ------------------------------------- */

/** Marks everything reachable from the roots. Never fails. */
GRHEAP_INTERNAL_API void grheap_mark(GRHEAP_Heap * heap);

/** Frees what was not marked, rebuilds the free lists, returns empty spans. */
GRHEAP_INTERNAL_API void grheap_sweep(GRHEAP_Heap * heap);

/** Releases the mark stack's memory. */
GRHEAP_INTERNAL_API void grheap_mark_stack_free(GRHEAP_Heap * heap);

/* pingroup.c */

/** Whether a pin group holds the object at `payload`. */
GRHEAP_INTERNAL_API bool grheap_owners_pinned(const GRHEAP_Heap * heap, const void * payload);
/** Calls `fn` for each object a pin group holds, once per owner that pins
 *  it, until it returns false. */
GRHEAP_INTERNAL_API void grheap_owners_each(
    const GRHEAP_Heap * heap, bool (*fn)(void * payload, void * user), void * user);
/** Empties every group (an arena reset: their objects are gone). */
GRHEAP_INTERNAL_API void grheap_owners_clear(GRHEAP_Heap * heap);
/** Frees every owner and its groups (the heap is being destroyed). */
GRHEAP_INTERNAL_API void grheap_owners_free(GRHEAP_Heap * heap);

/** Runs one collection, a deciding one. The caller has checked ownership and
 *  `busy`. */
GRHEAP_INTERNAL_API void grheap_collect_now(GRHEAP_Heap * heap, GRHEAP_CollectionReason reason);
/** A collection that decides weak references or not (RH-9), for `reason`
 *  (reported, RH-10). In a heap that is not deterministic every collection
 *  decides. */
GRHEAP_INTERNAL_API void grheap_collect_run(
    GRHEAP_Heap * heap, bool deciding, GRHEAP_CollectionReason reason);
/** Marks from every precise root: root slots, handles, pins, pending restore
 *  objects and the context's precise slots (mark.c). */
GRHEAP_INTERNAL_API void grheap_mark_precise_roots(GRHEAP_Heap * heap);
/** Marks from the context's conservative ranges (mark.c). */
GRHEAP_INTERNAL_API void grheap_mark_conservative_roots(GRHEAP_Heap * heap);
/** A non-deciding collection: every weak target of a marked weak object is
 *  marked as if strong, to a fixpoint (weak.c). */
GRHEAP_INTERNAL_API void grheap_weak_hold_all(GRHEAP_Heap * heap);
/** The ephemeron fixpoint by rescanning, whatever its memory (weak.c). */
GRHEAP_INTERNAL_API void grheap_weak_fixpoint_scan(GRHEAP_Heap * heap);
/** The safeguard's checks (collect.c): a precise mark or a store reaching a
 *  weakly dead object is reported; freed objects leave the set. */
GRHEAP_INTERNAL_API void grheap_weakly_dead_add(GRHEAP_Heap * heap, void * payload);
GRHEAP_INTERNAL_API void grheap_weakly_dead_check(
    GRHEAP_Heap * heap, const void * payload, const char * how);
GRHEAP_INTERNAL_API void grheap_weakly_dead_prune(GRHEAP_Heap * heap);
GRHEAP_INTERNAL_API void grheap_weakly_dead_free(GRHEAP_Heap * heap);

/* ---- mark-step torture (marktorture.c) ---------------------------------- */

GRHEAP_INTERNAL_API bool grheap_env_mark_torture(GRHEAP_MarkTorture * out);
GRHEAP_INTERNAL_API bool grheap_inc_create(GRHEAP_Heap * heap, GRHEAP_MarkTorture mode);
GRHEAP_INTERNAL_API void grheap_inc_free(GRHEAP_Heap * heap);
/** One GC point's worth of the interleaved mark. */
GRHEAP_INTERNAL_API void grheap_inc_step(GRHEAP_Heap * heap);
/** A real collection is about to run: abandon the cycle in progress. */
GRHEAP_INTERNAL_API void grheap_inc_collected(GRHEAP_Heap * heap);
/** An object was made: marked, if a cycle is running. */
GRHEAP_INTERNAL_API void grheap_inc_allocated(GRHEAP_Heap * heap, void * payload);
/** The store barrier; `before` says which side of the write this call is on. */
GRHEAP_INTERNAL_API void grheap_inc_barrier(GRHEAP_Heap * heap, const void * holder,
    const void * slots, size_t count, size_t slot_bytes, bool before);
/** A STEP-mode tracer reports a slot. */
GRHEAP_INTERNAL_API void grheap_inc_visit(
    GRHEAP_Tracer * tracer, const void * slot, bool encoded);

/** Frees the registry of host types (host.c). */
GRHEAP_INTERNAL_API void grheap_host_free(GRHEAP_Heap * heap);

/** Decodes a word with a codec: false if the tag test fails. */
GRHEAP_INTERNAL_API bool grheap_decode_with(
    const GRHEAP_ValueCodec * codec, uint64_t word, uint64_t * out_address);

/** The word that names `address` in place of `old_word`: the same bits
 *  everywhere but the codec's address field (and the bits of that field below
 *  the shift, which the decode drops and so the encoding keeps). */
GRHEAP_INTERNAL_API uint64_t grheap_encode_with(
    const GRHEAP_ValueCodec * codec, uint64_t old_word, uint64_t address);

/** Asks every root source of the heap's context for its roots, in order, as
 *  grcore_context_enumerate_roots does, but sets `heap->root_codec` to the
 *  codec each source names before it reports, and back to NULL after. The
 *  visitor's slot callback reads it with grheap_root_codec. Returns what that
 *  function would: INVALID for a caller that does not own the context. */
GRHEAP_INTERNAL_API GRCORE_Result grheap_roots_enumerate(
    GRHEAP_Heap * heap, const GRCORE_RootVisitor * visitor);

/** Asks the context's persistent-handle table (runtime-core b/persistent.h)
 *  for its live entries, each decoded by its own codec or, with none, the
 *  heap's. They are precise roots and are in no root source, so every walk
 *  that marks or rewrites roots calls this after grheap_roots_enumerate. An
 *  image does not: what a host holds is not part of it. */
GRHEAP_INTERNAL_API GRCORE_Result grheap_roots_enumerate_persistent(
    GRHEAP_Heap * heap, const GRCORE_RootVisitor * visitor);

/** Marks the object at (span, index) and everything newly reachable from it,
 *  draining the mark stack. Counts nothing: the caller has validated it. */
GRHEAP_INTERNAL_API void grheap_mark_extra(
    GRHEAP_Heap * heap, GRHEAP_Span * span, size_t index);

/** Marks every pinned object. */
GRHEAP_INTERNAL_API void grheap_mark_pinned(GRHEAP_Heap * heap);

/** Frees every handle and the root array. */
GRHEAP_INTERNAL_API void grheap_roots_free(GRHEAP_Heap * heap);

/** Clears every handle's object. */
GRHEAP_INTERNAL_API void grheap_roots_clear_for_reset(GRHEAP_Heap * heap);

/* ---- relocate.c (only in a build made with RELOCATE=yes) ---------------- */

#ifdef GRHEAP_RELOCATE
/** The environment's default for relocation (`GRHEAP_RELOCATE=1`). */
GRHEAP_INTERNAL_API bool grheap_env_relocate(void);

/** After marking, weak processing and the dropping of dead IDs, before the
 *  sweep: moves every unpinned object that no conservative range hit to a new
 *  cell, rewrites every reference the collector was shown, and frees and
 *  poisons the old cells. Allocates nothing that a failure could leave
 *  half-done: a collection that cannot get its table moves nothing. */
GRHEAP_INTERNAL_API void grheap_reloc_run(GRHEAP_Heap * heap);

/** Marking: the object at (span, index) is held conservatively or pinned, so
 *  it stays where it is. */
GRHEAP_INTERNAL_API void grheap_reloc_stay(GRHEAP_Span * span, size_t index);

/** A RELOCATE-mode tracer reports a slot (encoded: a codec word; else a raw
 *  pointer): rewrites it to its target's new address. */
GRHEAP_INTERNAL_API void grheap_reloc_slot(
    GRHEAP_Tracer * tracer, void * slot, bool encoded);

/** The new address of `object` if this collection moved it, else `object`. */
GRHEAP_INTERNAL_API void * grheap_reloc_forward(
    const GRHEAP_Heap * heap, const void * object);

/** Re-addresses the ID table and rebuilds its address index. */
GRHEAP_INTERNAL_API void grheap_ids_relocate(GRHEAP_Heap * heap);

/** Re-addresses the weak registry. */
GRHEAP_INTERNAL_API void grheap_weak_relocate(GRHEAP_Heap * heap);

/** A traced slot was rewritten from `old_value` to `new_value`: if the shadow
 *  holds `old_value` for it, it now holds `new_value`. */
GRHEAP_INTERNAL_API void grheap_shadow_update(GRHEAP_Heap * heap, uintptr_t slot,
    uint64_t old_value, uint64_t new_value);

/** An object moved: every shadow entry whose slot lay in the old cell's
 *  payload now names the same offset of the new one. */
GRHEAP_INTERNAL_API void grheap_shadow_relocate_cell(GRHEAP_Heap * heap,
    uintptr_t old_payload, uintptr_t new_payload, size_t bytes);
#endif

/* ---- digest.c --------------------------------------------------------- */

/** A 64-bit digest of the heap's bookkeeping (bits, lists, counters), for
 *  tests that a read-only operation changed none of it. Test-only: it is not
 *  in the shipped library (see TEST_ONLY_SOURCES in the Makefile). */
GRHEAP_INTERNAL_API uint64_t grheap_state_digest(const GRHEAP_Heap * heap);

/* ---- retention.c ------------------------------------------------------ */

/** A RETAIN-mode tracer reports a slot (encoded: a codec word; else a raw
 *  pointer). Changes no heap state. */
GRHEAP_INTERNAL_API void grheap_retention_trace(
    GRHEAP_Tracer * tracer, void * slot, bool encoded);

/* ---- verify.c --------------------------------------------------------- */

/** Calls `fn(user, payload)` for every live object, in an unspecified order.
 *  `fn` must not allocate or free in the heap. */
GRHEAP_INTERNAL_API void grheap_each_object(GRHEAP_Heap * heap,
    void (*fn)(void * user, void * payload), void * user);

/** The live object whose cell contains `addr`: its payload start and the first
 *  address past its cell. False if `addr` lies in no live object's cell. */
GRHEAP_INTERNAL_API bool grheap_object_containing(const GRHEAP_Heap * heap,
    uintptr_t addr, uintptr_t * out_payload, uintptr_t * out_end);

/** Records `value` as the last thing stored to `slot` (zero forgets it). If the
 *  table cannot grow, sets `shadow_lost`. */
GRHEAP_INTERNAL_API void grheap_shadow_set(
    GRHEAP_Heap * heap, uintptr_t slot, uint64_t value);

/** Forgets every shadow entry whose slot lies in [start, start + bytes). */
GRHEAP_INTERNAL_API void grheap_shadow_forget_range(
    GRHEAP_Heap * heap, uintptr_t start, size_t bytes);

/** Forgets everything and clears `shadow_lost`. */
GRHEAP_INTERNAL_API void grheap_shadow_clear(GRHEAP_Heap * heap);

/** Frees the table. */
GRHEAP_INTERNAL_API void grheap_shadow_free(GRHEAP_Heap * heap);

/** After a store of `count` slots of `slot_bytes` each at `slot`: checks the
 *  holder, records the new values. */
GRHEAP_INTERNAL_API void grheap_verify_store(GRHEAP_Heap * heap,
    const void * holder, const void * slot, size_t count, size_t slot_bytes);

/** Compares every traced and weak slot of every live object with its shadow.
 *  Returns the violations found. The caller holds `busy`. */
GRHEAP_INTERNAL_API uint64_t grheap_verify_walk(GRHEAP_Heap * heap);

/** A tracer in VERIFY mode reports one slot of `slot_bytes` width. */
GRHEAP_INTERNAL_API void grheap_verify_slot(
    GRHEAP_Tracer * tracer, const void * slot, size_t slot_bytes);

/* ---- weak.c ----------------------------------------------------------- */

/** Whether `type`'s weak spec fits in a payload of `bytes` bytes. */
GRHEAP_INTERNAL_API bool grheap_weak_spec_fits(
    const GRHEAP_Type * type, size_t bytes);

/** Records the tables as they are; a restore is starting. */
GRHEAP_INTERNAL_API void grheap_tables_hold(GRHEAP_Heap * heap);

/** The restore stands: the held arrays that growth replaced are freed. */
GRHEAP_INTERNAL_API void grheap_tables_keep(GRHEAP_Heap * heap);

/** The restore failed and its objects are gone: the held arrays return. */
GRHEAP_INTERNAL_API void grheap_tables_return(GRHEAP_Heap * heap);

/** Frees an array a grown table no longer uses, unless it is held. */
GRHEAP_INTERNAL_API void grheap_table_replaced(GRHEAP_Heap * heap, void * old);

/** Room made for one registration and not yet part of the heap. */
typedef struct GRHEAP_WeakRoom {
  GRHEAP_WeakEntry * grown; ///< A larger registry to install, or NULL.
  size_t cap;               ///< Its capacity.
  uint64_t * bits;          ///< A weak array's cleared-slot bits, or NULL.
} GRHEAP_WeakRoom;

/** Makes room for one more registration, so the registration cannot fail. The
 * registry itself does not change: follow with grheap_weak_register, or with
 * grheap_weak_release when the object is not made. */
GRHEAP_INTERNAL_API bool grheap_weak_reserve(GRHEAP_Heap * heap,
    const GRHEAP_Type * type, size_t bytes, GRHEAP_WeakRoom * room);

/** Gives back room that no object took. */
GRHEAP_INTERNAL_API void grheap_weak_release(
    GRHEAP_Heap * heap, GRHEAP_WeakRoom * room);

/** Registers a new weak object in the room reserved for it. */
GRHEAP_INTERNAL_API void grheap_weak_register(
    GRHEAP_Heap * heap, void * payload, GRHEAP_WeakRoom * room);

/** After marking: the ephemeron fixpoint alone, marking every value a live
 *  ephemeron (or table pair) keeps. Mark-step torture's reference mark uses
 *  it, so that its reachable set is the collector's. */
GRHEAP_INTERNAL_API void grheap_weak_fixpoint(GRHEAP_Heap * heap);

/** After marking: the ephemeron fixpoint, then clearing, then dropping the dead
 *  from the registry. Allocates nothing. */
GRHEAP_INTERNAL_API void grheap_weak_process(GRHEAP_Heap * heap);

/** The slots of a weak array: how many the payload holds. */
GRHEAP_INTERNAL_API size_t grheap_weak_array_count(
    const GRHEAP_WeakSpec * spec, size_t bytes);

/** Whether a spec's slots are a run (a weak array or a weak range), judged and
 *  reported slot by slot with an index. */
static inline bool grheap_weak_is_run(const GRHEAP_WeakSpec * spec) {
  return spec->kind == GRHEAP_WEAK_ARRAY || spec->kind == GRHEAP_WEAK_RANGE;
}

/** Whether a spec's slots lie in one run of slots of its width: a weak array, a
 *  weak range, or an ephemeron table (whose run is its pairs, key then value). */
static inline bool grheap_weak_has_run(const GRHEAP_WeakSpec * spec) {
  return grheap_weak_is_run(spec) || spec->kind == GRHEAP_EPHEMERON_TABLE;
}

/** A run's slots in one object: the first one's offset and their count (for an
 *  ephemeron table, twice its pairs). For a weak range, false (and an empty run) when the object's range is not
 *  pointer-aligned or does not lie inside the payload. */
GRHEAP_INTERNAL_API bool grheap_weak_run(const GRHEAP_Type * type,
    const void * payload, size_t bytes, size_t * out_first, size_t * out_count);

/** How many slots a run's report must have room for in an object of `bytes`:
 *  a weak array's count, an ephemeron table's pairs, or for a weak range the
 *  most that could fit, since its range is not known until the engine writes
 *  the object. */
GRHEAP_INTERNAL_API size_t grheap_weak_report_slots(
    const GRHEAP_WeakSpec * spec, size_t bytes);

/** After the sweep: calls `cleared` for every cell that is due one. */
GRHEAP_INTERNAL_API void grheap_weak_run_cleared(GRHEAP_Heap * heap);

/** The weak and ephemeron slots of an object, for verify: calls
 *  `fn(user, slot_address, slot_bytes)` for each. */
GRHEAP_INTERNAL_API void grheap_weak_each_slot(const GRHEAP_Type * type,
    void * payload, size_t bytes,
    void (*fn)(void * user, const void * slot, size_t slot_bytes), void * user);

/** The width of each slot a weak spec names: a word if `encoded`, else a
 *  pointer. */
static inline size_t grheap_weak_slot_bytes(const GRHEAP_WeakSpec * spec) {
  return grheap_slot_bytes(spec->encoded);
}

/** An object's ephemeron pairs: 1 for an ephemeron, every pair of an
 *  ephemeron table, 0 for any other kind. */
static inline size_t grheap_weak_pairs(const GRHEAP_WeakSpec * spec, size_t bytes) {
  if (spec->kind == GRHEAP_EPHEMERON) {
    return 1;
  }
  return spec->kind == GRHEAP_EPHEMERON_TABLE
      ? grheap_weak_array_count(spec, bytes) / 2u : 0;
}

/** The offset of pair `k`'s key. */
static inline size_t grheap_weak_pair_key(const GRHEAP_WeakSpec * spec, size_t k) {
  return spec->kind == GRHEAP_EPHEMERON
      ? spec->key_offset
      : spec->target_offset + 2u * k * grheap_weak_slot_bytes(spec);
}

/** The offset of pair `k`'s value. */
static inline size_t grheap_weak_pair_value(const GRHEAP_WeakSpec * spec, size_t k) {
  return spec->kind == GRHEAP_EPHEMERON
      ? spec->value_offset
      : grheap_weak_pair_key(spec, k) + grheap_weak_slot_bytes(spec);
}

/** A weak slot's word as the poison arm keeps it, and back (the same XOR).
 *  Zero is never masked, so an empty slot reads as empty either way. */
static inline uint64_t grheap_weak_flip(
    const GRHEAP_Heap * heap, uint64_t word, size_t slot_bytes) {
  /* A pointer-wide slot holds the mask's low pointer-wide bits. */
  uint64_t mask = slot_bytes == sizeof(uint64_t)
      ? heap->state.weak_mask : (uint64_t)(uintptr_t)heap->state.weak_mask;
  return word != 0 ? word ^ mask : 0;
}

/** The poison mask of a heap: odd (so a pointer XORed with it is unaligned,
 *  and never a payload), with the top bit of each width set (on a 64-bit
 *  target that also takes it out of the user address space), and different
 *  per heap. */
GRHEAP_INTERNAL_API uint64_t grheap_weak_mask_for(const GRHEAP_Heap * heap);

/** Whether `slot` is one of the weak slots of the object at `holder`. */
GRHEAP_INTERNAL_API bool grheap_weak_slot_of(const GRHEAP_Heap * heap,
    const void * holder, const void * slot);

/** Poison arm, called as marking visits a precise slot: whether the word, with
 *  the mask removed, names a live object, which is a weak slot loaded without
 *  the weak-read entry and stored. Counted (and aborting) as a violation.
 *  `codec` is the visiting type's, or NULL for a raw-pointer slot. */
GRHEAP_INTERNAL_API void grheap_weak_poison_check(GRHEAP_Heap * heap,
    const GRHEAP_ValueCodec * codec, uint64_t word, size_t slot_bytes);

/** Records a violation (counted; aborts under GRHEAP_VERIFY_ABORT). */
GRHEAP_INTERNAL_API void grheap_verify_report(GRHEAP_Heap * heap,
    const GRHEAP_Type * type, const void * payload, const char * what,
    uintptr_t slot, uint64_t expected, uint64_t found);

/** Incremental instrument: a weak read keeps its referent, as a snapshot
 *  barrier needs. Never allocates a heap object. */
GRHEAP_INTERNAL_API void grheap_inc_weak_kept(GRHEAP_Heap * heap, void * payload);



/** Empties the registry (arena reset). */
GRHEAP_INTERNAL_API void grheap_weak_free(GRHEAP_Heap * heap);

/** Drops the registry entries of objects whose mark bit is clear: what a
 *  failed restore leaves, before it sweeps the objects away. */
GRHEAP_INTERNAL_API void grheap_weak_drop_unmarked(GRHEAP_Heap * heap);

/* ---- image.c ---------------------------------------------------------- */

/** An IMAGE-mode tracer reports a slot (encoded: a codec word; else a raw
 *  pointer). */
GRHEAP_INTERNAL_API void grheap_image_trace(
    GRHEAP_Tracer * tracer, void * slot, bool encoded);

/** Frees a restore that was never settled (the heap's destruction). */
GRHEAP_INTERNAL_API void grheap_pending_free(GRHEAP_Heap * heap);
/** The objects a restore has made and not yet rooted (between the heap's APPLY
 *  and its COMMIT or ABANDON), which are held only by the restore. */
GRHEAP_INTERNAL_API size_t grheap_pending_count(const GRHEAP_Heap * heap);
GRHEAP_INTERNAL_API void * grheap_pending_object(const GRHEAP_Heap * heap, size_t index);

/** The heap key's snapshot hooks (core's types; the heap has one blob). */
GRHEAP_INTERNAL_API GRCORE_Result grheap_key_snapshot(
    GRCORE_Context * context, void * value, GRCORE_SnapshotWriter * writer);
GRHEAP_INTERNAL_API GRCORE_Result grheap_key_restore(GRCORE_Context * context,
    void * value, GRCORE_SnapshotReader * reader, void * env,
    GRCORE_RestoreMode mode);
GRHEAP_INTERNAL_API GRCORE_Result grheap_key_settle(GRCORE_Context * context,
    void * value, void * env, GRCORE_SettleMode mode);

/* ---- id.c ------------------------------------------------------------- */

/** The stable ID of `object` if it has one, else 0. Never issues one. */
GRHEAP_INTERNAL_API uint64_t grheap_id_lookup(
    const GRHEAP_Heap * heap, const void * object);

/** The number `object`'s identity hash mixes, if it has an ID, else 0. */
GRHEAP_INTERNAL_API uint64_t grheap_id_hash_lookup(
    const GRHEAP_Heap * heap, const void * object);

/** Issues the next ID to `object`, which has none, keeping `hash` as the
 *  number its identity hash mixes. Room was reserved
 *  (grheap_ids_reserve_total); false only when the numbering is exhausted. */
GRHEAP_INTERNAL_API bool grheap_ids_append(
    GRHEAP_Heap * heap, void * object, uint64_t hash);

/** Forgets every entry from `count` on and sets the last ID issued back to
 *  `last_id`: undoes grheap_ids_append. */
GRHEAP_INTERNAL_API void grheap_ids_truncate(
    GRHEAP_Heap * heap, size_t count, uint64_t last_id);

/** Rebuilds the index from the array (after the array was put back). */
GRHEAP_INTERNAL_API void grheap_ids_reindex(GRHEAP_Heap * heap);

/** Makes room for `total` entries in all (a restore's count), or false with
 *  nothing changed. */
GRHEAP_INTERNAL_API bool grheap_ids_reserve_total(
    GRHEAP_Heap * heap, size_t total);

/** Adopts `count` entries a restore wrote at `heap->ids[0..count)` (room was
 *  reserved), in any order: sorts them, rebuilds the index, sets the next ID to
 *  issue. */
GRHEAP_INTERNAL_API void grheap_ids_adopt(
    GRHEAP_Heap * heap, size_t count, uint64_t last_id);

/** Forgets what a restore adopted, and the numbering with it. */
GRHEAP_INTERNAL_API void grheap_ids_unadopt(GRHEAP_Heap * heap);

/** After marking: forgets the ID of every unmarked object. */
GRHEAP_INTERNAL_API void grheap_ids_drop_dead(GRHEAP_Heap * heap);

/** Forgets every ID (arena reset); numbering carries on. */
GRHEAP_INTERNAL_API void grheap_ids_clear(GRHEAP_Heap * heap);

/** Frees the tables. */
GRHEAP_INTERNAL_API void grheap_ids_free(GRHEAP_Heap * heap);

#endif /* GHOTI_IO_GRHEAP_SRC_HEAP_HEAP_INTERNAL_H */
