/**
 * @file
 *
 * Pin groups (pingroup.h, RH-14): pins taken and released by group on stable
 * IDs, against the owner's limit, charged to the owner's allocator and never
 * to the context.
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-heap/pingroup.h>

#include <thread>
#include <vector>

namespace {

uint64_t id_of(HeapWorld & w, void * object) {
  uint64_t id = 0;
  EXPECT_EQ(grheap_id_of(w.heap, object, &id), GRHEAP_OK);
  return id;
}

GRHEAP_Stats stats(HeapWorld & w) {
  GRHEAP_Stats s = {};
  EXPECT_EQ(grheap_stats(w.heap, &s), GRHEAP_OK);
  return s;
}

bool alive(HeapWorld & w, uint64_t id) {
  void * o = nullptr;
  return grheap_object_of_id(w.heap, id, &o) == GRHEAP_OK;
}

/* An owner on its own tracking allocator, destroyed at scope end. */
struct Owner {
  TrackingAllocator allocator;
  GRHEAP_PinOwner * owner = nullptr;
  Owner(HeapWorld & w, size_t limit = GRHEAP_PIN_UNLIMITED) {
    EXPECT_EQ(grheap_pin_owner_create(w.heap, &allocator.vtable, limit, &owner), GRHEAP_OK);
  }
  ~Owner() {
    EXPECT_EQ(grheap_pin_owner_destroy(owner), GRHEAP_OK);
    EXPECT_EQ(allocator.live, 0) << "every byte the owner took is given back";
  }
  GRHEAP_PinGroup * group() {
    GRHEAP_PinGroup * g = nullptr;
    EXPECT_EQ(grheap_pin_group_create(owner, &g), GRHEAP_OK);
    return g;
  }
};

} // namespace

TEST(PinGroup, AGroupPinKeepsItsObjectAliveUntilTheGroupIsReleased) {
  HeapWorld w(steady());
  Owner o(w);
  GRHEAP_PinGroup * g = o.group();
  uint64_t id = id_of(w, new_node(w.heap, 7));
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_count(g), 1u);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 1u);
  EXPECT_EQ(stats(w).pins, 1u);
  EXPECT_EQ(stats(w).group_pins, 1u);
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    ASSERT_TRUE(alive(w, id)) << "collection " << i;
  }
  void * object = nullptr;
  ASSERT_EQ(grheap_pin_owner_resolve(o.owner, id, &object), GRHEAP_OK);
  EXPECT_EQ(static_cast<Node *>(object)->id, 7u);

  ASSERT_EQ(grheap_pin_group_destroy(g), GRHEAP_OK);
  EXPECT_EQ(stats(w).pins, 0u);
  EXPECT_EQ(stats(w).group_pins, 0u);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 0u);
  EXPECT_EQ(grheap_pin_owner_resolve(o.owner, id, &object), GRHEAP_ERR_INVALID)
      << "an id from a released group is refused while its object still lives";
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(alive(w, id)) << "released, it is collected";
}

TEST(PinGroup, AnIdInASecondGroupOutlivesTheReleaseOfThePausedGroup) {
  HeapWorld w(steady());
  Owner o(w);
  GRHEAP_PinGroup * paused = o.group();
  GRHEAP_PinGroup * held = o.group();
  uint64_t a = id_of(w, new_node(w.heap, 1));
  uint64_t b = id_of(w, new_node(w.heap, 2));
  uint64_t both = id_of(w, new_node(w.heap, 3));
  ASSERT_EQ(grheap_pin_group_add(paused, a), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_add(paused, both), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_add(held, b), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_add(held, both), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 4u) << "a pin is one object in one group";
  EXPECT_EQ(stats(w).pins, 4u);

  ASSERT_EQ(grheap_pin_group_destroy(paused), GRHEAP_OK); // the resume
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  void * object = nullptr;
  EXPECT_EQ(grheap_pin_owner_resolve(o.owner, a, &object), GRHEAP_ERR_INVALID);
  EXPECT_FALSE(alive(w, a));
  ASSERT_EQ(grheap_pin_owner_resolve(o.owner, b, &object), GRHEAP_OK);
  EXPECT_EQ(static_cast<Node *>(object)->id, 2u);
  ASSERT_EQ(grheap_pin_owner_resolve(o.owner, both, &object), GRHEAP_OK)
      << "still held by the other group";
  EXPECT_EQ(static_cast<Node *>(object)->id, 3u);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 2u);
  EXPECT_EQ(stats(w).pins, 2u);
}

TEST(PinGroup, AddingAnIdTheGroupHoldsChangesNothing) {
  HeapWorld w(steady());
  Owner o(w, 1);
  GRHEAP_PinGroup * g = o.group();
  uint64_t id = id_of(w, new_node(w.heap, 1));
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK) << "at the limit, a held id is not a new pin";
  EXPECT_EQ(grheap_pin_group_count(g), 1u);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 1u);
  EXPECT_EQ(stats(w).pins, 1u);
}

TEST(PinGroup, OnePastTheLimitIsRefusedAndChangesNothing) {
  HeapWorld w(steady());
  Owner o(w, 3);
  GRHEAP_PinGroup * g1 = o.group();
  GRHEAP_PinGroup * g2 = o.group();
  std::vector<uint64_t> ids;
  for (int i = 0; i < 4; i++) {
    ids.push_back(id_of(w, new_node(w.heap, static_cast<uint64_t>(i))));
  }
  ASSERT_EQ(grheap_pin_group_add(g1, ids[0]), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_add(g1, ids[1]), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_add(g2, ids[0]), GRHEAP_OK) << "the limit counts across groups";
  long calls = o.allocator.calls;
  EXPECT_EQ(grheap_pin_group_add(g2, ids[2]), GRHEAP_ERR_LIMIT);
  EXPECT_EQ(grheap_pin_group_add(g1, ids[3]), GRHEAP_ERR_LIMIT);
  EXPECT_EQ(o.allocator.calls, calls);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 3u);
  EXPECT_EQ(grheap_pin_group_count(g2), 1u);
  EXPECT_EQ(stats(w).pins, 3u);
  void * object = nullptr;
  EXPECT_EQ(grheap_pin_owner_resolve(o.owner, ids[2], &object), GRHEAP_ERR_INVALID);
  // Releasing one makes room for exactly one.
  ASSERT_EQ(grheap_pin_group_destroy(g2), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_add(g1, ids[2]), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_add(g1, ids[3]), GRHEAP_ERR_LIMIT);
}

TEST(PinGroup, ALimitOfZeroPinsNothing) {
  HeapWorld w(steady());
  Owner o(w, 0);
  GRHEAP_PinGroup * g = o.group();
  EXPECT_EQ(grheap_pin_group_add(g, id_of(w, new_node(w.heap, 1))), GRHEAP_ERR_LIMIT);
  EXPECT_EQ(stats(w).pins, 0u);
}

TEST(PinGroup, TheContextsMeterDoesNotMoveWhenTheDebuggerPins) {
  HeapWorld w(steady());
  std::vector<uint64_t> ids;
  for (int i = 0; i < 200; i++) {
    ids.push_back(id_of(w, new_node(w.heap, static_cast<uint64_t>(i))));
  }
  uint64_t in_use = grcore_context_memory_in_use(w.ctx);
  uint64_t blocks = grcore_context_memory_blocks(w.ctx);
  long heap_calls = w.allocator.calls;
  {
    Owner o(w);
    GRHEAP_PinGroup * a = o.group();
    GRHEAP_PinGroup * b = o.group();
    for (uint64_t id : ids) {
      ASSERT_EQ(grheap_pin_group_add(a, id), GRHEAP_OK);
      ASSERT_EQ(grheap_pin_group_add(b, id), GRHEAP_OK);
    }
    EXPECT_GT(o.allocator.calls, 4) << "the sets grew, on the owner's allocator";
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    in_use = grcore_context_memory_in_use(w.ctx);
    blocks = grcore_context_memory_blocks(w.ctx);
    heap_calls = w.allocator.calls;
    ASSERT_EQ(grheap_pin_group_destroy(a), GRHEAP_OK);
    EXPECT_EQ(grcore_context_memory_in_use(w.ctx), in_use);
    EXPECT_EQ(grcore_context_memory_blocks(w.ctx), blocks);
  }
  EXPECT_EQ(grcore_context_memory_in_use(w.ctx), in_use);
  EXPECT_EQ(grcore_context_memory_blocks(w.ctx), blocks);
  EXPECT_EQ(w.allocator.calls, heap_calls) << "no call reached the context's allocator";
}

TEST(PinGroup, PinningDoesNotChargeTheContextFromTheFirstPin) {
  HeapWorld w(steady());
  uint64_t id = id_of(w, new_node(w.heap, 1));
  uint64_t in_use = grcore_context_memory_in_use(w.ctx);
  long heap_calls = w.allocator.calls;
  Owner o(w);
  GRHEAP_PinGroup * g = o.group();
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  EXPECT_EQ(grcore_context_memory_in_use(w.ctx), in_use)
      << "unlike grheap_pin, whose first pin in a block takes a count table";
  EXPECT_EQ(w.allocator.calls, heap_calls);
}

TEST(PinGroup, DestroyingTheOwnerReleasesEveryGroup) {
  HeapWorld w(steady());
  uint64_t a = id_of(w, new_node(w.heap, 1));
  uint64_t b = id_of(w, new_node(w.heap, 2));
  {
    Owner o(w);
    ASSERT_EQ(grheap_pin_group_add(o.group(), a), GRHEAP_OK);
    ASSERT_EQ(grheap_pin_group_add(o.group(), b), GRHEAP_OK);
    EXPECT_EQ(stats(w).pins, 2u);
  } // detach
  EXPECT_EQ(stats(w).pins, 0u);
  EXPECT_EQ(stats(w).group_pins, 0u);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(alive(w, a));
  EXPECT_FALSE(alive(w, b));
}

TEST(PinGroup, TwoOwnersAreIndependent) {
  HeapWorld w(steady());
  uint64_t id = id_of(w, new_node(w.heap, 1));
  Owner one(w, 1);
  Owner two(w, 1);
  ASSERT_EQ(grheap_pin_group_add(one.group(), id), GRHEAP_OK);
  void * object = nullptr;
  EXPECT_EQ(grheap_pin_owner_resolve(two.owner, id, &object), GRHEAP_ERR_INVALID)
      << "an id is resolved only by the owner that pins it";
  ASSERT_EQ(grheap_pin_group_add(two.group(), id), GRHEAP_OK)
      << "each owner's limit is its own";
  EXPECT_EQ(stats(w).pins, 2u);
  EXPECT_EQ(grheap_pin_owner_resolve(two.owner, id, &object), GRHEAP_OK);
}

TEST(PinGroup, AnIdThatNamesNoLiveObjectIsRefused) {
  HeapWorld w(steady());
  Owner o(w);
  GRHEAP_PinGroup * g = o.group();
  uint64_t dead = id_of(w, new_node(w.heap, 1));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  ASSERT_FALSE(alive(w, dead));
  EXPECT_EQ(grheap_pin_group_add(g, dead), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_group_add(g, 0), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_group_add(g, UINT64_MAX), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_group_count(g), 0u);
  EXPECT_EQ(stats(w).pins, 0u);
}

TEST(PinGroup, ManyIdsGrowTheSetsAndEachStillResolves) {
  HeapWorld w(steady());
  Owner o(w);
  GRHEAP_PinGroup * g = o.group();
  std::vector<uint64_t> ids;
  for (int i = 0; i < 1000; i++) {
    ids.push_back(id_of(w, new_node(w.heap, static_cast<uint64_t>(i))));
    ASSERT_EQ(grheap_pin_group_add(g, ids.back()), GRHEAP_OK);
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  for (size_t i = 0; i < ids.size(); i++) {
    void * object = nullptr;
    ASSERT_EQ(grheap_pin_owner_resolve(o.owner, ids[i], &object), GRHEAP_OK) << i;
    ASSERT_EQ(static_cast<Node *>(object)->id, i);
  }
  // Release a second group holding every other one: the removals shift the
  // owner's probe runs, and every survivor must still be found.
  GRHEAP_PinGroup * h = o.group();
  for (size_t i = 0; i < ids.size(); i += 2) {
    ASSERT_EQ(grheap_pin_group_add(h, ids[i]), GRHEAP_OK);
  }
  ASSERT_EQ(grheap_pin_group_destroy(g), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  for (size_t i = 0; i < ids.size(); i++) {
    void * object = nullptr;
    GRHEAP_Result r = grheap_pin_owner_resolve(o.owner, ids[i], &object);
    if (i % 2 == 0) {
      ASSERT_EQ(r, GRHEAP_OK) << i;
      ASSERT_EQ(static_cast<Node *>(object)->id, i);
    } else {
      ASSERT_EQ(r, GRHEAP_ERR_INVALID) << i;
      ASSERT_FALSE(alive(w, ids[i])) << i;
    }
  }
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 500u);
}

TEST(PinGroup, EachAllocationTheOwnerMakesCanBeRefusedAndChangesNothing) {
  HeapWorld w(steady());
  std::vector<uint64_t> ids;
  for (int i = 0; i < 40; i++) {
    ids.push_back(id_of(w, new_node(w.heap, static_cast<uint64_t>(i))));
  }
  bool reached_end = false;
  for (long n = 1; !reached_end; n++) {
    ASSERT_LT(n, 1000);
    TrackingAllocator a;
    a.fail_at = n;
    GRHEAP_PinOwner * owner = nullptr;
    GRHEAP_Result r = grheap_pin_owner_create(w.heap, &a.vtable, GRHEAP_PIN_UNLIMITED, &owner);
    if (r != GRHEAP_OK) {
      ASSERT_EQ(r, GRHEAP_ERR_OOM);
      ASSERT_EQ(owner, nullptr);
      ASSERT_EQ(a.live, 0);
      continue;
    }
    GRHEAP_PinGroup * g[2] = {nullptr, nullptr};
    bool failed = false;
    for (int k = 0; k < 2 && !failed; k++) {
      r = grheap_pin_group_create(owner, &g[k]);
      if (r != GRHEAP_OK) {
        ASSERT_EQ(r, GRHEAP_ERR_OOM);
        failed = true;
      }
    }
    for (size_t i = 0; i < ids.size() && !failed; i++) {
      for (int k = 0; k < 2 && !failed; k++) {
        size_t before = grheap_pin_owner_count(owner);
        size_t in_group = grheap_pin_group_count(g[k]);
        uint64_t pins = stats(w).pins;
        r = grheap_pin_group_add(g[k], ids[i]);
        if (r != GRHEAP_OK) {
          ASSERT_EQ(r, GRHEAP_ERR_OOM) << n;
          EXPECT_EQ(grheap_pin_owner_count(owner), before) << n;
          EXPECT_EQ(grheap_pin_group_count(g[k]), in_group) << n;
          EXPECT_EQ(stats(w).pins, pins) << n;
          void * object = nullptr;
          if (k == 0) {
            EXPECT_EQ(grheap_pin_owner_resolve(owner, ids[i], &object), GRHEAP_ERR_INVALID) << n;
          }
          failed = true;
        }
      }
    }
    // What was pinned before the refusal still resolves.
    for (size_t i = 0; i < ids.size(); i++) {
      void * object = nullptr;
      bool held = grheap_pin_owner_resolve(owner, ids[i], &object) == GRHEAP_OK;
      if (!held) {
        break;
      }
      ASSERT_EQ(static_cast<Node *>(object)->id, i);
    }
    reached_end = !failed;
    ASSERT_EQ(grheap_pin_owner_destroy(owner), GRHEAP_OK);
    ASSERT_EQ(a.live, 0) << n;
    ASSERT_EQ(stats(w).pins, 0u) << n;
  }
}

TEST(PinGroup, AHeapImageIsRefusedWhileAGroupPinIsHeld) {
  HeapWorld w(steady());
  uint64_t id = id_of(w, new_node(w.heap, 1));
  Owner o(w);
  GRHEAP_PinGroup * g = o.group();
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  GRHEAP_Image * image = nullptr;
  EXPECT_NE(grheap_image_take(w.heap, nullptr, &image), GRHEAP_OK);
  EXPECT_EQ(image, nullptr);
  ASSERT_EQ(grheap_pin_group_destroy(g), GRHEAP_OK);
  EXPECT_EQ(grheap_image_take(w.heap, nullptr, &image), GRHEAP_OK);
  grheap_image_release(image);
}

TEST(PinGroup, AGroupPinIsARetentionRootOfKindPin) {
  HeapWorld w(steady());
  Node * a = new_node(w.heap, 1);
  Node * b = new_node(w.heap, 2);
  a->a = b;
  Owner o(w);
  ASSERT_EQ(grheap_pin_group_add(o.group(), id_of(w, a)), GRHEAP_OK);
  GRHEAP_Retention * r = nullptr;
  ASSERT_EQ(grheap_retention_path(w.heap, b, nullptr, &r), GRHEAP_OK);
  GRHEAP_RetentionRoot root = {};
  ASSERT_EQ(grheap_retention_root(r, &root), GRHEAP_OK);
  EXPECT_EQ(root.kind, GRHEAP_ROOT_PIN);
  EXPECT_EQ(root.ordinal, 0u);
  grheap_retention_release(r);
}

TEST(PinGroup, AnArenaResetEmptiesEveryGroup) {
  WorldConfig c = steady();
  c.mode = GRHEAP_MODE_ARENA;
  HeapWorld w(c);
  uint64_t id = id_of(w, new_node(w.heap, 1));
  Owner o(w, 1);
  GRHEAP_PinGroup * g = o.group();
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  ASSERT_EQ(grheap_arena_reset(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_count(g), 0u);
  EXPECT_EQ(grheap_pin_owner_count(o.owner), 0u);
  EXPECT_EQ(stats(w).pins, 0u);
  EXPECT_EQ(stats(w).group_pins, 0u);
  void * object = nullptr;
  EXPECT_EQ(grheap_pin_owner_resolve(o.owner, id, &object), GRHEAP_ERR_INVALID);
  // The limit's room is back, and the group still works.
  uint64_t fresh = id_of(w, new_node(w.heap, 2));
  ASSERT_EQ(grheap_pin_group_add(g, fresh), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_owner_resolve(o.owner, fresh, &object), GRHEAP_OK);
}

TEST(PinGroup, AnOwnerLeftAtContextDestructionIsFreedWithItsAllocator) {
  TrackingAllocator a;
  {
    HeapWorld w(steady());
    GRHEAP_PinOwner * owner = nullptr;
    ASSERT_EQ(grheap_pin_owner_create(w.heap, &a.vtable, 4, &owner), GRHEAP_OK);
    GRHEAP_PinGroup * g = nullptr;
    ASSERT_EQ(grheap_pin_group_create(owner, &g), GRHEAP_OK);
    ASSERT_EQ(grheap_pin_group_add(g, id_of(w, new_node(w.heap, 1))), GRHEAP_OK);
    EXPECT_GT(a.live, 0);
  }
  EXPECT_EQ(a.live, 0);
}

TEST(PinGroup, ArgumentsAndThreadsAreChecked) {
  HeapWorld w(steady());
  GRHEAP_PinOwner * owner = nullptr;
  EXPECT_EQ(grheap_pin_owner_create(nullptr, nullptr, 1, &owner), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_owner_create(w.heap, nullptr, 1, nullptr), GRHEAP_ERR_INVALID);
  ASSERT_EQ(grheap_pin_owner_create(w.heap, nullptr, 1, &owner), GRHEAP_OK)
      << "NULL is the default allocator";
  GRHEAP_PinGroup * g = nullptr;
  EXPECT_EQ(grheap_pin_group_create(nullptr, &g), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_group_create(owner, nullptr), GRHEAP_ERR_INVALID);
  ASSERT_EQ(grheap_pin_group_create(owner, &g), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_group_add(nullptr, 1), GRHEAP_ERR_INVALID);
  void * object = nullptr;
  EXPECT_EQ(grheap_pin_owner_resolve(nullptr, 1, &object), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_owner_resolve(owner, 1, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_pin_group_count(nullptr), 0u);
  EXPECT_EQ(grheap_pin_owner_count(nullptr), 0u);
  EXPECT_EQ(grheap_pin_group_destroy(nullptr), GRHEAP_OK);
  EXPECT_EQ(grheap_pin_owner_destroy(nullptr), GRHEAP_OK);

  uint64_t id = id_of(w, new_node(w.heap, 1));
  ASSERT_EQ(grheap_pin_group_add(g, id), GRHEAP_OK);
  std::vector<GRHEAP_Result> off;
  std::thread([&] {
    GRHEAP_PinOwner * o2 = nullptr;
    GRHEAP_PinGroup * g2 = nullptr;
    void * p = nullptr;
    off.push_back(grheap_pin_owner_create(w.heap, nullptr, 1, &o2));
    off.push_back(grheap_pin_group_create(owner, &g2));
    off.push_back(grheap_pin_group_add(g, id));
    off.push_back(grheap_pin_owner_resolve(owner, id, &p));
    off.push_back(grheap_pin_group_destroy(g));
    off.push_back(grheap_pin_owner_destroy(owner));
  }).join();
  for (size_t i = 0; i < off.size(); i++) {
    EXPECT_EQ(off[i], GRHEAP_ERR_INVALID) << "call " << i << " off the owner thread";
  }
  EXPECT_EQ(grheap_pin_group_count(g), 1u) << "nothing changed";
  ASSERT_EQ(grheap_pin_owner_destroy(owner), GRHEAP_OK);
}

namespace {

/* What each pin-group call answered from inside a `destroy` hook, which runs
 * during a collection. */
struct DuringCollection {
  GRHEAP_Heap * heap = nullptr;
  GRHEAP_PinOwner * owner = nullptr;
  GRHEAP_PinGroup * group = nullptr;
  uint64_t id = 0;
  std::vector<GRHEAP_Result> results;
};
DuringCollection * g_during = nullptr;

void destroy_calls_pin_groups(void * payload) {
  (void)payload;
  DuringCollection * d = g_during;
  if (d == nullptr) {
    return;
  }
  GRHEAP_PinOwner * o = nullptr;
  GRHEAP_PinGroup * g = nullptr;
  d->results.push_back(grheap_pin_owner_create(d->heap, nullptr, 1, &o));
  d->results.push_back(grheap_pin_group_create(d->owner, &g));
  d->results.push_back(grheap_pin_group_add(d->group, d->id));
  d->results.push_back(grheap_pin_group_destroy(d->group));
  d->results.push_back(grheap_pin_owner_destroy(d->owner));
}

const GRHEAP_Type kCalling = GRHEAP_TYPE_INIT("calling", 16, nullptr,
    destroy_calls_pin_groups, nullptr, nullptr, nullptr);

} // namespace

TEST(PinGroup, EveryChangingCallIsRefusedDuringACollection) {
  HeapWorld w(steady());
  DuringCollection d;
  d.heap = w.heap;
  ASSERT_EQ(grheap_pin_owner_create(w.heap, nullptr, GRHEAP_PIN_UNLIMITED, &d.owner), GRHEAP_OK);
  ASSERT_EQ(grheap_pin_group_create(d.owner, &d.group), GRHEAP_OK);
  void * kept = new_node(w.heap, 1);
  ASSERT_EQ(grheap_root_add(w.heap, &kept), GRHEAP_OK) << "alive, so only the timing refuses the add";
  d.id = id_of(w, kept);
  void * dying = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kCalling, &dying), GRHEAP_OK);
  g_during = &d;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  g_during = nullptr;
  ASSERT_EQ(d.results.size(), 5u) << "the hook ran once";
  for (size_t i = 0; i < d.results.size(); i++) {
    EXPECT_EQ(d.results[i], GRHEAP_ERR_INVALID) << "call " << i;
  }
  EXPECT_EQ(grheap_pin_group_count(d.group), 0u) << "the add changed nothing";
  ASSERT_EQ(grheap_pin_owner_destroy(d.owner), GRHEAP_OK) << "and the owner is still whole";
  ASSERT_EQ(grheap_root_remove(w.heap, &kept), GRHEAP_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
