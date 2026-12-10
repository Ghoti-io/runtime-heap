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
 * @file pingroup.h
 * @stability stable
 *
 * Pin groups: pins taken and released by group, on stable IDs, against a
 * limit, with their memory charged to whoever owns them and never to the
 * context.
 *
 * A debugger hands a client object IDs (id.h) and must keep each object alive
 * and in place for as long as the client may still name it: while the program
 * is paused, and for an object group the client holds until it releases the
 * group. The client is not the program, so neither the memory those pins take
 * nor how many there may be is the program's to pay for. An *owner* is made
 * with an allocator and a pin limit of its own; its *groups* hold the pins.
 * Releasing a group (destroying it) releases its pins, and destroying the
 * owner releases every group.
 *
 * A group pin is a pin: the object is marked by every collection, is never
 * moved, is reported as a pin by the retention query, and counts in the
 * `pins` statistic (and on its own in `group_pins`). A heap image is refused
 * while one is held, as for any pin.
 *
 * Every byte an owner and its groups use comes from the owner's allocator.
 * Issuing an ID (::grheap_id_of) is not a pin and may grow the heap's ID
 * table, which is charged to the context: an ID belongs to the object.
 *
 * Threads: owner only, as every heap call. Every call is refused during a
 * collection. Destroying the context frees any owner left, and an owner is
 * not used after its context is destroyed. An arena reset empties every group.
 */

#ifndef GHOTI_IO_GRHEAP_PINGROUP_H
#define GHOTI_IO_GRHEAP_PINGROUP_H

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/allocator.h>
#include <ghoti.io/runtime-heap/core.h>
#include <ghoti.io/runtime-heap/heap.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief An owner of pin groups. Opaque. */
typedef struct GRHEAP_PinOwner GRHEAP_PinOwner;

/** @brief A group of pins. Opaque. */
typedef struct GRHEAP_PinGroup GRHEAP_PinGroup;

/** @brief A pin limit that does not limit. */
#define GRHEAP_PIN_UNLIMITED SIZE_MAX

/**
 * @brief Makes an owner.
 *
 * @param heap The heap.
 * @param allocator The allocator every byte of the owner and its groups comes
 *   from; NULL for the default.
 * @param limit How many pins the owner's groups may hold in all, a pin being
 *   one object in one group; ::GRHEAP_PIN_UNLIMITED for no limit. Zero is a
 *   limit: nothing may be pinned.
 * @param out_owner Receives the owner. Written only on success.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, a non-owner
 *   thread or a call during a collection; ::GRHEAP_ERR_OOM when the allocator
 *   refuses.
 */
GRHEAP_API GRHEAP_Result grheap_pin_owner_create(GRHEAP_Heap * heap,
    const GRHEAP_Allocator * allocator, size_t limit, GRHEAP_PinOwner ** out_owner);

/**
 * @brief Releases every group of the owner and frees it.
 *
 * @param owner The owner; NULL does nothing.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for a non-owner thread or a
 *   call during a collection (nothing changes).
 */
GRHEAP_API GRHEAP_Result grheap_pin_owner_destroy(GRHEAP_PinOwner * owner);

/**
 * @brief Makes an empty group.
 *
 * @param owner The owner.
 * @param out_group Receives the group. Written only on success.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL argument, a non-owner
 *   thread or a call during a collection; ::GRHEAP_ERR_OOM when the owner's
 *   allocator refuses.
 */
GRHEAP_API GRHEAP_Result grheap_pin_group_create(
    GRHEAP_PinOwner * owner, GRHEAP_PinGroup ** out_group);

/**
 * @brief Releases the group's pins and frees it.
 *
 * @param group The group; NULL does nothing.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for a non-owner thread or a
 *   call during a collection (nothing changes).
 */
GRHEAP_API GRHEAP_Result grheap_pin_group_destroy(GRHEAP_PinGroup * group);

/**
 * @brief Pins the object an ID names, in the group.
 *
 * A group is a set: adding an ID it holds changes nothing and succeeds.
 *
 * @param group The group.
 * @param id A stable ID.
 * @return ::GRHEAP_OK; ::GRHEAP_ERR_INVALID for a NULL group, a non-owner
 *   thread, a call during a collection, or an ID that names no live object;
 *   ::GRHEAP_ERR_LIMIT when the owner's groups already hold its limit;
 *   ::GRHEAP_ERR_OOM when the owner's allocator refuses. A refusal changes
 *   nothing.
 */
GRHEAP_API GRHEAP_Result grheap_pin_group_add(GRHEAP_PinGroup * group, uint64_t id);

/**
 * @brief The object an ID names, if one of the owner's groups pins it.
 *
 * An ID that only a released group pinned is refused, even if its object is
 * still alive for another reason.
 *
 * @param owner The owner.
 * @param id A stable ID.
 * @param out_object Receives the payload. Borrowed. Written only on success.
 * @return ::GRHEAP_OK, or ::GRHEAP_ERR_INVALID for a NULL argument, a
 *   non-owner thread, or an ID no group of the owner pins.
 */
GRHEAP_API GRHEAP_Result grheap_pin_owner_resolve(
    const GRHEAP_PinOwner * owner, uint64_t id, void ** out_object);

/**
 * @brief How many objects the group pins.
 *
 * @param group The group.
 * @return The count; zero for NULL.
 */
GRHEAP_API size_t grheap_pin_group_count(const GRHEAP_PinGroup * group);

/**
 * @brief How many pins the owner's groups hold in all (what the limit counts).
 *
 * @param owner The owner.
 * @return The count; zero for NULL.
 */
GRHEAP_API size_t grheap_pin_owner_count(const GRHEAP_PinOwner * owner);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRHEAP_PINGROUP_H */
