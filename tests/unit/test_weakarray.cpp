/**
 * @file
 *
 * The weak array: many weak slots in one object, and the report of which a
 * collection cleared, which the collector makes without allocating.
 *
 * Every object a test needs across an allocation is kept by a root slot or a
 * handle, which is the discipline torture polices.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "../test_helpers.h"

#include <cstddef>
#include <cstring>
#include <vector>

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

namespace {

constexpr size_t kHead = 16;  // an id, and a count of what `cleared` was told

struct Arr {
  uint64_t id;
  uint64_t told;
  void * slot[1];  // really `n`
};

struct Report {
  GRHEAP_Heap * heap = nullptr;
  std::vector<size_t> cleared;  // indices, in the order reported
  int calls = 0;
  bool outside_valid = true;     // the query answers false outside a report
  int wrong_heap = 0;            // calls handed a heap that is not `heap`
  void reset() { cleared.clear(); calls = 0; wrong_heap = 0; }
};

Report & report() {
  static Report r;
  return r;
}

// The report is read through the heap `cleared` is handed; `r.heap` is only
// what the test expects it to be.
void arr_cleared(GRHEAP_Heap * heap, void * payload) {
  Report & r = report();
  r.calls++;
  r.wrong_heap += heap != r.heap;
  size_t cursor = 0;
  size_t index = 0;
  while (grheap_weak_cleared_next(heap, payload, &cursor, &index)) {
    r.cleared.push_back(index);
  }
  static_cast<Arr *>(payload)->told += r.cleared.size();
}

const GRHEAP_WeakSpec kArrSpec = {GRHEAP_WEAK_ARRAY, kHead, 0, 0, false, arr_cleared};
const GRHEAP_Type kArr = GRHEAP_TYPE_INIT("weak-array", kHead, nullptr, nullptr, &kArrSpec, nullptr, nullptr);

// The same array, with no report.
const GRHEAP_WeakSpec kQuietArrSpec = {GRHEAP_WEAK_ARRAY, kHead, 0, 0, false, nullptr};
const GRHEAP_Type kQuietArr = GRHEAP_TYPE_INIT("quiet-array", kHead, nullptr, nullptr, &kQuietArrSpec, nullptr, nullptr);

// An array of codec-encoded words: a reference is `address | 1`, and a word
// with the low bits 2 is an immediate that never dies.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
const GRHEAP_WeakSpec kWordArrSpec = {GRHEAP_WEAK_ARRAY, kHead, 0, 0, true, arr_cleared};
const GRHEAP_Type kWordArr = GRHEAP_TYPE_INIT_CODEC("word-array", kHead, nullptr, nullptr,
    &kWordArrSpec, nullptr, nullptr, &kTagged);

// No torture and no automatic collection: the one collection is the explicit one.
WorldConfig quiet() {
  WorldConfig c = steady();
  c.auto_collect = false;
  return c;
}

struct Rooted {
  HeapWorld & w;
  void * arr = nullptr;
  Rooted(HeapWorld & world, const GRHEAP_Type * type, size_t n) : w(world) {
    EXPECT_EQ(grheap_root_add(w.heap, &arr), GRHEAP_OK);
    EXPECT_EQ(grheap_alloc_sized(w.heap, type, kHead + n * 8, &arr), GRHEAP_OK);
    report().heap = w.heap;
    report().reset();
  }
  ~Rooted() { grheap_root_remove(w.heap, &arr); }
  Arr * a() { return static_cast<Arr *>(arr); }
};

void put(HeapWorld & w, Arr * a, size_t i, void * target) {
  ASSERT_EQ(grheap_store(w.heap, a, &a->slot[i], target), GRHEAP_OK);
}

GRHEAP_Handle * hold(HeapWorld & w, void * p) {
  GRHEAP_Handle * h = nullptr;
  EXPECT_EQ(grheap_handle_create(w.heap, p, &h), GRHEAP_OK);
  return h;
}

}  // namespace

TEST(WeakArray, TheSlotsOfADeadReferentAreClearedAndTheLiveOnesKept) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 8);
  Node * live = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, live);
  put(w, r.a(), 1, live);
  put(w, r.a(), 2, new_node(w.heap, 2));
  put(w, r.a(), 5, new_node(w.heap, 3));
  put(w, r.a(), 7, live);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(r.a()->slot[0], nullptr);
  EXPECT_EQ(r.a()->slot[1], live);
  EXPECT_EQ(r.a()->slot[2], nullptr);
  EXPECT_EQ(r.a()->slot[5], nullptr);
  EXPECT_EQ(r.a()->slot[7], live);
  EXPECT_EQ(w.stats().weak_cleared, 2u);
  grheap_handle_destroy(keep);
}

TEST(WeakArray, TheReportNamesEveryClearedSlotOnceInOrder) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 130);  // two bit words and a part
  for (size_t i : {0u, 3u, 63u, 64u, 65u, 127u, 129u}) {
    put(w, r.a(), i, new_node(w.heap, i));
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 1);
  EXPECT_EQ(report().wrong_heap, 0) << "cleared is handed the heap that cleared";
  EXPECT_EQ(report().cleared, (std::vector<size_t>{0, 3, 63, 64, 65, 127, 129}));
  // The slots a report names are already zero.
  for (size_t i : report().cleared) {
    EXPECT_EQ(r.a()->slot[i], nullptr);
  }
  // Nothing left to report: no call, and the bits were reset.
  report().reset();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 0);
}

TEST(WeakArray, OneCollectionsReportIsNotTheNextOnes) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 8);
  put(w, r.a(), 1, new_node(w.heap, 1));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{1}));
  report().reset();
  put(w, r.a(), 4, new_node(w.heap, 2));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{4}));
}

TEST(WeakArray, AnArrayThatLostNothingGetsNoCall) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 4);
  Node * live = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, live);
  put(w, r.a(), 0, live);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 0);
  grheap_handle_destroy(keep);
}

TEST(WeakArray, TheReportQueryIsRefusedOutsideTheReport) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 4);
  put(w, r.a(), 0, new_node(w.heap, 1));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  size_t cursor = 0;
  size_t index = 0;
  EXPECT_FALSE(grheap_weak_cleared_next(w.heap, r.arr, &cursor, &index));
  EXPECT_FALSE(grheap_weak_cleared_next(nullptr, r.arr, &cursor, &index));
  EXPECT_FALSE(grheap_weak_cleared_next(w.heap, nullptr, &cursor, &index));
  EXPECT_FALSE(grheap_weak_cleared_next(w.heap, r.arr, nullptr, &index));
  EXPECT_FALSE(grheap_weak_cleared_next(w.heap, r.arr, &cursor, nullptr));
}

TEST(WeakArray, AnArrayWithNoReportFunctionStillClears) {
  HeapWorld w(quiet());
  Rooted r(w, &kQuietArr, 4);
  put(w, r.a(), 2, new_node(w.heap, 1));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(r.a()->slot[2], nullptr);
  EXPECT_EQ(report().calls, 0);
}

TEST(WeakArray, AnArrayOfZeroSlotsIsAnObject) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 0);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_TRUE(grheap_contains(w.heap, r.arr));
}

TEST(WeakArray, ADeadArrayIsDroppedWithItsBitsAndNoCall) {
  HeapWorld w(quiet());
  long before = w.allocator.live;
  {
    void * arr = nullptr;
    ASSERT_EQ(grheap_alloc_sized(w.heap, &kArr, kHead + 64 * 8, &arr), GRHEAP_OK);
    EXPECT_GT(w.allocator.live, before);  // the bits (and the registry) are allocations
  }
  report().heap = w.heap;
  report().reset();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 0);
  EXPECT_EQ(w.stats().live_objects, 0u);
}

TEST(WeakArray, ASlotThatIsNotAHeapObjectIsCountedAndCleared) {
  HeapWorld w(quiet());
  Rooted r(w, &kArr, 4);
  // A wild word stored through the entry: counted as invalid, as for a weak
  // cell (a raw write would be a barrier-verify violation of its own).
  ASSERT_EQ(grheap_store(w.heap, r.a(), &r.a()->slot[1], reinterpret_cast<void *>(0x1230)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(r.a()->slot[1], nullptr);
  EXPECT_EQ(w.stats().invalid_pointers, 1u);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{1}));
}

TEST(WeakArray, TheTailMustBeWholeSlotsAndInsideThePayload) {
  HeapWorld w(quiet());
  void * p = nullptr;
  // Half a slot past a whole one (a raw slot is pointer-wide).
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kArr, kHead + sizeof(void *) * 3 / 2, &p),
      GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kArr, kHead - 8, &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kArr, kHead, &p), GRHEAP_OK);
  // A first slot that is not pointer-aligned, with a tail of whole slots.
  constexpr size_t kOddOffset = 8 + sizeof(void *) / 2;
  static const GRHEAP_WeakSpec odd = {GRHEAP_WEAK_ARRAY, kOddOffset, 0, 0, false, nullptr};
  static const GRHEAP_Type kOdd = GRHEAP_TYPE_INIT("odd-array", 16, nullptr, nullptr, &odd, nullptr, nullptr);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kOdd, kOddOffset + 16, &p), GRHEAP_ERR_INVALID);
}

TEST(WeakArray, EncodedSlotsKeepImmediatesAndClearDeadReferences) {
  WorldConfig c = quiet();
  c.codec_set = true;
  c.codec = kTagged;
  HeapWorld w(c);
  Rooted r(w, &kWordArr, 4);
  auto * words = reinterpret_cast<uint64_t *>(r.a()->slot);
  Node * live = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, live);
  ASSERT_EQ(grheap_store_word(w.heap, r.a(), &words[0], reinterpret_cast<uint64_t>(live) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.a(), &words[1], reinterpret_cast<uint64_t>(new_node(w.heap, 2)) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.a(), &words[2], 0x2Au /* low bits 2: an immediate */), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(words[0], reinterpret_cast<uint64_t>(live) | 1u);
  EXPECT_EQ(words[1], 0u);
  EXPECT_EQ(words[2], 0x2Au);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{1}));
  grheap_handle_destroy(keep);
}

TEST(WeakArray, TheCollectorAllocatesTheSameWhateverIsCleared) {
  // The report's bits are made with the array, so how many slots a collection
  // clears does not change what the collection allocates.
  auto calls_for = [](size_t dead) {
    HeapWorld w(quiet());
    Rooted r(w, &kArr, 2048);
    for (size_t i = 0; i < dead; i++) {
      put(w, r.a(), i, new_node(w.heap, i));
    }
    long before = w.allocator.calls;
    EXPECT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(report().cleared.size(), dead);
    return w.allocator.calls - before;
  };
  EXPECT_EQ(calls_for(1), calls_for(2000));
  EXPECT_EQ(calls_for(0), calls_for(2000));
}

TEST(WeakArray, TheReportWorksWithAnAllocatorThatRefusesEverythingDuringTheCollection) {
  // Not the whole collection (it needs a mark stack): the clearing and the
  // report themselves. Prime the mark stack's need away by having no graph to
  // trace beyond the array, then refuse every allocation from here.
  HeapWorld w(quiet());
  Rooted r(w, &kQuietArr, 256);
  for (size_t i = 0; i < 256; i++) {
    put(w, r.a(), i, new_node(w.heap, i));
  }
  // A leaf array: nothing to trace, so the collection needs no allocation.
  w.allocator.fail_all = true;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  w.allocator.fail_all = false;
  for (size_t i = 0; i < 256; i++) {
    EXPECT_EQ(r.a()->slot[i], nullptr) << i;
  }
}

TEST(WeakArray, ALargeArrayWithOneLiveEntryInAThousandClearsInOneWalk) {
  HeapWorld w(quiet());
  const size_t n = 20000;
  Rooted r(w, &kArr, n);
  std::vector<GRHEAP_Handle *> keep;
  for (size_t i = 0; i < n; i++) {
    Node * t = new_node(w.heap, i);
    if (i % 1000 == 0) {
      keep.push_back(hold(w, t));
    }
    put(w, r.a(), i, t);
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 1);
  EXPECT_EQ(report().cleared.size(), n - n / 1000);
  size_t live = 0;
  for (size_t i = 0; i < n; i++) {
    live += r.a()->slot[i] != nullptr;
  }
  EXPECT_EQ(live, n / 1000);
  for (auto * h : keep) {
    grheap_handle_destroy(h);
  }
}

TEST(WeakArray, ItIsRightWhenACollectionRunsAtEveryAllocation) {
  WorldConfig c;
  c.torture = 1;
  c.relocate = 0;
  c.mark_torture = 0;
  HeapWorld w(c);
  Rooted r(w, &kArr, 16);
  std::vector<GRHEAP_Handle *> keep;
  for (size_t i = 0; i < 16; i++) {
    void * t = nullptr;
    ASSERT_EQ(grheap_alloc(w.heap, &kPlainNode, &t), GRHEAP_OK);
    if (i % 2 == 0) {
      keep.push_back(hold(w, t));
    }
    put(w, r.a(), i, t);
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  for (size_t i = 0; i < 16; i++) {
    EXPECT_EQ(r.a()->slot[i] != nullptr, i % 2 == 0) << i;
  }
  for (auto * h : keep) {
    grheap_handle_destroy(h);
  }
}

TEST(WeakArray, AnArrayInAnArenaNeverClears) {
  WorldConfig c;
  c.mode = GRHEAP_MODE_ARENA;
  HeapWorld w(c);
  void * arr = nullptr;
  ASSERT_EQ(grheap_alloc_sized(w.heap, &kArr, kHead + 32, &arr), GRHEAP_OK);
  void * t = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kPlainNode, &t), GRHEAP_OK);
  static_cast<Arr *>(arr)->slot[0] = t;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(static_cast<Arr *>(arr)->slot[0], t);
}

TEST(WeakArray, EveryAllocatorFailureWhileMakingArraysLeavesTheHeapAsItWas) {
  for (long fail = 1; fail < 40; fail++) {
    HeapWorld w(quiet());
    long live_before = w.allocator.live;
    w.allocator.fail_at = w.allocator.calls + fail;
    void * arr = nullptr;
    GRHEAP_Result r = grheap_alloc_sized(w.heap, &kArr, kHead + 4096 * 8, &arr);
    w.allocator.fail_at = 0;
    if (r != GRHEAP_OK) {
      EXPECT_EQ(w.stats().live_objects, 0u) << fail;
      EXPECT_EQ(w.allocator.live, live_before + 0) << "a failed allocation kept memory, fail=" << fail;
    }
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
