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
 * @file options.h
 * @stability stable
 *
 * Heap options: an opaque object configured through setters.
 *
 * Options are an opaque setter object rather than a struct with a `_default()`
: a heap is a long-lived property of a context
 * that later work will keep extending, and a public struct would break every
 * caller each time a field was added. The same choice runtime-core makes for
 * its own options (AD-13).
 *
 * Options are read once, by ::grheap_heap_create, which copies what it needs.
 * An options object may be destroyed, or reused for another heap, afterwards.
 *
 * Threads: an options object is used from one thread at a time.
 */

#ifndef GHOTI_IO_GRHEAP_OPTIONS_H
#define GHOTI_IO_GRHEAP_OPTIONS_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/allocator.h>
#include <ghoti.io/runtime-heap/core.h>

#include <ghoti.io/runtime-core/b/roots.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The heap options object. Opaque. */
typedef struct GRHEAP_Options GRHEAP_Options;

/** @brief How a heap manages its objects. */
typedef enum {
  /** Stop-the-world, non-moving mark and sweep (the default). */
  GRHEAP_MODE_COLLECTED = 0,
  /**
   * Bump allocation that never collects. Objects live until
   * ::grheap_arena_reset or until the context is destroyed, and every
   * object's `destroy` hook runs then. Handles, pins and roots are accepted
   * and keep nothing alive, since nothing is ever freed one at a time.
   */
  GRHEAP_MODE_ARENA
} GRHEAP_Mode;

/**
 * @brief How a 64-bit word is decoded into the address of an object.
 *
 * A word is a pointer if and only if `(word & tag_mask) == tag_value`, and
 * then the address it names is `((word & mask) >> shift) + base`. The heap
 * does not know an engine's value encoding (AD-11, AD-18), so the engine states
 * it here as data: the same mask, shift and base a conservative range carries,
 * plus a tag test for slots whose words may be integers.
 *
 * This is `runtime-core`'s ::GRCORE_ValueCodec, which a root source names for
 * the slots it reports. The heap's own codec, the one an options object
 * carries, is the *default*: it decodes the words of a type that names no
 * codec of its own (::GRHEAP_Type `codec`) and the slots of a root source that
 * names none. Engines whose words differ share one heap by each naming theirs.
 * A conservative range carries its own mask, shift and base and has no tag.
 *
 * The default is the identity: every word is a pointer, `tag_mask` and
 * `tag_value` are zero (which is how "no tag test" is spelled, since
 * `(word & 0) == 0` is always true), `mask` is all ones, `shift` and `base`
 * are zero.
 */
typedef GRCORE_ValueCodec GRHEAP_ValueCodec;

/** @brief How much the barrier-verify instrument does. */
typedef enum {
  /** Nothing is recorded or checked (the default). */
  GRHEAP_VERIFY_OFF = 0,
  /** Violations are counted (`verify_violations` in the stats). */
  GRHEAP_VERIFY_COUNT,
  /** The first violation names the object and slot on stderr and aborts. */
  GRHEAP_VERIFY_ABORT
} GRHEAP_Verify;

/**
 * @brief The mark-step torture: whether, and how, an interleaved mark is run
 *   against the mutator.
 *
 * With it on, every GC point (an allocation, a poll, a declared point,
 * ::grheap_gc_point) advances an incremental mark by one object, the
 * `grheap_store` family applies a store barrier to it, an object allocated
 * during a cycle is marked, and when nothing is left to mark a stop-the-world
 * mark checks that nothing reachable was left unmarked. A violation is a store
 * that is right under stop-the-world and wrong when marking interleaves: one
 * made without the heap's store entry. Cycles alternate between an insertion
 * barrier (new values shaded; roots scanned again at the end) and a deletion
 * barrier (old values shaded; roots scanned at the start only), so a store
 * that either discipline needs is found. Then a real collection runs and the
 * next point starts the next cycle. While it is on, the allocation threshold
 * and ::grheap_options_set_torture collect nothing at a GC point (they would
 * end every cycle); an explicit ::grheap_collect or a reclaim request still
 * does, and abandons the cycle in progress. It is an instrument, not a
 * collector: the collector stays stop-the-world.
 */
typedef enum {
  GRHEAP_MARK_TORTURE_OFF = 0, ///< Off (the default).
  GRHEAP_MARK_TORTURE_COUNT,   ///< Violations are counted (`mark_violations`).
  GRHEAP_MARK_TORTURE_ABORT    ///< The first is named on stderr and aborts.
} GRHEAP_MarkTorture;

/**
 * @brief What triggers a collection, and which collections decide weak
 *   references (RH-9).
 */
typedef enum {
  /**
   * The default: allocation collects when the bytes allocated since the last
   * collection reach the threshold, re-based on the bytes the last one found
   * live; every collection clears weak references whose targets died.
   */
  GRHEAP_TRIGGER_LIVE = 0,
  /**
   * Deterministic: a *deciding* collection runs when the bytes allocated
   * since the last deciding one reach the threshold, never re-based (live
   * bytes depend on conservative hits), and an explicit ::grheap_collect also
   * decides. Only a deciding collection clears weak references and breaks
   * ephemerons; every other collection (torture, mark torture, a reclaim
   * request over budget, ::grheap_reclaim, the retry after a failed block)
   * holds weak targets as if strong and frees only what nothing reaches. At a deciding collection a
   * weak target counts as live only if a precise root reaches it: an object a
   * conservative range alone reaches is kept in memory, but its weak
   * references are cleared. A native that needs an object across an
   * allocation must hold it in a handle or precise root, so a conservative
   * hit is never liveness a program may observe. Under verify or torture an
   * object so counted dead is recorded, and a later precise mark or barrier
   * store that reaches it is a native rooting defect (`rooting_defects`); in
   * a release run the rule is the same and unchecked. A heap on a
   * deterministic context (`grcore_context_deterministic`) uses this
   * whatever the option says.
   */
  GRHEAP_TRIGGER_ALLOCATED
} GRHEAP_Trigger;

/** @brief The default allocation threshold: 256 KiB. */
#define GRHEAP_DEFAULT_GC_THRESHOLD 262144u

/**
 * @brief Sets `*codec` to the identity codec (see ::GRHEAP_ValueCodec).
 *
 * @param codec The struct to initialise. NULL is ignored.
 */
GRHEAP_API void grheap_value_codec_default(GRHEAP_ValueCodec * codec);

/**
 * @brief Creates an options object holding the defaults: collected mode, the
 *   identity codec, a threshold of ::GRHEAP_DEFAULT_GC_THRESHOLD,
 *   auto-collect on, torture off and verify off.
 *
 * The two instruments take their default from the environment, so that a whole
 * test suite can be run under them without editing it: `GRHEAP_TORTURE=1`
 * makes torture on, and `GRHEAP_VERIFY=1` makes verify ::GRHEAP_VERIFY_ABORT
 * (`GRHEAP_VERIFY=count` makes it ::GRHEAP_VERIFY_COUNT). An explicit setter
 * always wins. A heap created with a NULL options argument gets the same
 * defaults.
 *
 * @param allocator The allocator for the object, or NULL for the default. It
 *   must outlive the object.
 * @param out_options Receives the object. Written only on success.
 * @return ::GRHEAP_OK, ::GRHEAP_ERR_INVALID for a NULL output, or
 *   ::GRHEAP_ERR_OOM.
 */
GRHEAP_API GRHEAP_Result grheap_options_create(
    const GRHEAP_Allocator * allocator, GRHEAP_Options ** out_options);

/**
 * @brief Destroys an options object.
 *
 * @param options The object, or NULL (ignored).
 */
GRHEAP_API void grheap_options_destroy(GRHEAP_Options * options);

/**
 * @brief Chooses collected or arena mode.
 *
 * @param options The object.
 * @param mode The mode.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL or a value outside
 *   the enum (nothing changes).
 */
GRHEAP_API GRHEAP_Result grheap_options_set_mode(
    GRHEAP_Options * options, GRHEAP_Mode mode);

/**
 * @brief The mode.
 *
 * @param options The object.
 * @return The mode; ::GRHEAP_MODE_COLLECTED for NULL.
 */
GRHEAP_API GRHEAP_Mode grheap_options_get_mode(const GRHEAP_Options * options);

/**
 * @brief The default address limit, in bits: 48 where a pointer is eight
 *   bytes (what a user-space address of any supported system fits in) and 32
 *   where it is four.
 */
#define GRHEAP_DEFAULT_ADDRESS_BITS (sizeof(void *) == 8 ? 48u : 32u)

/**
 * @brief Sets the mark-step torture (see ::GRHEAP_MarkTorture).
 *
 * @param options The object.
 * @param mode The mode.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL or an unknown mode.
 *   Nothing changes on a refusal.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_mark_torture(
    GRHEAP_Options * options, GRHEAP_MarkTorture mode);

/**
 * @brief The mark-step torture mode.
 *
 * @param options The object.
 * @return The mode; ::GRHEAP_MARK_TORTURE_OFF for NULL. The default comes from
 *   the environment (`GRHEAP_MARK_TORTURE=1` aborts, `=count` counts).
 */
GRHEAP_API GRHEAP_MarkTorture grheap_options_get_mark_torture(
    const GRHEAP_Options * options);

/**
 * @brief Sets how many address bits every object of the heap fits in.
 *
 * The heap takes its blocks from the context's page provider and, when one
 * lies at or above `2^bits`, returns it and refuses the allocation (it
 * counts in `address_refusals` and the result is ::GRHEAP_ERR_OOM). So an
 * engine whose value word encodes only so many address bits can rely on every
 * object being encodable: it reads the limit with ::grheap_address_bits and
 * checks it with ::grheap_attach_check. A limit at or above the width of a
 * pointer imposes nothing.
 *
 * @param options The object.
 * @param bits From 16 up to 64; zero means ::GRHEAP_DEFAULT_ADDRESS_BITS.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL or a value outside
 *   the range. Nothing changes on a refusal.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_address_bits(
    GRHEAP_Options * options, unsigned bits);

/**
 * @brief The address limit in bits.
 *
 * @param options The object.
 * @return The value, or ::GRHEAP_DEFAULT_ADDRESS_BITS for NULL or unset.
 */
GRHEAP_API unsigned grheap_options_get_address_bits(const GRHEAP_Options * options);

/**
 * @brief Sets how words are decoded into addresses (see
 *   ::GRHEAP_ValueCodec).
 *
 * @param options The object.
 * @param codec The codec; copied.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL, a `shift` of 64 or
 *   more, or a `tag_value` with bits outside `tag_mask` (a tag that no word
 *   could ever satisfy). Nothing changes on a refusal.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_value_codec(
    GRHEAP_Options * options, const GRHEAP_ValueCodec * codec);

/**
 * @brief Reads the codec.
 *
 * @param options The object.
 * @param out_codec Receives the codec. Written only on success.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for a NULL argument.
 */
GRHEAP_API GRHEAP_Result grheap_options_get_value_codec(
    const GRHEAP_Options * options, GRHEAP_ValueCodec * out_codec);

/**
 * @brief Sets the allocation threshold: how many bytes of objects (counted
 *   as whole cells) may be allocated since the last collection before the
 *   next allocation collects first.
 *
 * After a collection the threshold in force is the larger of this value and
 * the bytes the collection found live, so a heap that is mostly live is not
 * collected on every allocation. Zero means "collect before every
 * allocation" until the first collection finds anything live. Only meaningful
 * while auto-collect is on, and in collected mode.
 *
 * @param options The object.
 * @param bytes The threshold.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_gc_threshold(
    GRHEAP_Options * options, uint64_t bytes);

/**
 * @brief The allocation threshold.
 *
 * @param options The object.
 * @return The threshold; ::GRHEAP_DEFAULT_GC_THRESHOLD for NULL.
 */
GRHEAP_API uint64_t grheap_options_get_gc_threshold(
    const GRHEAP_Options * options);

/**
 * @brief Turns the allocation-triggered collection on or off.
 *
 * Off, the heap collects only when asked (::grheap_collect), when a block or
 * mapping cannot be obtained (once, with a retry), and when a poll asks it to
 * reclaim memory over the context's budget.
 *
 * @param options The object.
 * @param enabled Whether allocation may collect.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_auto_collect(
    GRHEAP_Options * options, bool enabled);

/**
 * @brief Whether allocation may collect.
 *
 * @param options The object.
 * @return The setting; true for NULL.
 */
GRHEAP_API bool grheap_options_get_auto_collect(const GRHEAP_Options * options);

/**
 * @brief Turns GC torture on or off.
 *
 * On, a collected heap collects at every GC point it owns: at the start of
 * every allocation (before the cell is taken) and in every ACT poll. After each
 * sweep every freed cell is poisoned (every byte after its free-list link word
 * set to 0xDD), so a read through a dangling pointer sees poison even though
 * ASan cannot look inside a block. (Only cells of size-class blocks are
 * poisoned: a large object's mapping is returned to the provider whole.)
 * Torture overrides ::grheap_options_set_auto_collect with false: it
 * collects whatever that setting says. Its purpose is to find a root that is
 * missing: an object kept only in a C variable across an allocation. In an
 * arena nothing is collected, so torture does nothing there.
 *
 * @param options The object.
 * @param enabled Whether to torture.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_torture(
    GRHEAP_Options * options, bool enabled);

/**
 * @brief Whether torture is on.
 *
 * @param options The object.
 * @return The setting; false for NULL.
 */
GRHEAP_API bool grheap_options_get_torture(const GRHEAP_Options * options);

/**
 * @brief Sets what triggers a collection (::GRHEAP_Trigger).
 *
 * @param options The object.
 * @param trigger The trigger.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL or an unknown value.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_trigger(
    GRHEAP_Options * options, GRHEAP_Trigger trigger);

/**
 * @brief The trigger.
 *
 * @param options The object.
 * @return The trigger; ::GRHEAP_TRIGGER_LIVE for NULL.
 */
GRHEAP_API GRHEAP_Trigger grheap_options_get_trigger(const GRHEAP_Options * options);

/**
 * @brief Chooses what barrier-verify does.
 *
 * Verify keeps a shadow of the last value written through each
 * `grheap_store*` to a slot of a heap object, and compares it with the slot
 * itself at every collection and in ::grheap_verify. A slot that differs was
 * written without passing a store: the discipline a barrier will rely on.
 * It changes no result the heap computes, only its cost: the shadow table is
 * charged to the context's memory budget, so a tight budget can refuse an
 * allocation sooner than it would with verify off.
 *
 * @param options The object.
 * @param mode The mode.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL or a value outside the
 *   enum (nothing changes).
 */
GRHEAP_API GRHEAP_Result grheap_options_set_verify(
    GRHEAP_Options * options, GRHEAP_Verify mode);

/**
 * @brief The verify mode.
 *
 * @param options The object.
 * @return The mode; ::GRHEAP_VERIFY_OFF for NULL.
 */
GRHEAP_API GRHEAP_Verify grheap_options_get_verify(const GRHEAP_Options * options);

/**
 * @brief Turns the weak-slot poison arm on or off (see weak.h).
 *
 * With it on, every non-zero weak slot is kept XORed with a mask the heap
 * chose, which only ::grheap_weak_read and its relatives remove, so a weak
 * slot loaded directly is caught. `GRHEAP_WEAK_POISON=1` in the environment
 * is the default. It changes no result, only what a wrong load yields.
 *
 * @param options The object.
 * @param enabled Whether to poison.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_weak_poison(
    GRHEAP_Options * options, bool enabled);

/**
 * @brief Whether the poison arm is on.
 *
 * @param options The object.
 * @return The setting; false for NULL.
 */
GRHEAP_API bool grheap_options_get_weak_poison(const GRHEAP_Options * options);

/** @brief Which edge of a collection a report is for (::GRHEAP_CollectionReport). */
typedef enum {
  GRHEAP_COLLECTION_START = 0, ///< Before anything is marked.
  GRHEAP_COLLECTION_END        ///< After the sweep and the `cleared` callbacks.
} GRHEAP_CollectionPhase;

/**
 * @brief Why a collection ran.
 *
 * One collection can answer two reasons. A poll that tortures and was also
 * asked to reclaim reports ::GRHEAP_COLLECTION_RECLAIM, because that is the
 * one a host acts on.
 */
typedef enum {
  GRHEAP_COLLECTION_EXPLICIT = 0, ///< ::grheap_collect.
  GRHEAP_COLLECTION_THRESHOLD,    ///< An allocation reached the trigger's
                                  ///< threshold (::GRHEAP_Trigger).
  GRHEAP_COLLECTION_RETRY,        ///< An allocation could not have a block or a
                                  ///< mapping, and collects once before it tries
                                  ///< again.
  GRHEAP_COLLECTION_RECLAIM,      ///< A poll over the context's memory budget
                                  ///< asked the heap to reclaim, or a caller
                                  ///< did (::grheap_reclaim).
  GRHEAP_COLLECTION_TORTURE,      ///< ::grheap_options_set_torture, at a GC point.
  GRHEAP_COLLECTION_MARK_TORTURE  ///< The collection that ends a mark-step
                                  ///< torture cycle.
} GRHEAP_CollectionReason;

/**
 * @brief What a collection decided about weak references.
 *
 * A heap whose trigger is ::GRHEAP_TRIGGER_ALLOCATED decides weak references
 * only at some collections (::GRHEAP_Trigger says which), so that the
 * decision cannot depend on the host's timing. A heap with any other trigger
 * decides them at every collection.
 */
typedef enum {
  /** A heap that is not deterministic: weak references are decided. */
  GRHEAP_COLLECTION_FULL = 0,
  /** Deterministic, at a deciding point: weak references are decided by what
   *  the precise roots reach. */
  GRHEAP_COLLECTION_DECIDING,
  /** Deterministic, not a deciding point: every weak target a marked weak
   *  object names is held, and nothing is cleared. */
  GRHEAP_COLLECTION_HOLDING,
  /** Deterministic, at a deciding point, but the memory to keep the precise
   *  marks could not be had, so it held instead (always safe). Reported at
   *  the end only: the start reports ::GRHEAP_COLLECTION_DECIDING. */
  GRHEAP_COLLECTION_HOLDING_NO_MEMORY
} GRHEAP_CollectionKind;

/**
 * @brief What a collection report says. The heap fills it; a field added later
 *   goes at the end, and `size` says how much of it this library wrote.
 *
 * The counts are the heap's statistics (::grheap_stats) at the two edges, so a
 * host that sums the reports' differences gets the statistics' own deltas.
 */
typedef struct GRHEAP_CollectionReport {
  size_t size;                    ///< `sizeof(GRHEAP_CollectionReport)` as the
                                  ///< library was compiled.
  GRHEAP_CollectionPhase phase;
  GRHEAP_CollectionReason reason;
  GRHEAP_CollectionKind kind;     ///< At the start, what was asked for; at the
                                  ///< end, what was done.
  uint64_t sequence;              ///< 1 for the heap's first collection, and so
                                  ///< on: the `collections` statistic once this
                                  ///< one has finished.
  uint64_t live_objects_before;   ///< At the start.
  uint64_t live_bytes_before;     ///< At the start (cell bytes).
  uint64_t mapped_bytes_before;   ///< At the start.
  uint64_t live_objects_after;    ///< At the end; zero at the start.
  uint64_t live_bytes_after;      ///< At the end; zero at the start.
  uint64_t mapped_bytes_after;    ///< At the end; zero at the start.
  uint64_t objects_freed;         ///< At the end: the `frees` statistic's
                                  ///< increase; zero at the start.
  uint64_t weak_cleared;          ///< At the end: weak slots and ephemerons this
                                  ///< collection cleared; zero at the start.
  uint64_t duration_ns;           ///< At the end, by the clock
                                  ///< (::grheap_options_set_clock); zero with no
                                  ///< clock, and zero at the start.
} GRHEAP_CollectionReport;

/**
 * @brief The function a collection report is given to.
 *
 * It runs with the heap busy: allocating, collecting, or taking a handle or a
 * pin from it is refused, as from a `trace` function. Reading the heap's
 * statistics is allowed. It must not unwind out of the heap.
 *
 * @param report The report, valid only for the call.
 * @param user The pointer given with the function.
 */
typedef void (*GRHEAP_CollectionReportFn)(const GRHEAP_CollectionReport * report, void * user);

/**
 * @brief A clock: a monotonic count of nanoseconds, from any origin.
 *
 * @param user The pointer given with the function.
 * @return The time.
 */
typedef uint64_t (*GRHEAP_ClockFn)(void * user);

/**
 * @brief Asks for a report at the start and at the end of every collection
 *   (::GRHEAP_CollectionReport).
 *
 * With none set, a collection costs one untaken branch more at each edge, and
 * an allocation costs nothing. A heap in arena mode never collects, so it
 * never reports.
 *
 * @param options The object.
 * @param fn The function, or NULL for none.
 * @param user Passed to `fn`.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL options.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_collection_report(
    GRHEAP_Options * options, GRHEAP_CollectionReportFn fn, void * user);

/**
 * @brief The report function and its pointer.
 *
 * @param options The object.
 * @param out_fn Receives the function (NULL for none). May be NULL.
 * @param out_user Receives the pointer. May be NULL.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL options.
 */
GRHEAP_API GRHEAP_Result grheap_options_get_collection_report(
    const GRHEAP_Options * options, GRHEAP_CollectionReportFn * out_fn, void ** out_user);

/**
 * @brief Gives the heap a clock, for a report's duration.
 *
 * The heap reads no clock of its own: with none, the duration is zero, and a
 * deterministic run stays deterministic. The clock is read only when a report
 * function is set, twice per collection.
 *
 * @param options The object.
 * @param fn The clock, or NULL for none.
 * @param user Passed to `fn`.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL options.
 */
GRHEAP_API GRHEAP_Result grheap_options_set_clock(
    GRHEAP_Options * options, GRHEAP_ClockFn fn, void * user);

/**
 * @brief The clock and its pointer.
 *
 * @param options The object.
 * @param out_fn Receives the clock (NULL for none). May be NULL.
 * @param out_user Receives the pointer. May be NULL.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for NULL options.
 */
GRHEAP_API GRHEAP_Result grheap_options_get_clock(
    const GRHEAP_Options * options, GRHEAP_ClockFn * out_fn, void ** out_user);

/**
 * @brief Whether this library was built with the relocation torture (see
 *   relocate.h), which is a test-only mode and is absent from every normal
 *   build.
 *
 * A consumer that must run against a relocation build asks this of the heap it
 * linked and fails if the answer is false, rather than running unmoved and
 * passing for the wrong reason.
 *
 * @return True for a build made with `RELOCATE=yes`; false otherwise.
 */
GRHEAP_API bool grheap_relocation_available(void);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_OPTIONS_H */
