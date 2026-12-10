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
 * @file image.h
 * @stability stable
 *
 * Heap images: a frozen, shareable copy of the objects a context can reach,
 * and what a context snapshot carries for the heap.
 *
 * An image is *data about objects*, not a copy of memory. It holds, for every
 * object reachable from the context's root sources, the type's *name*, the
 * payload bytes with every slot the type's `trace` reports turned into an
 * *index* into the image, the stable ID if the object had one, and whatever
 * extra bytes the type's `snapshot` hook wrote for a host pointer it cleared
 * (type.h). It also holds, for every precise root slot the context's sources
 * report, either a plain word or an index. It holds no address of any kind, so
 * an image can be restored into any heap in any process layout, any number of
 * times, concurrently, and may outlive the heap it came from.
 *
 * It is made by the same walk the collector trusts: the roots a context's
 * sources report, and each type's `trace`. A type that is correct for the
 * collector is correct for an image; the one new duty is naming what is not
 * heap.
 *
 * **An image is its bytes.** One canonical form, which ::grheap_image_bytes
 * lends out and ::grheap_image_from_bytes reads back, checking all of it before
 * an image exists: a prefix (`"GRHIMAG\1"`, kind, version, producer and the
 * build identity of this library), then fixed-width little-endian records.
 * No struct is written as memory. Another kind, a later version, another
 * producer or another build is ::GRHEAP_ERR_UNSUPPORTED; bytes that break the
 * format are ::GRHEAP_ERR_CORRUPT; more than ::GRHEAP_IMAGE_MAX_OBJECTS
 * objects or ::GRHEAP_IMAGE_MAX_BYTES bytes is ::GRHEAP_ERR_LIMIT.
 *
 * **Portability is the type's choice.** A type with a layout (type.h,
 * ::GRHEAP_Layout) has its fields written little-endian and its layout
 * recorded, so its objects load on a host of either byte order and either word
 * size wherever the destination's type of that name has the same layout. A
 * type without one is written in the taking host's byte order; restoring it on
 * a host of another byte order or pointer width is ::GRHEAP_ERR_UNSUPPORTED,
 * and ::grheap_image_failure names the type. The extra bytes a laid-out type's
 * `snapshot` hook writes are portable only if it writes them with the
 * fixed-width helpers (::grheap_image_writer_u64 and its relatives).
 *
 * **What a restore trusts.** The bytes are checked structurally before anything
 * is read through them: every offset, count and index is in bounds, a type name
 * resolves, no two objects share a stable ID, and a refused image leaves the heap
 * as it was (a test flips every byte of an image three ways, and the sanitizer
 * arms run it). What the bytes *mean* to a type is the type's: a payload word a
 * type's `trace` or `restore` assumes holds a pointer, a length or an enum is not
 * checked here, and a type whose code relies on more than its own `restore` hook
 * verifies must not be restored from a source that is not the one that took the
 * image.
 *
 * **What refuses a take.** Each is ::GRHEAP_ERR_INVALID, and nothing changes:
 * a registered root slot (a C pointer the heap cannot rewrite), a handle, a
 * pin, a conservative range that a root source
 * reports as non-empty, an object whose type has no name or shares a name with
 * a different type, a slot reported outside its payload, a pointer word that
 * the heap's codec cannot encode back, and a hook that refuses. Roots and
 * stable IDs that name a collected object are not in the image.
 *
 * **Weak cells and ephemerons.** A weak slot is not a strong reference, so
 * what it names is in the image only if something else reaches it. A weak cell
 * whose target is in the image keeps its slot; one whose target is not is
 * written cleared (word zero), as a collection would have cleared it. An
 * ephemeron's value is in the image only while its key is, or when its key is
 * an immediate; a null key, or one that is not a live object, clears both. The
 * value can bring objects in that reach other keys, so this is resolved to a
 * fixpoint. A restore registers the weak objects it makes, so the first
 * collection judges them like any other; no `cleared` callback runs at take or
 * restore.
 *
 * **Instantiating.** ::grheap_image_instantiate makes a fresh object for each
 * entry, through the heap's own allocator and the context's memory budget,
 * resolves the type names through a host callback, patches every slot, runs the
 * types' `restore` hooks, restores the stable IDs and the next ID to issue (so
 * a later ID cannot collide), and writes the root slots by enumerating the
 * context's root sources again, which must report the same number of slots as
 * at the take. It is refused into a heap that already holds objects or IDs.
 * Any failure leaves a collected heap as it was: no object, ID, weak entry or
 * mapping stays, and the allocator holds the blocks and bytes it held before
 * (only the running counts of allocations and frees record the attempt). An
 * arena heap cannot
 * give single objects back, so after a failed restore it keeps the cells (and
 * their accounting) the restore had made; they are unreachable, and a retry
 * needs a fresh heap or ::grheap_arena_reset.
 *
 * The collector is unchanged: torture and barrier-verify run over a restored
 * heap as over any other (every restored reference slot is recorded as stored
 * through the barrier).
 *
 * Threads: taking and instantiating are the heap's owner's. An image's retain,
 * release and queries are safe from any thread.
 */

#ifndef GHOTI_IO_GRHEAP_IMAGE_H
#define GHOTI_IO_GRHEAP_IMAGE_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/allocator.h>
#include <ghoti.io/runtime-heap/core.h>
#include <ghoti.io/runtime-heap/heap.h>
#include <ghoti.io/runtime-heap/type.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief An immutable, reference-counted heap image. Opaque. */
typedef struct GRHEAP_Image GRHEAP_Image;

/** @brief The most objects an image may hold; a take or a read of more is
 *   ::GRHEAP_ERR_LIMIT. A guard against a hostile count, far above any real
 *   heap's object count. */
#define GRHEAP_IMAGE_MAX_OBJECTS (UINT64_C(1) << 28)

/** @brief The most bytes an image may be; a take or a read of more is
 *   ::GRHEAP_ERR_LIMIT. */
#define GRHEAP_IMAGE_MAX_BYTES (UINT64_C(1) << 36)

/**
 * @brief Why the last take or restore of an image on a heap failed.
 *
 * Kept by the heap, because a refusal can be about one type, and the context
 * snapshot's own failure record (runtime-core) names only the heap's key.
 */
typedef struct GRHEAP_ImageFailure {
  /** ::GRHEAP_OK when the last one succeeded, or none has run. */
  GRHEAP_Result result;
  /** The name of the type refused, valid as long as the type is; for a
   *  name the destination did not resolve, a copy the heap keeps until its
   *  next take or restore; NULL when the failure is about no one type, or
   *  when that copy could not be allocated. */
  const char * type;
  /** A static sentence, or NULL. */
  const char * reason;
  /** The name of an external reference the destination did not resolve
   *  (::grheap_image_instantiate_subgraph): a copy the heap keeps until its
   *  next take or restore, `external_length` bytes that may hold any byte; NULL
   *  otherwise, or when the copy could not be allocated. */
  const char * external;
  size_t external_length; ///< The length of `external`; zero when it is NULL.
} GRHEAP_ImageFailure;

/**
 * @brief The failure record of the last ::grheap_image_take,
 *   ::grheap_image_instantiate, or context snapshot or restore through the
 *   heap's key, on this heap. Each of those clears it when it starts.
 *
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for a NULL argument.
 */
GRHEAP_API GRHEAP_Result grheap_image_failure(
    const GRHEAP_Heap * heap, GRHEAP_ImageFailure * out_failure);

/**
 * @brief Makes an image from bytes ::grheap_image_bytes gave out, copying them
 *   and checking every part of the image that does not need a heap: the
 *   prefix, every offset, count and index, every name and every recorded
 *   layout.
 *
 * @param bytes The bytes; any alignment.
 * @param size Their length.
 * @param allocator Allocates the image; NULL means the default.
 * @param out_image Receives the image with a count of one. Written only on
 *   success.
 * @param out_reason Receives a static sentence on failure; may be NULL.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_CORRUPT, ::GRHEAP_ERR_UNSUPPORTED or
 *   ::GRHEAP_ERR_LIMIT as above; ::GRHEAP_ERR_INVALID for a NULL argument;
 *   ::GRHEAP_ERR_OOM.
 */
GRHEAP_API GRHEAP_Result grheap_image_from_bytes(const void * bytes, size_t size,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image,
    const char ** out_reason);

/** @brief The name the heap's key goes by in a context snapshot (the
 *   environment lookup of `grcore_context_restore` is asked for it). */
#define GRHEAP_SNAPSHOT_KEY_NAME "runtime-heap"

/**
 * @brief Finds the destination's type of a name, for an image restored into a
 *   heap.
 *
 * A type is identified across heaps by its `name`, which is why a type that is
 * to be in an image must have one and share it with no other.
 *
 * @param user The environment's `user`.
 * @param name The name an object was allocated under.
 * @return The type, or NULL if the destination has none of that name (which
 *   refuses the restore).
 */
typedef const GRHEAP_Type * (*GRHEAP_TypeResolver)(
    void * user, const char * name);

/**
 * @brief Finds the destination's object for an external reference of a
 *   subgraph image (::grheap_image_take_subgraph).
 *
 * @param user The environment's `user`.
 * @param name The name the source's `external` gave; any bytes.
 * @param length Its length, at least one.
 * @return A live object of the destination heap, or NULL if there is none of
 *   that name (which refuses the restore). The object must not be one the
 *   restore is making.
 */
typedef void * (*GRHEAP_ExternalResolver)(
    void * user, const void * name, size_t length);
/* The resolver is a parameter of ::grheap_image_instantiate_subgraph, not a
 * member of ::GRHEAP_RestoreEnv: only that call reads it, and a parameter
 * cannot be silently absent where it is needed. */

/**
 * @brief What the host supplies to an instantiation: how to find the types by
 *   name, and the `user` its `restore` hooks and resolver are given. Define it
 *   with ::GRHEAP_RESTORE_ENV_INIT.
 *
 * This is also the environment the heap's key is given in a context restore
 * (see ::GRHEAP_SNAPSHOT_KEY_NAME).
 *
 * **The struct grows at the end, and `size` says how far.** The rule is
 * runtime-core's `GRCORE_Key` (`b/key.h` has the argument and the rejected
 * alternatives), applied to a struct the host fills in and the heap reads: the
 * first member, `size`, is the `sizeof(GRHEAP_RestoreEnv)` of the header the
 * host compiled against, ::GRHEAP_RESTORE_ENV_INIT writes it, and a member
 * added after `user` is read only where `size` covers it, an absent one being
 * NULL. No such member exists yet, so ::GRHEAP_RESTORE_ENV_MIN_SIZE is the
 * whole struct. (A subgraph's external resolver is not one: it is a parameter
 * of the one call that reads it, ::grheap_image_instantiate_subgraph.) ::grheap_image_instantiate and the context restore refuse with
 * ::GRHEAP_ERR_INVALID an environment that ::grheap_restore_env_valid does not
 * accept; a larger `size` is accepted and the unknown tail ignored.
 */
typedef struct GRHEAP_RestoreEnv {
  /**
   * `sizeof(GRHEAP_RestoreEnv)` as the host compiled it. Set by
   * ::GRHEAP_RESTORE_ENV_INIT. Never write it by hand.
   */
  size_t size;
  GRHEAP_TypeResolver resolve; ///< Required.
  void * user;                 ///< Handed to `resolve` and to every `restore`.
} GRHEAP_RestoreEnv;

/** @brief The smallest `size` an environment may state: the layout through
 *   `user`, which is every member there is. */
#define GRHEAP_RESTORE_ENV_MIN_SIZE                                         \
  (offsetof(GRHEAP_RestoreEnv, user) +                                      \
      sizeof(((GRHEAP_RestoreEnv *)0)->user))

/** @brief The initialiser of a restore environment:
 *   `GRHEAP_RESTORE_ENV_INIT(resolve, user)`. Begins with
 *   `sizeof(GRHEAP_RestoreEnv)`. */
#define GRHEAP_RESTORE_ENV_INIT(...) { sizeof(GRHEAP_RestoreEnv), __VA_ARGS__ }

/** @brief Whether an environment's `size` covers a member, so that reading it
 *   is defined. */
#define GRHEAP_RESTORE_ENV_HAS(env, member)                                 \
  ((env)->size >= offsetof(GRHEAP_RestoreEnv, member) + sizeof((env)->member))

/**
 * @brief Whether a restore environment is acceptable (see
 *   ::GRHEAP_RestoreEnv).
 *
 * @param env The environment. NULL is not valid.
 * @return true when `size` is at least ::GRHEAP_RESTORE_ENV_MIN_SIZE and a
 *   multiple of the struct's alignment.
 */
GRHEAP_API bool grheap_restore_env_valid(const GRHEAP_RestoreEnv * env);

/**
 * @brief Takes an image of the objects reachable from the context's roots.
 *
 * @param heap The heap. The caller must own it, and it must not be inside a
 *   collection, a `trace` or a `destroy` function.
 * @param allocator Allocates the image, which keeps a copy of it; NULL means
 *   the default. It is not the context's: an image may outlive the context.
 * @param out_image Receives the image with a count of one. Written only on
 *   success.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, a non-owner, a
 *   busy heap, or any of the refusals above, or an object whose size its
 *   type's layout cannot describe, or a slot that is not an integer field of
 *   its width in that layout (::grheap_image_failure names the type);
 *   ::GRHEAP_ERR_OOM or ::GRHEAP_ERR_LIMIT when the allocator refused or the
 *   image would pass ::GRHEAP_IMAGE_MAX_OBJECTS or ::GRHEAP_IMAGE_MAX_BYTES.
 *   Nothing is changed and nothing is left allocated.
 */
GRHEAP_API GRHEAP_Result grheap_image_take(GRHEAP_Heap * heap,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image);

/**
 * @brief Restores an image into an empty heap.
 *
 * @param heap The heap. The caller must own it; it holds no object and no
 *   stable ID, its value codec equals the image's, and the context's root
 *   sources report as many precise slots as they did at the take and no
 *   conservative range.
 * @param image The image.
 * @param env The resolver and `user`; valid (::grheap_restore_env_valid).
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, an invalid
 *   environment (`size`), a non-owner, a
 *   heap that is not empty or busy, an image of a subgraph (which only
 *   ::grheap_image_instantiate_subgraph reads), a codec or root layout that differs, a type
 *   name `env->resolve` does not know, a resolved type that is invalid
 *   (::grheap_type_valid) or has a `weak` spec or
 *   is given extra bytes it has no `restore` for, or a `restore` hook that
 *   refuses; ::GRHEAP_ERR_UNSUPPORTED for a type the destination lays out
 *   differently from the image, or a host-order type from a host of another
 *   byte order or pointer width (::grheap_image_failure names the type);
 *   ::GRHEAP_ERR_CORRUPT for bytes that break the format (an image made by
 *   ::grheap_image_from_bytes has none); ::GRHEAP_ERR_LIMIT when the
 *   context's memory budget refused;
 *   ::GRHEAP_ERR_OOM for any other allocation failure. On any failure a
 *   collected heap is as it was (an arena heap keeps the unreachable cells).
 */
GRHEAP_API GRHEAP_Result grheap_image_instantiate(GRHEAP_Heap * heap,
    const GRHEAP_Image * image, const GRHEAP_RestoreEnv * env);

/**
 * @brief Says which objects a subgraph image names instead of carrying.
 *
 * @param user The environment's `user`.
 * @param object A live object the subgraph references.
 * @param out_name Receives the name, when the object is external: any bytes,
 *   read before the call returns. Two external objects must not share a name.
 * @param out_length Receives its length, from 1 to
 *   ::GRHEAP_IMAGE_MAX_EXTERNAL_NAME.
 * @return true if the object is external: the image records its name, and
 *   does not walk it.
 */
typedef bool (*GRHEAP_ExternalFn)(
    void * user, void * object, const void ** out_name, size_t * out_length);

/** @brief The longest name an external reference may have. */
#define GRHEAP_IMAGE_MAX_EXTERNAL_NAME ((size_t)65535)

/**
 * @brief What the host supplies to a subgraph take. Define it with
 *   ::GRHEAP_SUBGRAPH_ENV_INIT; it grows at the end as ::GRHEAP_RestoreEnv does.
 */
typedef struct GRHEAP_SubgraphEnv {
  /** `sizeof(GRHEAP_SubgraphEnv)` as the host compiled it. Never by hand. */
  size_t size;
  GRHEAP_ExternalFn external; ///< May be NULL: nothing is external.
  void * user;                ///< Handed to `external`.
} GRHEAP_SubgraphEnv;

/** @brief The initialiser: `GRHEAP_SUBGRAPH_ENV_INIT(external, user)`. */
#define GRHEAP_SUBGRAPH_ENV_INIT(...) { sizeof(GRHEAP_SubgraphEnv), __VA_ARGS__ }

/**
 * @brief Takes an image of the objects reachable from stated roots, to be
 *   merged into a heap that already holds objects
 *   (::grheap_image_instantiate_subgraph).
 *
 * The walk is the whole-heap take's, from `roots` instead of the context's
 * root sources, and it stops at every object `env->external` names: a slot
 * that references one is recorded by that name, strong or weak. A weak slot
 * whose target is neither in the image nor external is written cleared, as in
 * ::grheap_image_take. Registered roots, handles and pins do not refuse it:
 * the roots are stated. The image records which objects had a stable ID and
 * the identity hash each answered with, so that a merged object keeps its
 * hash under a fresh ID.
 *
 * @param heap The heap. The caller must own it, and it must not be inside a
 *   collection, a `trace` or a `destroy` function.
 * @param roots `nroots` live objects of the heap, none of them external; the
 *   same object may appear twice.
 * @param nroots At least one.
 * @param env The external test; NULL means nothing is external.
 * @param allocator As ::grheap_image_take's.
 * @param out_image Receives the image with a count of one. Written only on
 *   success.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, zero roots, a
 *   root that is not a live object or is external, two external objects with
 *   one name, a name that is empty or longer than
 *   ::GRHEAP_IMAGE_MAX_EXTERNAL_NAME, an environment whose `size` is not
 *   valid, or any type refusal of ::grheap_image_take; ::GRHEAP_ERR_OOM or
 *   ::GRHEAP_ERR_LIMIT as there. Nothing is changed and nothing is left
 *   allocated.
 */
GRHEAP_API GRHEAP_Result grheap_image_take_subgraph(GRHEAP_Heap * heap,
    void * const * roots, size_t nroots, const GRHEAP_SubgraphEnv * env,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image);

/**
 * @brief Makes a subgraph image's objects in a heap that may already hold
 *   objects, and returns its roots.
 *
 * Every external name is resolved through `resolve_external` before
 * anything is made. Each object that had a stable ID gets the heap's next one
 * and keeps the identity hash it had (::grheap_identity_hash), so a hashed
 * container among the objects stays valid. The new objects are reachable only
 * through `out_roots` until the caller stores them: root them before the
 * heap's next allocation, which may collect.
 *
 * @param heap The heap. The caller must own it; its value codec equals the
 *   image's for every type; no restore is between its two phases.
 * @param image A subgraph image.
 * @param env The type resolver and `user`; valid (::grheap_restore_env_valid).
 * @param resolve_external Resolves the external names, given `env->user`; may
 *   be NULL only for an image without one.
 * @param out_roots Receives the `nroots` roots in the order they were stated.
 *   Written only on success.
 * @param nroots The image's root count (::grheap_image_root_count).
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, an image of
 *   a whole heap, a root count that differs, a missing `resolve_external`, a
 *   name it does not resolve to a live object of this heap
 *   (::grheap_image_failure names it), or any refusal of
 *   ::grheap_image_instantiate about types and hooks; ::GRHEAP_ERR_UNSUPPORTED,
 *   ::GRHEAP_ERR_CORRUPT, ::GRHEAP_ERR_LIMIT and ::GRHEAP_ERR_OOM as there. On
 *   any failure a collected heap is as it was: its objects, IDs and weak
 *   registrations (an arena heap keeps the unreachable cells).
 */
GRHEAP_API GRHEAP_Result grheap_image_instantiate_subgraph(GRHEAP_Heap * heap,
    const GRHEAP_Image * image, const GRHEAP_RestoreEnv * env,
    GRHEAP_ExternalResolver resolve_external, void ** out_roots, size_t nroots);

/** @brief Adds a reference. Safe from any thread. NULL is a no-op. */
GRHEAP_API GRHEAP_Image * grheap_image_retain(GRHEAP_Image * image);

/** @brief Drops a reference; at zero, frees the image. NULL is a no-op. */
GRHEAP_API void grheap_image_release(GRHEAP_Image * image);

/** @brief The current count (a reading); zero for NULL. */
GRHEAP_API size_t grheap_image_refcount(const GRHEAP_Image * image);

/** @brief The image's size in bytes; zero for NULL. */
GRHEAP_API size_t grheap_image_size(const GRHEAP_Image * image);

/** @brief How many objects the image holds; zero for NULL. */
GRHEAP_API size_t grheap_image_object_count(const GRHEAP_Image * image);

/** @brief How many precise root slots the image recorded; zero for NULL. */
GRHEAP_API size_t grheap_image_root_count(const GRHEAP_Image * image);

/**
 * @brief The image's bytes, for a test that wants to prove what an image holds
 *   (for example that it holds no address) and for a context snapshot, which
 *   carries them as one blob.
 *
 * @param out_size Receives the length. May be NULL.
 * @return A pointer valid as long as the image; NULL for NULL.
 */
GRHEAP_API const void * grheap_image_bytes(
    const GRHEAP_Image * image, size_t * out_size);

/**
 * @brief Appends bytes to the extra bytes of the object a `snapshot` hook is
 *   writing.
 *
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_OOM; ::GRHEAP_ERR_INVALID for NULL (with
 *   `size` non-zero). A hook returns a failure unchanged.
 */
GRHEAP_API GRHEAP_Result grheap_image_writer_write(
    GRHEAP_ImageWriter * writer, const void * data, size_t size);

/** @brief Appends a length-prefixed, NUL-terminated string; NULL is the
 *   empty one. The length is a little-endian 64-bit word. */
GRHEAP_API GRHEAP_Result grheap_image_writer_string(
    GRHEAP_ImageWriter * writer, const char * text);

/** @brief Appends a 64-bit word, little-endian, whatever the host's order. */
GRHEAP_API GRHEAP_Result grheap_image_writer_u64(
    GRHEAP_ImageWriter * writer, uint64_t value);

/** @brief Appends a 32-bit word, little-endian, whatever the host's order. */
GRHEAP_API GRHEAP_Result grheap_image_writer_u32(
    GRHEAP_ImageWriter * writer, uint32_t value);

/**
 * @brief Reads the next `size` bytes a `restore` hook was given. Reading past
 *   the end fails and stays failed.
 *
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_CORRUPT past the end.
 */
GRHEAP_API GRHEAP_Result grheap_image_reader_read(
    GRHEAP_ImageReader * reader, void * out, size_t size);

/**
 * @brief Reads a string written by ::grheap_image_writer_string.
 *
 * @param out_text Receives a NUL-terminated string valid as long as the image.
 * @param out_length Receives its length; may be NULL.
 * @return As ::grheap_image_reader_read.
 */
GRHEAP_API GRHEAP_Result grheap_image_reader_string(
    GRHEAP_ImageReader * reader, const char ** out_text, size_t * out_length);

/** @brief Reads a word written by ::grheap_image_writer_u64.
 *  @return As ::grheap_image_reader_read; ::GRHEAP_ERR_INVALID for a NULL
 *    argument. */
GRHEAP_API GRHEAP_Result grheap_image_reader_u64(
    GRHEAP_ImageReader * reader, uint64_t * out_value);

/** @brief Reads a word written by ::grheap_image_writer_u32.
 *  @return As ::grheap_image_reader_u64. */
GRHEAP_API GRHEAP_Result grheap_image_reader_u32(
    GRHEAP_ImageReader * reader, uint32_t * out_value);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_IMAGE_H */
