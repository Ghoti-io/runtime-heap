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
 * Pin groups (pingroup.h, RH-14).
 *
 * An owner keeps one set of the objects its groups pin, with a count of the
 * groups that pin each; each group keeps the set of what it pins. Both are
 * open-addressing tables keyed by payload address, which is stable because a
 * pinned object is never moved. Every byte comes from the owner's allocator.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include <ghoti.io/runtime-heap/pingroup.h>

#include "heap_internal.h"

#include <stdint.h>
#include <string.h>

typedef struct PinEntry {
  void * payload; ///< NULL: empty.
  size_t count;   ///< In an owner's set: the groups that pin it.
} PinEntry;

typedef struct PinSet {
  PinEntry * slots;
  size_t cap;     ///< Zero or a power of two.
  size_t n;
} PinSet;

struct GRHEAP_PinGroup {
  GRHEAP_PinOwner * owner;
  PinSet set;
  GRHEAP_PinGroup * prev;
  GRHEAP_PinGroup * next;
};

struct GRHEAP_PinOwner {
  GRHEAP_Heap * heap;
  const GRHEAP_Allocator * allocator;
  size_t limit;
  size_t pins;    ///< One per (group, object).
  PinSet set;
  GRHEAP_PinGroup * groups;
  GRHEAP_PinOwner * prev;
  GRHEAP_PinOwner * next;
};

/* ---- the sets ---------------------------------------------------------- */

static size_t slot_of(const PinSet * set, const void * payload) {
  uint64_t h = (uint64_t)(uintptr_t)payload;
  h ^= h >> 33;
  h *= UINT64_C(0xff51afd7ed558ccd);
  h ^= h >> 33;
  return (size_t)h & (set->cap - 1);
}

static PinEntry * find(const PinSet * set, const void * payload) {
  if (set->cap == 0) {
    return NULL;
  }
  for (size_t i = slot_of(set, payload);; i = (i + 1) & (set->cap - 1)) {
    if (set->slots[i].payload == payload) {
      return &set->slots[i];
    }
    if (set->slots[i].payload == NULL) {
      return NULL;
    }
  }
}

static void put(PinSet * set, PinEntry entry) {
  size_t i = slot_of(set, entry.payload);
  while (set->slots[i].payload != NULL) {
    i = (i + 1) & (set->cap - 1);
  }
  set->slots[i] = entry;
  set->n++;
}

/* Room for one more entry, kept at most half full; false when the allocator
 * refuses (nothing changes). */
static bool reserve(const GRHEAP_Allocator * a, PinSet * set) {
  if ((set->n + 1) * 2 <= set->cap) {
    return true;
  }
  size_t cap = set->cap == 0 ? 16u : set->cap * 2u;
  if (cap > SIZE_MAX / sizeof(PinEntry)) {
    return false;
  }
  PinEntry * slots = a->calloc_fn(a->ctx, cap, sizeof(PinEntry));
  if (slots == NULL) {
    return false;
  }
  PinSet grown = {slots, cap, 0};
  for (size_t i = 0; i < set->cap; i++) {
    if (set->slots[i].payload != NULL) {
      put(&grown, set->slots[i]);
    }
  }
  a->free_fn(a->ctx, set->slots);
  *set = grown;
  return true;
}

/* Removes an entry, shifting back the ones its probe run displaced. */
static void take(PinSet * set, PinEntry * entry) {
  size_t i = (size_t)(entry - set->slots);
  size_t mask = set->cap - 1;
  set->slots[i].payload = NULL;
  set->n--;
  for (size_t j = (i + 1) & mask; set->slots[j].payload != NULL; j = (j + 1) & mask) {
    size_t home = slot_of(set, set->slots[j].payload);
    /* Move j back into the hole at i if its home is not in (i, j]. */
    bool between = i <= j ? (home > i && home <= j) : (home > i || home <= j);
    if (!between) {
      set->slots[i] = set->slots[j];
      set->slots[j].payload = NULL;
      i = j;
    }
  }
}

static void set_free(const GRHEAP_Allocator * a, PinSet * set) {
  a->free_fn(a->ctx, set->slots);
  set->slots = NULL;
  set->cap = 0;
  set->n = 0;
}

/* ---- owners and groups ------------------------------------------------- */

static bool ready(const GRHEAP_Heap * heap) {
  return grheap_usable(heap) && heap->busy == 0;
}

GRHEAP_Result grheap_pin_owner_create(GRHEAP_Heap * heap,
    const GRHEAP_Allocator * allocator, size_t limit, GRHEAP_PinOwner ** out_owner) {
  if (!ready(heap) || out_owner == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  if (allocator == NULL) {
    allocator = grheap_allocator_default();
  }
  GRHEAP_PinOwner * o = allocator->calloc_fn(allocator->ctx, 1, sizeof *o);
  if (o == NULL) {
    return GRHEAP_ERR_OOM;
  }
  o->heap = heap;
  o->allocator = allocator;
  o->limit = limit;
  o->next = heap->owners;
  if (heap->owners != NULL) {
    heap->owners->prev = o;
  }
  heap->owners = o;
  *out_owner = o;
  return GRHEAP_OK;
}

/* Takes the group's pins off its owner and the heap's statistics. */
static void release_pins(GRHEAP_PinGroup * g) {
  GRHEAP_PinOwner * o = g->owner;
  for (size_t i = 0; i < g->set.cap; i++) {
    void * payload = g->set.slots[i].payload;
    if (payload == NULL) {
      continue;
    }
    PinEntry * e = find(&o->set, payload);
    if (e != NULL && --e->count == 0) {
      take(&o->set, e);
    }
    o->pins--;
    o->heap->state.stats.pins--;
    o->heap->state.stats.group_pins--;
  }
}

static void group_free(GRHEAP_PinGroup * g) {
  GRHEAP_PinOwner * o = g->owner;
  if (g->prev != NULL) {
    g->prev->next = g->next;
  } else {
    o->groups = g->next;
  }
  if (g->next != NULL) {
    g->next->prev = g->prev;
  }
  set_free(o->allocator, &g->set);
  o->allocator->free_fn(o->allocator->ctx, g);
}

static void owner_free(GRHEAP_PinOwner * o) {
  while (o->groups != NULL) {
    release_pins(o->groups);
    group_free(o->groups);
  }
  GRHEAP_Heap * heap = o->heap;
  if (o->prev != NULL) {
    o->prev->next = o->next;
  } else {
    heap->owners = o->next;
  }
  if (o->next != NULL) {
    o->next->prev = o->prev;
  }
  set_free(o->allocator, &o->set);
  o->allocator->free_fn(o->allocator->ctx, o);
}

GRHEAP_Result grheap_pin_owner_destroy(GRHEAP_PinOwner * owner) {
  if (owner == NULL) {
    return GRHEAP_OK;
  }
  if (!ready(owner->heap)) {
    return GRHEAP_ERR_INVALID;
  }
  owner_free(owner);
  return GRHEAP_OK;
}

GRHEAP_Result grheap_pin_group_create(GRHEAP_PinOwner * owner, GRHEAP_PinGroup ** out_group) {
  if (owner == NULL || out_group == NULL || !ready(owner->heap)) {
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_PinGroup * g = owner->allocator->calloc_fn(owner->allocator->ctx, 1, sizeof *g);
  if (g == NULL) {
    return GRHEAP_ERR_OOM;
  }
  g->owner = owner;
  g->next = owner->groups;
  if (owner->groups != NULL) {
    owner->groups->prev = g;
  }
  owner->groups = g;
  *out_group = g;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_pin_group_destroy(GRHEAP_PinGroup * group) {
  if (group == NULL) {
    return GRHEAP_OK;
  }
  if (!ready(group->owner->heap)) {
    return GRHEAP_ERR_INVALID;
  }
  release_pins(group);
  group_free(group);
  return GRHEAP_OK;
}

GRHEAP_Result grheap_pin_group_add(GRHEAP_PinGroup * group, uint64_t id) {
  if (group == NULL || !ready(group->owner->heap)) {
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_PinOwner * o = group->owner;
  void * object = NULL;
  if (grheap_object_of_id(o->heap, id, &object) != GRHEAP_OK) {
    return GRHEAP_ERR_INVALID;
  }
  if (find(&group->set, object) != NULL) {
    return GRHEAP_OK;
  }
  if (o->pins >= o->limit) {
    return GRHEAP_ERR_LIMIT;
  }
  /* Both tables make room before either changes, so a refusal changes
   * nothing. */
  PinEntry * held = find(&o->set, object);
  if (!reserve(o->allocator, &group->set) ||
      (held == NULL && !reserve(o->allocator, &o->set))) {
    return GRHEAP_ERR_OOM;
  }
  put(&group->set, (PinEntry){object, 1});
  if (held != NULL) {
    held->count++;
  } else {
    put(&o->set, (PinEntry){object, 1});
  }
  o->pins++;
  o->heap->state.stats.pins++;
  o->heap->state.stats.group_pins++;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_pin_owner_resolve(
    const GRHEAP_PinOwner * owner, uint64_t id, void ** out_object) {
  if (owner == NULL || out_object == NULL || !grheap_usable(owner->heap)) {
    return GRHEAP_ERR_INVALID;
  }
  void * object = NULL;
  if (grheap_object_of_id(owner->heap, id, &object) != GRHEAP_OK) {
    return GRHEAP_ERR_INVALID;
  }
  if (find(&owner->set, object) == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  *out_object = object;
  return GRHEAP_OK;
}

size_t grheap_pin_group_count(const GRHEAP_PinGroup * group) {
  return group == NULL ? 0 : group->set.n;
}

size_t grheap_pin_owner_count(const GRHEAP_PinOwner * owner) {
  return owner == NULL ? 0 : owner->pins;
}

/* ---- the collector's side ---------------------------------------------- */

bool grheap_owners_pinned(const GRHEAP_Heap * heap, const void * payload) {
  for (const GRHEAP_PinOwner * o = heap->owners; o != NULL; o = o->next) {
    if (find(&o->set, payload) != NULL) {
      return true;
    }
  }
  return false;
}

void grheap_owners_each(
    const GRHEAP_Heap * heap, bool (*fn)(void * payload, void * user), void * user) {
  for (const GRHEAP_PinOwner * o = heap->owners; o != NULL; o = o->next) {
    for (size_t i = 0; i < o->set.cap; i++) {
      if (o->set.slots[i].payload != NULL && !fn(o->set.slots[i].payload, user)) {
        return;
      }
    }
  }
}

void grheap_owners_clear(GRHEAP_Heap * heap) {
  for (GRHEAP_PinOwner * o = heap->owners; o != NULL; o = o->next) {
    for (GRHEAP_PinGroup * g = o->groups; g != NULL; g = g->next) {
      if (g->set.cap != 0) {
        memset(g->set.slots, 0, g->set.cap * sizeof(PinEntry));
      }
      g->set.n = 0;
    }
    if (o->set.cap != 0) {
      memset(o->set.slots, 0, o->set.cap * sizeof(PinEntry));
    }
    o->set.n = 0;
    o->pins = 0;
  }
  heap->state.stats.group_pins = 0;
}

void grheap_owners_free(GRHEAP_Heap * heap) {
  while (heap->owners != NULL) {
    owner_free(heap->owners);
  }
}
