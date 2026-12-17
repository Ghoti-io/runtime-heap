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
 * @file host.h
 * @stability stable
 *
 * The instance of a host-defined type (runtime-core's `GRCORE_HostType`) as
 * an object of this heap: one layout and one set of hooks, so that every
 * engine's instances are the same objects and are collected, finalized and
 * written into an image the same way.
 *
 * **Layout.** An instance is a ::GRHEAP_HostInstance: a word and flags that
 * belong to the engine, flags that belong to the heap, its slot and weak-slot
 * counts, the type, then `slot_count` value words in the engine's codec, then
 * `byte_count` raw bytes. The counts are copied from the type because an
 * image holds no type pointer and patches the slots before the type is
 * resolved, so the trace cannot read them from the type.
 * The slots are placed by `grcore_host_type_slot_place` (strong first, the
 * weak ones after them as one run). The engine word comes first so that an
 * engine whose objects all begin with a kind word keeps that rule.
 *
 * **Tracing.** The strong slots are traced with the heap type's codec. The weak
 * slots are the object's weak range (::GRHEAP_WEAK_RANGE): a collection clears
 * one whose referent nothing else holds, and they are read with
 * ::grheap_weak_read_word. The raw bytes are never traced: a reference kept
 * only there is not a reference, and its referent is collected.
 *
 * **Torture.** An instance made while the heap's GC torture is on carries a
 * canary after its raw bytes. Every marking trace checks the canary and scans
 * the raw bytes, as aligned 8-byte words, for a word that decodes in the
 * codec to the payload of a live object of this heap. Each finding is counted
 * (`host_canary_violations`, `host_stray_words` in ::GRHEAP_Stats) and, under
 * ::GRHEAP_VERIFY_ABORT, aborts naming the type. Plain data can decode to a
 * live object by chance, so the scan is an instrument of torture runs only.
 *
 * **Finalizing.** When an instance of a type with a finalizer dies, its type
 * pointer and every slot are cleared and the finalizer is called with the
 * type and the instance's raw bytes, detached from it: nothing of the instance
 * can be reached through them, and they are gone when it returns. It runs in
 * the sweep with the heap busy, so it can neither allocate nor reach another
 * object; it may release host memory the bytes name.
 *
 * **Images.** An instance is written with its type's name and version and its
 * raw bytes in the type's `encode` form; a type with raw bytes and no `encode`
 * is refused from an image, because its bytes may name host addresses. A
 * restore resolves the name and version in the destination heap's registry
 * (::grheap_host_type_register), refuses one that is not there or whose slot
 * or byte counts or weak slots differ, and rebuilds the bytes with `decode`.
 *
 * **The engine owns the heap types.** An image resolves heap types by name
 * through the host's resolver, so the heap types are the engine's static
 * objects, made with ::GRHEAP_HOST_INSTANCE_TYPE from this header's hooks. An
 * engine with one codec needs at most four: with and without a finalizer, and
 * with and without weak slots.
 */

#ifndef GHOTI_IO_GRHEAP_HOST_H
#define GHOTI_IO_GRHEAP_HOST_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-core/b/hosttype.h>
#include <ghoti.io/runtime-heap/heap.h>
#include <ghoti.io/runtime-heap/type.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief ::GRHEAP_HostInstance::heap_flags: a torture canary follows the raw bytes. */
#define GRHEAP_HOST_CANARY 0x1u

/** @brief The bytes of the canary. */
#define GRHEAP_HOST_CANARY_BYTES 16u

/** @brief The byte the canary is filled with. */
#define GRHEAP_HOST_CANARY_BYTE 0xC5u

/**
 * @brief The header of an instance of a host-defined type. See the file notes.
 *
 * The value words begin ::GRHEAP_HOST_HEADER_BYTES past it on every target
 * (found with ::grheap_host_instance_words), then the raw bytes. The struct
 * has no array member, so C++ can include it.
 */
typedef struct GRHEAP_HostInstance {
  uint32_t engine_word;          ///< The engine's (its object kind); never read here.
  uint16_t engine_flags;         ///< The engine's, per instance; never read here.
  uint16_t heap_flags;           ///< The heap's: ::GRHEAP_HOST_CANARY.
  uint32_t slot_count;           ///< The type's, copied: what the trace reads.
  uint32_t weak_count;           ///< The type's weak slots, copied: the weak range.
  const GRCORE_HostType * type;  ///< Registered with the heap; NULL once finalized.
} GRHEAP_HostInstance;

/** @brief Where the value words begin: the header rounded up to 8 bytes (24). */
#define GRHEAP_HOST_HEADER_BYTES                                             \
  ((sizeof(GRHEAP_HostInstance) + 7u) & ~(size_t)7u)

/**
 * @brief The instance's value words, in placement order (strong, then weak),
 *   followed by its raw bytes.
 */
static inline uint64_t * grheap_host_instance_words(GRHEAP_HostInstance * instance) {
  return (uint64_t *)(void *)((unsigned char *)instance + GRHEAP_HOST_HEADER_BYTES);
}

/** @brief The trace hook of an instance (strong slots; torture checks). */
GRHEAP_API void grheap_host_instance_trace(GRHEAP_Tracer * tracer, void * payload);

/** @brief The destroy hook of an instance of a type with a finalizer. */
GRHEAP_API void grheap_host_instance_destroy(void * payload);

/** @brief The weak range of an instance: its trailing weak slots. */
GRHEAP_API void grheap_host_instance_weak_range(const void * payload,
    size_t bytes, size_t * out_first_offset, size_t * out_count);

/** @brief The image hook of an instance (see the file notes). */
GRHEAP_API GRHEAP_Result grheap_host_instance_snapshot(
    GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer);

/** @brief The restore hook of an instance (see the file notes). */
GRHEAP_API GRHEAP_Result grheap_host_instance_restore(GRCORE_Context * context,
    void * payload, GRHEAP_ImageReader * reader, void * user);

/**
 * @brief The initialiser of an engine's heap type for instances:
 *   `GRHEAP_HOST_INSTANCE_TYPE(name, codec, finalizable, weak_spec)`.
 *
 * `name` is the heap type's name (unique in the heap, as every type's is),
 * `codec` the engine's value codec (NULL for the heap's), `finalizable` true
 * for the heap type of instances whose type has a finalizer, and `weak_spec`
 * NULL or the engine's spec of kind ::GRHEAP_WEAK_RANGE with `encoded` set
 * (its `cleared` is the engine's), for instances whose type has weak slots.
 * ::grheap_host_instance_alloc refuses a heap type that does not fit the host
 * type, and any type this macro did not make: the macro sets the type's
 * `host_instance` mark. The `layout` member is NULL here, and the heap lays
 * instances out itself, since it defines their payload: an image of them reads
 * on any byte order and pointer width, as far as the host type's `encode` is
 * portable.
 */
#define GRHEAP_HOST_INSTANCE_TYPE(name, codec, finalizable, weak_spec)       \
  { sizeof(GRHEAP_Type), name, sizeof(GRHEAP_HostInstance),                 \
      grheap_host_instance_trace,                                            \
      (finalizable) ? grheap_host_instance_destroy : NULL, weak_spec,        \
      grheap_host_instance_snapshot, grheap_host_instance_restore, codec,    \
      NULL, grheap_host_instance_weak_range, NULL, true }

/**
 * @brief Registers a host type with the heap, which is what an instance may be
 *   made of and what an image restore resolves an instance's type to.
 *
 * The type stays registered, and must stay alive, as long as the heap: it
 * outlives every instance and every finalizer. Owner thread only.
 *
 * @param heap The heap.
 * @param type The type; checked with `grcore_host_type_check`.
 * @return ::GRHEAP_OK, also when the same pointer is already registered;
 *   ::GRHEAP_ERR_INVALID for NULL, a header the check refuses, another
 *   header already registered under the same name and version, or a call off
 *   the owner thread or while the heap is busy; ::GRHEAP_ERR_OOM.
 */
GRHEAP_API GRHEAP_Result grheap_host_type_register(
    GRHEAP_Heap * heap, const GRCORE_HostType * type);

/**
 * @brief Has the heap run `release(user)` once, when it is destroyed and after
 *   every finalizer, for whatever a registered type is made of.
 *
 * A registered type must stay alive as long as the heap, finalizers included
 * (::grheap_host_type_register). An engine whose types live in a structure it
 * owns cannot free that structure in its own key's destructor: a context
 * destroys its keys in reverse registration order, and the heap's key is
 * registered before an engine's. It hands the structure to the heap here,
 * which lets it go after its last finalizer has read its type. Releases run
 * last in, first out. A release must not call the heap. They stay held across
 * ::grheap_arena_reset, which runs finalizers but keeps the heap.
 *
 * @param heap The heap, on the owner thread and not busy.
 * @param release What to run. Must not be NULL.
 * @param user Its argument.
 * @return ::GRHEAP_OK, in which case `release` will run exactly once;
 *   ::GRHEAP_ERR_INVALID for NULL or a call off the owner thread or while the
 *   heap is busy; ::GRHEAP_ERR_OOM, in which case it never runs and the caller
 *   still owns what it would have released.
 */
GRHEAP_API GRHEAP_Result grheap_host_type_hold(
    GRHEAP_Heap * heap, void (*release)(void * user), void * user);

/**
 * @brief The registered type of a name and version.
 *
 * @return The type, or NULL when none is registered (or for NULL arguments).
 */
GRHEAP_API const GRCORE_HostType * grheap_host_type_find(
    const GRHEAP_Heap * heap, const char * name, uint32_t version);

/**
 * @brief Makes an instance: every slot null (the word 0), every raw byte zero.
 *
 * A GC point, as every allocation is.
 *
 * @param heap The heap.
 * @param heap_type The engine's heap type (::GRHEAP_HOST_INSTANCE_TYPE): its
 *   hooks are this header's, its destroy hook is set exactly when `type` has
 *   a finalizer, and its weak spec is an encoded ::GRHEAP_WEAK_RANGE exactly
 *   when `type` has weak slots.
 * @param type A type registered with `heap`.
 * @param engine_word Stored in the instance's `engine_word`.
 * @param out_instance Receives the instance. Written only on success.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for NULL, a type not registered,
 *   or a heap type that does not fit; otherwise as ::grheap_alloc_sized.
 */
GRHEAP_API GRHEAP_Result grheap_host_instance_alloc(GRHEAP_Heap * heap,
    const GRHEAP_Type * heap_type, const GRCORE_HostType * type,
    uint32_t engine_word, GRHEAP_HostInstance ** out_instance);

/**
 * @brief The slot of a declared index, placed by `grcore_host_type_slot_place`.
 *
 * Write it with the heap's store barrier (::grheap_store_word); read a weak
 * one with ::grheap_weak_read_word.
 *
 * @return The slot; NULL for NULL, a finalized instance or an index at or
 *   past `slot_count`.
 */
GRHEAP_API uint64_t * grheap_host_instance_slot(
    GRHEAP_HostInstance * instance, uint32_t index);

/**
 * @brief The raw bytes, `type->byte_count` long.
 *
 * @return Their address; NULL for NULL or a finalized instance.
 */
GRHEAP_API void * grheap_host_instance_bytes(GRHEAP_HostInstance * instance);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_HOST_H */
