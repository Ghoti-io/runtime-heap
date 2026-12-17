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
 * @file type.h
 * @stability stable
 *
 * Object descriptions: how the heap learns what an object holds.
 *
 * Objects are described, never owned layouts (AD-11). The heap assumes no
 * object layout and no value encoding: a type names the object, says how big
 * it is by default, and optionally supplies a `trace` function that reports
 * each pointer slot of a payload, and a `destroy` function that releases
 * whatever the payload owns outside the heap. A type may also say that one
 * slot of its payload is a *weak cell* or a pair of slots an *ephemeron*
 * (::GRHEAP_WeakSpec), which the heap then handles itself.
 */

#ifndef GHOTI_IO_GRHEAP_TYPE_H
#define GHOTI_IO_GRHEAP_TYPE_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/core.h>
#include <ghoti.io/runtime-heap/options.h>

#include <ghoti.io/runtime-core/b/context.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief What a `trace` function reports its slots to. Opaque, and valid only
 *   for the duration of the call.
 */
typedef struct GRHEAP_Tracer GRHEAP_Tracer;

/**
 * @brief Reports every pointer slot of one object to the tracer.
 *
 * Call ::grheap_trace_slot for a slot holding a raw pointer and
 * ::grheap_trace_word for a slot holding an encoded value. Must not allocate
 * in the heap (that is refused with ::GRHEAP_ERR_INVALID), store, or run
 * guest code. It may be called more than once for one object in one
 * collection (when the mark stack overflows), so it must be idempotent. It
 * reads the object's own payload and memory the object owns, and no other heap
 * object: with barrier-verify on, it is also run on an object found dead, just
 * before that object's `destroy`, to drop the shadow of the slots it reports,
 * and by then the objects its neighbours pointed at may already have been
 * freed in the same sweep.
 *
 * When an image is taken, `trace` runs on a 16-aligned copy of the payload, not on
 * the heap object: it must read `payload` and what the object owns, as above, and
 * must not ask the heap about the pointer it was given (`grheap_size_of` and the
 * like refuse a copy). Every slot it does not report is copied as it is, so a
 * traced slot is the only kind of pointer a payload may hold.
 *
 * @param tracer The tracer.
 * @param payload The object's payload.
 */
typedef void (*GRHEAP_TraceFn)(GRHEAP_Tracer * tracer, void * payload);

/**
 * @brief Reports the slots `trace` reports that lie in one byte range of the
 *   payload, and no others (the optional `trace_range` member of a type).
 *
 * A slot lies in the range when its first byte is at an offset from `payload`
 * from `first_byte` to `last_byte`, both included. A slot `trace` reports
 * outside the payload (a buffer the object owns) lies in no range. Reporting
 * is as in `trace`: the same entries, the same codecs. A collector that
 * remembers which part of a large object was stored to (an old array that took
 * one young store) traces that part alone; without the member it calls `trace`
 * and keeps the slots in the range, which is correct and costs the whole
 * object. Barrier-verify compares the two over the whole payload at every
 * walk, and ::grheap_trace_range_check over each byte too.
 *
 * @param tracer The tracer.
 * @param payload The object's payload.
 * @param first_byte The first offset in the range.
 * @param last_byte The last offset in the range; at least `first_byte`, and
 *   below the payload's size.
 */
typedef void (*GRHEAP_TraceRangeFn)(GRHEAP_Tracer * tracer, void * payload,
    size_t first_byte, size_t last_byte);

/**
 * @brief Releases what the payload owns outside the heap.
 *
 * Plain C: it may not touch another heap object (which may already be
 * destroyed, in an unspecified order), and may not allocate in the heap
 * (refused with ::GRHEAP_ERR_INVALID). It cannot resurrect the object (AD-12).
 * It runs once per object: when a collection finds the object unreachable,
 * when an arena is reset, or when the context is destroyed, whichever comes
 * first.
 *
 * @param payload The object's payload; its memory is still valid.
 */
typedef void (*GRHEAP_DestroyFn)(void * payload);

/**
 * @brief Where a type's `snapshot` hook writes the extra bytes of one object
 *   into a heap image. Opaque; valid only for the duration of the call.
 */
typedef struct GRHEAP_ImageWriter GRHEAP_ImageWriter;

/** @brief Where a type's `restore` hook reads them back. Opaque; valid only for
 *   the duration of the call. */
typedef struct GRHEAP_ImageReader GRHEAP_ImageReader;

/**
 * @brief Prepares one object's payload for a heap image.
 *
 * An image holds no host pointer (AD-12). A type whose payload holds one (a
 * pointer to a library member, to a registry, to memory outside the heap) must
 * say what it points at by *name*, and clear the pointer: the hook is given a
 * *copy* of the payload, already byte-for-byte what the object holds, with
 * every slot `trace` reports already turned into an index, and it may change
 * that copy and write bytes of its own with ::grheap_image_writer_write. It
 * runs once per object in the image, in discovery order. It must not touch the
 * heap, the original object or the context's state.
 *
 * A type with neither this nor `restore` is copied verbatim, so its payload
 * must hold nothing but plain data and the slots `trace` reports.
 *
 * @param context The context the heap belongs to, for a hook that needs to
 *   find its engine.
 * @param payload The copy. Not the object.
 * @param writer Where the object's extra bytes go.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for an object that cannot be
 *   captured (a host value that is not named anywhere), which refuses the whole
 *   image; or ::GRHEAP_ERR_OOM and ::GRHEAP_ERR_LIMIT from the writer.
 */
typedef GRHEAP_Result (*GRHEAP_SnapshotFn)(
    GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer);

/**
 * @brief Rebuilds one object's host pointers from the bytes `snapshot` wrote.
 *
 * Called on the destination's new object, whose payload is the copy `snapshot`
 * left and whose reference slots are already patched. It resolves names to
 * pointers (the library, the member) and stores them, reading the bytes with
 * ::grheap_image_reader_read. It runs after every object of the image exists,
 * in the image's order, with the heap busy (an allocation is refused).
 *
 * If it fails the whole instantiation is undone, and the object's `destroy`
 * hook is run on whatever the payload then holds, so `restore` must leave a
 * payload that `destroy` can take (the pointers `snapshot` cleared are still
 * cleared until it stores a resolved one).
 *
 * @param context The destination context.
 * @param payload The new object's payload.
 * @param reader The bytes `snapshot` wrote for this object.
 * @param user The `user` of the ::GRHEAP_RestoreEnv the host passed.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a name that does not resolve
 *   at the destination, which refuses the restore.
 */
typedef GRHEAP_Result (*GRHEAP_RestoreFn)(GRCORE_Context * context,
    void * payload, GRHEAP_ImageReader * reader, void * user);

/* The heap, declared in heap.h, which includes this header. */
struct GRHEAP_Heap;

/** @brief What a weak spec describes. */
typedef enum {
  /** One slot, `target_offset`, that does not keep its target alive. */
  GRHEAP_WEAK_CELL = 0,
  /**
   * Two slots, `key_offset` and `value_offset`. The value is kept alive only
   * while the key is reachable by some other path (an ephemeron).
   */
  GRHEAP_EPHEMERON,
  /**
   * Many slots in one object: every 8 bytes from `target_offset` to the end of
   * the payload, one weak reference each. The count is the payload's size, so
   * a table is one object and its capacity is its size; an unused slot is 0.
   * A slot whose referent dies is cleared (set to 0) like a weak cell's, and
   * `cleared(payload)` is called once after the sweep, from which
   * ::grheap_weak_cleared_next lists the slots that were cleared, with no
   * allocation by the collector. The tail from `target_offset` must be a
   * whole number of slots (::GRHEAP_ERR_INVALID at allocation otherwise).
   */
  GRHEAP_WEAK_ARRAY,
  /**
   * Many slots in one object, as a weak array's, at a place the object itself
   * says: the type's `weak_range(payload, bytes, &first_offset, &count)`
   * (::GRHEAP_Type) names them, `count`
   * slots of the spec's width from `first_offset`. One heap type can then
   * serve objects whose layouts differ, such as the instances of every
   * host-defined type, each laid out as a header, its strong slots, its weak
   * slots and its raw bytes. A slot is judged, cleared and reported exactly as
   * a weak array's is, with indices counted from `first_offset`.
   *
   * `weak_range` is plain C: it reads the payload and nothing else, allocates
   * nothing, and answers the same while the object lives except where the
   * object changes the bytes it reads. A new object is zero-filled, so it
   * must name no slots (count 0) for zero bytes; the engine writes its
   * header, then stores the weak slots. A slot that leaves the range is a
   * reference leaving the traced set: store 0 into it first (barrier-verify
   * reports one that still held a value). A range that is not pointer-aligned
   * or does not lie inside the payload is taken as empty, and barrier-verify
   * reports it.
   */
  GRHEAP_WEAK_RANGE,
  /**
   * Many ephemerons in one object (an ephemeron table): from `target_offset`
   * to the end of the payload, pairs of slots of the spec's width, a key then
   * its value. Pair k's key is at `target_offset + 2 * k * width`. The tail
   * must be a whole number of pairs (::GRHEAP_ERR_INVALID at allocation
   * otherwise), and an unused pair has a null key. Each pair is exactly an
   * ephemeron: while the table is reachable, a pair whose key is reachable by
   * another path (or is an immediate) keeps its value, in the same fixpoint
   * as every single ephemeron, so a value of one pair may be the key of
   * another pair, of another table or of a single ephemeron. A pair whose key
   * dies has both slots set to 0. `cleared(heap, payload)` is called once
   * after the sweep if any pair was cleared, and ::grheap_weak_cleared_next
   * lists the pair indices, with no allocation by the collector. The slots
   * before `target_offset` are the engine's own (a count, a hash seed, its
   * tombstones), traced by `trace` or not as it chooses; `trace` never
   * reports a pair's slots. A table of N pairs is one object and one
   * registry entry, where N single ephemerons would be N of each.
   */
  GRHEAP_EPHEMERON_TABLE
} GRHEAP_WeakKind;

/**
 * @brief Where an object's weak range lies (::GRHEAP_WEAK_RANGE).
 *
 * @param payload The object.
 * @param bytes Its payload's size.
 * @param out_first_offset Receives the first slot's byte offset.
 * @param out_count Receives how many slots there are.
 */
typedef void (*GRHEAP_WeakRangeFn)(const void * payload, size_t bytes,
    size_t * out_first_offset, size_t * out_count);

/**
 * @brief Tells the heap that a type has a weak cell, an ephemeron or a weak
 *   array.
 *
 * The type's `trace` function must not report these slots: the heap handles
 * them. Every offset is in bytes from the start of the payload, 8-byte aligned,
 * and must lie inside the payload of every object allocated (a refusal with
 * ::GRHEAP_ERR_INVALID otherwise, at allocation). Write the slots with
 * ::grheap_store (or ::grheap_store_word when `encoded`) like any other.
 *
 * Collection, after marking: (1) for each live ephemeron whose key is marked,
 * the value is marked too, to a fixpoint; (2) each live weak cell whose target
 * is not marked has the slot set to NULL (word 0), and each live ephemeron
 * whose key is not marked has key and value set to NULL; (3) the sweep runs;
 * (4) then `cleared(payload)` is called once for every cell or ephemeron that
 * had a slot cleared, with the heap busy. A cell that is itself dead is
 * dropped without a call. A target that is pinned, or that a conservative
 * range found, is marked and so stays. A slot that is not NULL and does not
 * decode to the start of a live payload is counted in `invalid_pointers` and
 * cleared. An `encoded` slot whose word fails the codec's tag test is an
 * immediate value: it is left alone, and an ephemeron whose key is an
 * immediate keeps its value for as long as the ephemeron lives. Set an
 * ephemeron's key before its value: a value with a NULL key is cleared. (That
 * holds for raw-pointer slots. In an `encoded` slot a word that fails the tag
 * test is not a pointer but an immediate, which never dies, so an ephemeron
 * keyed by one keeps its value.)
 *
 * A weak array (::GRHEAP_WEAK_ARRAY) or a weak range (::GRHEAP_WEAK_RANGE) is
 * judged slot by slot as a weak cell is: each slot whose referent is not
 * marked is set to 0, and `cleared(heap, payload)` is called once if any was,
 * from which ::grheap_weak_cleared_next (weak.h) lists the indices. Read every weak slot with ::grheap_weak_read (weak.h), never by
 * a plain load.
 *
 * `cleared` is plain C, runs no guest code and may not allocate in the heap
 * (refused with ::GRHEAP_ERR_INVALID). It cannot resurrect anything (AD-12).
 * It is given the heap so that it can read the report with
 * ::grheap_weak_cleared_next. Anything a host must observe about a clearing
 * (an observer notification, say) is queued by it and run later, outside the
 * collection: nothing a host or a guest supplies runs at a GC.
 *
 * In an arena nothing is ever collected, so nothing is cleared.
 */
typedef struct GRHEAP_WeakSpec {
  GRHEAP_WeakKind kind;     ///< Which kind.
  size_t target_offset;     ///< GRHEAP_WEAK_CELL: the weak slot; GRHEAP_WEAK_ARRAY: the first; GRHEAP_EPHEMERON_TABLE: the first pair's key.
  size_t key_offset;        ///< GRHEAP_EPHEMERON: the key slot.
  size_t value_offset;      ///< GRHEAP_EPHEMERON: the value slot.
  bool encoded;             ///< Slots hold codec-encoded words, not pointers.
  /** Called after the sweep with the heap busy. May be NULL. */
  void (*cleared)(struct GRHEAP_Heap * heap, void * payload);
} GRHEAP_WeakSpec;

/** @brief What one field of a ::GRHEAP_Layout is. */
enum {
  /** An unsigned integer of 1, 2, 4 or 8 bytes, written little-endian. A
   *  traced slot is one of these, of the slot's own width. */
  GRHEAP_FIELD_UINT = 1,
  /** Bytes copied as they are, of any width: text, a hash, a byte array. */
  GRHEAP_FIELD_BYTES = 2,
  /** Padding, of any width: written as zero and restored as zero. */
  GRHEAP_FIELD_PAD = 3
};

/**
 * @brief One field of a payload's layout: where it starts, how wide it is,
 *   and what it is (`GRHEAP_FIELD_UINT`, `_BYTES` or `_PAD`).
 */
typedef struct GRHEAP_LayoutField {
  uint32_t offset; ///< From the start of the head, or of one element.
  uint16_t width;  ///< In bytes; at least one.
  uint16_t kind;   ///< `GRHEAP_FIELD_UINT`, `GRHEAP_FIELD_BYTES` or `GRHEAP_FIELD_PAD`.
} GRHEAP_LayoutField;

/**
 * @brief How a payload's bytes are laid out, so that a heap image can carry
 *   it between hosts of either byte order (image.h).
 *
 * A payload is a head of `head_size` bytes, then, when `element_size` is not
 * zero, any whole number of elements of `element_size` bytes each: the shape
 * of a struct with a flexible array member, which is how a string or an array
 * allocated with ::grheap_alloc_sized is laid out. With `element_size` zero
 * the payload is the head alone.
 *
 * The head's fields, in order of offset, must cover its bytes exactly once,
 * starting at 0 and ending at `head_size`, and the element's fields its
 * `element_size` bytes the same way: padding is a field too
 * (`GRHEAP_FIELD_PAD`), so a byte nobody described is an invalid layout
 * rather than a silent loss. ::grheap_type_valid checks all of it. Each slot
 * the type's `trace` reports, or its weak spec names, must be a
 * `GRHEAP_FIELD_UINT` of the slot's width: eight bytes for an encoded word,
 * a pointer's width for a raw pointer.
 *
 * What the fields mean stays the type's: a length or an index read out of a
 * restored payload is checked by the type's `restore` hook, because the heap
 * knows only where the bytes are.
 */
typedef struct GRHEAP_Layout {
  size_t head_size;                  ///< Bytes of the head; may be 0.
  const GRHEAP_LayoutField * head;   ///< `head_count` fields. NULL when `head_count` is 0.
  size_t head_count;                 ///< How many.
  size_t element_size;               ///< Bytes of one element; 0: no elements.
  const GRHEAP_LayoutField * element; ///< `element_count` fields. NULL when `element_count` is 0.
  size_t element_count;              ///< How many.
} GRHEAP_Layout;

/**
 * @brief A type descriptor. Define it `static` (or `const`) with
 *   ::GRHEAP_TYPE_INIT and allocate by address; it must outlive every object
 *   allocated with it.
 *
 * **The struct grows at the end, and `struct_size` says how far.** The rule is
 * runtime-core's `GRCORE_Key` (its header, `b/key.h`, has the argument and the
 * rejected alternatives). A type is defined by the embedder as a static
 * object, and it has grown twice (`weak`, then the two image hooks), each time
 * forcing an edit of every definition and, after a release, leaving a type
 * compiled before the member indistinguishable from one with garbage in it.
 * So the first member, `struct_size`, is the `sizeof(GRHEAP_Type)` of the
 * header the type was compiled against, ::GRHEAP_TYPE_INIT writes it, and a
 * member after `destroy` (`weak`, `snapshot`, `restore`) is read only where
 * `struct_size` covers it (::GRHEAP_TYPE_HAS), an absent one being NULL.
 * (`size` is taken: it is the payload's size, which is why this one is longer
 * than the others' `size`.) ::grheap_alloc and its relatives, and an image's
 * type resolver, refuse with ::GRHEAP_ERR_INVALID a type that
 * ::grheap_type_valid does not accept: a `struct_size` below
 * ::GRHEAP_TYPE_MIN_SIZE (which includes zero) or off the struct's alignment.
 * A larger `struct_size` is accepted and the members this library does not
 * know are ignored, so each future member must be one whose absence is a
 * defined degradation (a hook not run, no weak slot), never a requirement.
 */
typedef struct GRHEAP_Type {
  /**
   * `sizeof(GRHEAP_Type)` as the type's definer compiled it. Set by
   * ::GRHEAP_TYPE_INIT. Never write it by hand.
   */
  size_t struct_size;
  const char * name;      ///< For diagnostics. May be NULL.
  size_t size;            ///< Payload bytes ::grheap_alloc allocates.
  GRHEAP_TraceFn trace;   ///< Reports pointer slots. NULL: a leaf object.
  GRHEAP_DestroyFn destroy; ///< Releases external resources. May be NULL.
  /** A weak cell or ephemeron. May be NULL; absent (and so NULL) in a type
   *  whose `struct_size` ends before it. */
  const GRHEAP_WeakSpec * weak;
  /**
   * Prepares a payload for a heap image (image.h). May be NULL: the payload is
   * then copied as it is, and the type promises it holds no host pointer. A
   * type with a `weak` spec may be in an image: a take keeps each weak slot
   * whose target is in the image and writes the others cleared (and does not
   * report them to `cleared`, which a collection does), and a restore registers
   * the object. Absent (and so NULL) in a type whose `struct_size` ends before
   * it.
   */
  GRHEAP_SnapshotFn snapshot;
  /** Rebuilds the host pointers `snapshot` named. May be NULL; absent as
   *  `snapshot` is. */
  GRHEAP_RestoreFn restore;
  /**
   * How the encoded words this type's `trace` reports with
   * ::grheap_trace_word, and its weak spec's `encoded` slots, are decoded: the
   * codec of the engine whose value words the object holds. It must outlive
   * every object of the type. NULL, and absent in a type whose `struct_size`
   * ends before it, mean the heap's own codec (::GRHEAP_ValueCodec), so a type
   * written before this member existed keeps its meaning. A codec that is not
   * valid (::grcore_value_codec_valid) makes the type invalid. Several types
   * with different codecs may live in one heap: that is how engines with
   * different value words share it.
   */
  const GRHEAP_ValueCodec * codec;
  /**
   * Reports the slots of one byte range (::GRHEAP_TraceRangeFn). May be NULL,
   * and absent in a type whose `struct_size` ends before it: the heap then
   * runs `trace` and keeps what falls in the range. A type with this member
   * and no `trace` is invalid.
   */
  GRHEAP_TraceRangeFn trace_range;
  /**
   * Where an object's weak slots are, for a `weak` spec of kind
   * ::GRHEAP_WEAK_RANGE, which requires it (::GRHEAP_ERR_INVALID at
   * allocation otherwise). Read for no other kind. It is a member of the type
   * rather than of the spec because the spec's positional initialisers would
   * otherwise each have to grow. Absent, and so NULL, in a type whose
   * `struct_size` ends before it.
   */
  GRHEAP_WeakRangeFn weak_range;
  /**
   * The payload's layout (::GRHEAP_Layout), which makes the type's objects
   * portable in a heap image: their fields are written little-endian and
   * the layout itself is recorded, so they load on a host of either byte
   * order and of either word size wherever the destination type has the same
   * layout. NULL, and absent in a type whose `struct_size` ends before it:
   * the payload is written in the taking host's byte order, and a restore on
   * a host of another byte order or pointer width is refused naming the type.
   * A layout that ::grheap_type_valid does not accept makes the type invalid.
   */
  const GRHEAP_Layout * layout;
  /**
   * True only in a type ::GRHEAP_HOST_INSTANCE_TYPE (host.h) made, which is
   * how the heap knows one. Never write it by hand. It is a mark and not a
   * comparison of the type's hooks with the heap's own, because a hook's
   * address is not one value: a static initialiser in a program or library
   * linking the Windows DLL holds the address of an import thunk. Absent, and
   * so false, in a type whose `struct_size` ends before it.
   */
  bool host_instance;
} GRHEAP_Type;

/**
 * @brief The smallest `struct_size` a type may state: the layout through
 *   `destroy`, which is the layout before `weak` existed.
 */
#define GRHEAP_TYPE_MIN_SIZE                                                \
  (offsetof(GRHEAP_Type, destroy) + sizeof(((GRHEAP_Type *)0)->destroy))

/**
 * @brief The initialiser of a type:
 *   `GRHEAP_TYPE_INIT(name, size, trace, destroy, weak, snapshot, restore)`.
 *
 * Expands to a braced initialiser that begins with `sizeof(GRHEAP_Type)`, a
 * constant expression in C17 and C++20, and the members given are the ones
 * after `struct_size`, positionally, through `restore`. Give every one of
 * those, NULL where unused; `codec` is NULL (the heap's own codec) and so are
 * `trace_range`, `weak_range` and `layout`, and `host_instance` is false. A
 * type whose words use a codec of its own is made with
 * ::GRHEAP_TYPE_INIT_CODEC, and one that also traces a range with
 * ::GRHEAP_TYPE_INIT_RANGED.
 * @code
 * static const GRHEAP_Type node_type = GRHEAP_TYPE_INIT("node", sizeof(Node),
 *     node_trace, NULL, NULL, NULL, NULL);
 * @endcode
 */
#define GRHEAP_TYPE_INIT(...)                                               \
  { sizeof(GRHEAP_Type), __VA_ARGS__, NULL, NULL, NULL, NULL, false }

/**
 * @brief The initialiser of a type whose encoded words use a codec of its own:
 *   `GRHEAP_TYPE_INIT_CODEC(name, size, trace, destroy, weak, snapshot,
 *   restore, &codec)`. As ::GRHEAP_TYPE_INIT, with the codec last (NULL for
 *   the heap's).
 */
#define GRHEAP_TYPE_INIT_CODEC(...)                                         \
  { sizeof(GRHEAP_Type), __VA_ARGS__, NULL, NULL, NULL, false }

/**
 * @brief The initialiser of a type that traces a range:
 *   `GRHEAP_TYPE_INIT_RANGED(name, size, trace, destroy, weak, snapshot,
 *   restore, codec, trace_range)`.
 */
#define GRHEAP_TYPE_INIT_RANGED(...)                                        \
  { sizeof(GRHEAP_Type), __VA_ARGS__, NULL, NULL, false }

/**
 * @brief The initialiser of a type with every member but `host_instance`,
 *   positionally:
 *   `GRHEAP_TYPE_INIT_ALL(name, size, trace, destroy, weak, snapshot,
 *   restore, codec, trace_range, weak_range, layout)`. A type with a weak
 *   range, or a layout, is made with it.
 */
#define GRHEAP_TYPE_INIT_ALL(...) { sizeof(GRHEAP_Type), __VA_ARGS__, false }

/**
 * @brief Whether a type's `struct_size` covers a member, so that reading it is
 *   defined.
 *
 * @code
 * GRHEAP_TYPE_HAS(type, weak) && type->weak != NULL
 * @endcode
 */
#define GRHEAP_TYPE_HAS(type, member)                                       \
  ((type)->struct_size >= offsetof(GRHEAP_Type, member) +                   \
      sizeof((type)->member))

/**
 * @brief Whether a type is acceptable to allocate with (see ::GRHEAP_Type).
 *
 * @param type The type. NULL is not valid.
 * @return true when `struct_size` is at least ::GRHEAP_TYPE_MIN_SIZE and a
 *   multiple of the struct's alignment, the codec (if any) is valid, and the
 *   layout (if any) covers its head and its element exactly once with fields
 *   of a known kind (an unsigned integer of 1, 2, 4 or 8 bytes).
 */
GRHEAP_API bool grheap_type_valid(const GRHEAP_Type * type);

/**
 * @brief Reports a slot that holds a raw pointer to the start of another
 *   object's payload.
 *
 * NULL is allowed and ignored. Anything else must be exactly the start of the
 * payload of a live object of this heap: an interior pointer, a pointer one
 * past the end, a pointer to a freed object or to memory the heap does not
 * own is counted in the heap's `invalid_pointers` and skipped. Precise slots
 * are never guessed at; only a conservative range from a root source is.
 *
 * @param tracer The tracer given to the `trace` function. NULL is ignored.
 * @param slot The address of the slot. NULL is ignored.
 */
GRHEAP_API void grheap_trace_slot(GRHEAP_Tracer * tracer, void ** slot);

/**
 * @brief Reports a slot that holds an encoded value, which is decoded with
 *   the codec of the object whose `trace` is running: its type's `codec`, or
 *   the heap's own codec when the type names none (::GRHEAP_ValueCodec).
 *
 * A word that fails the codec's tag test is not a pointer and is ignored
 * without comment. A word that passes it must decode to the start of a live
 * object's payload, or is counted in `invalid_pointers` and skipped; an
 * address of zero is ignored.
 *
 * @param tracer The tracer given to the `trace` function. NULL is ignored.
 * @param slot The address of the slot. NULL is ignored.
 */
GRHEAP_API void grheap_trace_word(GRHEAP_Tracer * tracer, uint64_t * slot);

/**
 * @brief Reports a slot that holds an encoded value in a codec other than the
 *   one of the object's type: the slot's own.
 *
 * As ::grheap_trace_word, but the word is decoded (and, when an object moves,
 * rewritten) with `codec` instead of the type's. It is how an object of one
 * engine holds another engine's value words directly, a reference or an
 * immediate, with no box object: the slot is of that engine's kind, and the
 * type says so at each call. Every mode of the heap honors it, a heap image
 * records the codec of such a slot and rebuilds the word with it, and it costs the mark loop nothing
 * beyond ::grheap_trace_word.
 *
 * @param tracer The tracer given to the `trace` function. NULL is ignored.
 * @param slot The address of the slot. NULL is ignored.
 * @param codec A valid codec (grcore_value_codec_valid) that outlives the
 *   call. NULL or an invalid one is ignored: the slot is not reported, which
 *   is a defect the caller sees as a lost object.
 */
GRHEAP_API void grheap_trace_word_with(
    GRHEAP_Tracer * tracer, uint64_t * slot, const GRHEAP_ValueCodec * codec);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_TYPE_H */
