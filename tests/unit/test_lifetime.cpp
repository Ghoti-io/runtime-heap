/**
 * @file
 *
 * Allocation with a lifetime hint (grheap_alloc_with). The hint changes cost
 * and never meaning: with one generation it changes only a counter, so these
 * tests hold the meaning fixed: both hints behave as grheap_alloc_sized does,
 * fail as it does, and what they allocate is collected as any object is.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "../test_helpers.h"

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

namespace {

const GRHEAP_Type kBlob = GRHEAP_TYPE_INIT("blob", 16, nullptr, nullptr, nullptr, nullptr, nullptr);

struct Arr {
  uint64_t id;
  uint64_t spare;
  void * slot[1];
};
const GRHEAP_WeakSpec kArrSpec = {GRHEAP_WEAK_ARRAY, 16, 0, 0, false, nullptr};
const GRHEAP_Type kArr = GRHEAP_TYPE_INIT("arr", 16, nullptr, nullptr, &kArrSpec, nullptr, nullptr);

}  // namespace

TEST(Lifetime, BothHintsAllocateAZeroedObjectOfTheRequestedSize) {
  HeapWorld w(steady());
  for (GRHEAP_Lifetime hint : {GRHEAP_LIFETIME_DEFAULT, GRHEAP_LIFETIME_LONG}) {
    void * p = nullptr;
    ASSERT_EQ(grheap_alloc_with(w.heap, &kBlob, 200, hint, &p), GRHEAP_OK);
    ASSERT_NE(p, nullptr);
    size_t size = 0;
    ASSERT_EQ(grheap_size_of(w.heap, p, &size), GRHEAP_OK);
    EXPECT_EQ(size, 200u);
    const auto * bytes = static_cast<const unsigned char *>(p);
    for (size_t i = 0; i < 200; i++) {
      ASSERT_EQ(bytes[i], 0u) << i;
    }
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 16, 0u);
  }
  EXPECT_EQ(w.stats().live_objects, 2u);
}

TEST(Lifetime, OnlyTheLongHintIsCountedAndNothingElseDiffers) {
  HeapWorld w(steady());
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, GRHEAP_LIFETIME_DEFAULT, &p), GRHEAP_OK);
  EXPECT_EQ(w.stats().long_lived_allocations, 0u);
  GRHEAP_Stats a = w.stats();
  ASSERT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, GRHEAP_LIFETIME_LONG, &p), GRHEAP_OK);
  GRHEAP_Stats b = w.stats();
  EXPECT_EQ(b.long_lived_allocations, 1u);
  EXPECT_EQ(b.live_objects, a.live_objects + 1);
  EXPECT_EQ(b.live_bytes - a.live_bytes, a.live_bytes) << "the same cell as the default hint's";
  EXPECT_EQ(b.allocations, a.allocations + 1);
}

TEST(Lifetime, ALongLivedObjectIsCollectedWhenUnreachableAndKeptWhenReached) {
  HeapWorld w(steady());
  void * kept = nullptr;
  void * dropped = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &kept), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, GRHEAP_LIFETIME_LONG, &kept), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, GRHEAP_LIFETIME_LONG, &dropped), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().live_objects, 1u);
  EXPECT_TRUE(grheap_contains(w.heap, kept));
  ASSERT_EQ(grheap_root_remove(w.heap, &kept), GRHEAP_OK);
}

TEST(Lifetime, AWeakTypeIsCheckedAndRegisteredAsWithTheOtherEntries) {
  HeapWorld w(steady());
  void * p = nullptr;
  // Half a slot past a whole one (a raw slot is pointer-wide).
  EXPECT_EQ(grheap_alloc_with(w.heap, &kArr, 16 + sizeof(void *) * 3 / 2, GRHEAP_LIFETIME_LONG, &p),
      GRHEAP_ERR_INVALID);
  EXPECT_EQ(w.stats().long_lived_allocations, 0u) << "a refused allocation is not counted";
  ASSERT_EQ(grheap_alloc_with(w.heap, &kArr, 16 + 16, GRHEAP_LIFETIME_LONG, &p), GRHEAP_OK);
  EXPECT_EQ(w.stats().weak_objects, 1u);
}

TEST(Lifetime, ALifetimeOutsideTheEnumIsRefusedWithNothingChanged) {
  HeapWorld w(steady());
  void * p = &w;
  GRHEAP_Stats before = w.stats();
  EXPECT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, static_cast<GRHEAP_Lifetime>(2), &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, static_cast<GRHEAP_Lifetime>(-1), &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(p, static_cast<void *>(&w)) << "the out parameter is written only on success";
  GRHEAP_Stats after = w.stats();
  EXPECT_EQ(after.allocations, before.allocations);
  EXPECT_EQ(after.live_objects, before.live_objects);
}

TEST(Lifetime, TheArgumentsAreCheckedAsGrheapAllocSizedChecksThem) {
  HeapWorld w(steady());
  void * p = nullptr;
  EXPECT_EQ(grheap_alloc_with(nullptr, &kBlob, 16, GRHEAP_LIFETIME_LONG, &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_with(w.heap, nullptr, 16, GRHEAP_LIFETIME_LONG, &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_with(w.heap, &kBlob, 16, GRHEAP_LIFETIME_LONG, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_with(w.heap, &kBlob, SIZE_MAX, GRHEAP_LIFETIME_LONG, &p), GRHEAP_ERR_OOM);
  EXPECT_EQ(w.stats().long_lived_allocations, 0u);
}

TEST(Lifetime, AnAllocatorFailureIsTheSameForBothHintsAndNeitherCountsIt) {
  for (GRHEAP_Lifetime hint : {GRHEAP_LIFETIME_DEFAULT, GRHEAP_LIFETIME_LONG}) {
    HeapWorld w(steady());
    void * p = nullptr;
    w.allocator.fail_all = true;
    GRHEAP_Result with = grheap_alloc_with(w.heap, &kBlob, 1 << 20, hint, &p);
    GRHEAP_Result sized = grheap_alloc_sized(w.heap, &kBlob, 1 << 20, &p);
    w.allocator.fail_all = false;
    EXPECT_NE(with, GRHEAP_OK);
    EXPECT_EQ(with, sized) << "failure is not the hint's concern";
    EXPECT_EQ(w.stats().long_lived_allocations, 0u);
    EXPECT_EQ(w.stats().live_objects, 0u);
  }
}

TEST(Lifetime, ItIsRightWhenACollectionRunsAtEveryAllocation) {
  WorldConfig c;
  c.torture = 1;
  c.relocate = 0;
  c.mark_torture = 0;
  HeapWorld w(c);
  void * head = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &head), GRHEAP_OK);
  for (int i = 0; i < 20; i++) {
    void * n = nullptr;
    ASSERT_EQ(grheap_alloc_with(w.heap, &kPlainNode, sizeof(Node), i % 2 ? GRHEAP_LIFETIME_LONG : GRHEAP_LIFETIME_DEFAULT, &n), GRHEAP_OK);
    static_cast<Node *>(n)->id = i;
    ASSERT_EQ(grheap_store(w.heap, n, &static_cast<Node *>(n)->a, head), GRHEAP_OK);
    head = n;
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().live_objects, 20u);
  EXPECT_EQ(w.stats().long_lived_allocations, 10u);
  ASSERT_EQ(grheap_root_remove(w.heap, &head), GRHEAP_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
