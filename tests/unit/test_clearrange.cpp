/**
 * @file
 *
 * A reference leaves the traced set only through a store: grheap_clear_range,
 * and barrier-verify's traced-set arm, which reports a slot that `trace` stopped
 * reporting while its last stored value was not zero. The planted defect is the
 * one the rule exists for, an array shortened by its length alone, and each
 * plant has the same shortening done through a store as its control.
 */

#include "../test_helpers.h"

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>

namespace {

/* An array whose trace reports its first `length` slots. */
struct Vec {
  uint64_t length;
  void * slot[4];
};

void vec_trace(GRHEAP_Tracer * tracer, void * payload) {
  Vec * v = static_cast<Vec *>(payload);
  for (uint64_t i = 0; i < v->length && i < 4; i++) {
    grheap_trace_slot(tracer, &v->slot[i]);
  }
}

const GRHEAP_Type kVec = GRHEAP_TYPE_INIT("vec", sizeof(Vec), vec_trace, nullptr, nullptr, nullptr, nullptr);

/* The same with encoded words. */
struct WordVec {
  uint64_t length;
  uint64_t slot[4];
};

void word_vec_trace(GRHEAP_Tracer * tracer, void * payload) {
  WordVec * v = static_cast<WordVec *>(payload);
  for (uint64_t i = 0; i < v->length && i < 4; i++) {
    grheap_trace_word(tracer, &v->slot[i]);
  }
}

const GRHEAP_Type kWordVec = GRHEAP_TYPE_INIT("word-vec", sizeof(WordVec), word_vec_trace, nullptr, nullptr, nullptr, nullptr);

// A reference is `address | 1`; a word with the low bits 2 is an immediate.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};

WorldConfig counting() {
  WorldConfig c = steady();
  c.verify = 1;  // count
  return c;
}

enum class Shrink { LengthOnly, ClearRange, StoreNull };

/* A rooted Vec holding three objects, shortened to one. */
uint64_t violations_after(Shrink how, bool also_collect) {
  HeapWorld w(counting());
  void * root = nullptr;
  EXPECT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  EXPECT_EQ(grheap_alloc(w.heap, &kVec, &root), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(root);
  for (int i = 0; i < 3; i++) {
    Node * n = new_node(w.heap, i, &kPlainNode);
    EXPECT_EQ(grheap_store(w.heap, v, &v->slot[i], n), GRHEAP_OK);
    v->length = static_cast<uint64_t>(i) + 1;
  }
  uint64_t before = 0;
  EXPECT_EQ(grheap_verify(w.heap, &before), GRHEAP_OK);
  EXPECT_EQ(before, 0u) << "a full vector has no violation";
  switch (how) {
  case Shrink::LengthOnly:
    break;
  case Shrink::ClearRange:
    EXPECT_EQ(grheap_clear_range(w.heap, v, &v->slot[1], 2 * sizeof(void *)), GRHEAP_OK);
    break;
  case Shrink::StoreNull:
    EXPECT_EQ(grheap_store(w.heap, v, &v->slot[1], nullptr), GRHEAP_OK);
    EXPECT_EQ(grheap_store(w.heap, v, &v->slot[2], nullptr), GRHEAP_OK);
    break;
  }
  v->length = 1;
  uint64_t found = 0;
  EXPECT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  if (also_collect) {
    uint64_t counted = w.stats().verify_violations;
    EXPECT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    found += w.stats().verify_violations - counted;
  }
  EXPECT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
  return found;
}

}  // namespace

TEST(ClearRange, ZeroesTheSlotsAndCountsEachAsAStore) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kVec, &root), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(root);
  for (int i = 0; i < 4; i++) {
    ASSERT_EQ(grheap_store(w.heap, v, &v->slot[i], new_node(w.heap, i, &kPlainNode)), GRHEAP_OK);
  }
  v->length = 4;
  void * kept0 = v->slot[0];
  void * kept3 = v->slot[3];
  uint64_t stores = w.stats().stores;
  ASSERT_EQ(grheap_clear_range(w.heap, v, &v->slot[1], 2 * sizeof(void *)), GRHEAP_OK);
  EXPECT_EQ(w.stats().stores, stores + 2);
  EXPECT_EQ(v->slot[0], kept0);
  EXPECT_EQ(v->slot[1], nullptr);
  EXPECT_EQ(v->slot[2], nullptr);
  EXPECT_EQ(v->slot[3], kept3);
  // Zero slots: nothing, and a NULL `first` is allowed.
  ASSERT_EQ(grheap_clear_range(w.heap, v, nullptr, 0), GRHEAP_OK);
  EXPECT_EQ(w.stats().stores, stores + 2);
  uint64_t found = 99;
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u) << "the shadow agrees with the cleared slots";
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(ClearRange, BadArgumentsAreRefusedAndWriteNothing) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kVec, &root), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(root);
  Node * n = new_node(w.heap, 1, &kPlainNode);
  ASSERT_EQ(grheap_store(w.heap, v, &v->slot[0], n), GRHEAP_OK);
  v->length = 1;
  uint64_t stores = w.stats().stores;
  const size_t one = sizeof(void *);
  EXPECT_EQ(grheap_clear_range(nullptr, v, &v->slot[0], one), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_clear_range(w.heap, v, nullptr, one), GRHEAP_ERR_INVALID);
  // A first slot that is not pointer-aligned, and a size that is not whole
  // pointer-wide slots.
  EXPECT_EQ(grheap_clear_range(w.heap, v,
                reinterpret_cast<unsigned char *>(&v->slot[0]) + 2, one),
      GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_clear_range(w.heap, v, &v->slot[0], one + 2), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_clear_range(w.heap, v, &v->slot[0], 3), GRHEAP_ERR_INVALID);
  EXPECT_EQ(v->slot[0], static_cast<void *>(n));
  EXPECT_EQ(w.stats().stores, stores);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(ClearRange, ClearsEncodedWordsAndRootSlotsToo) {
  WorldConfig c = counting();
  c.codec_set = true;
  c.codec = kTagged;
  HeapWorld w(c);
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kWordVec, &root), GRHEAP_OK);
  WordVec * v = static_cast<WordVec *>(root);
  Node * n = new_node(w.heap, 1, &kPlainNode);
  ASSERT_EQ(grheap_store_word(w.heap, v, &v->slot[0], addr(n) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, v, &v->slot[1], (42u << 2) | 2u), GRHEAP_OK);
  v->length = 2;
  ASSERT_EQ(grheap_clear_range(w.heap, v, &v->slot[0], 2 * sizeof(uint64_t)), GRHEAP_OK);
  v->length = 0;
  EXPECT_EQ(v->slot[0], 0u);
  EXPECT_EQ(v->slot[1], 0u);
  uint64_t found = 99;
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  // A root slot outside any object, with a NULL holder.
  void * words[2] = {n, n};
  ASSERT_EQ(grheap_clear_range(w.heap, nullptr, words, sizeof words), GRHEAP_OK);
  EXPECT_EQ(words[0], nullptr);
  EXPECT_EQ(words[1], nullptr);
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(TracedSet, AnArrayShortenedByItsLengthAloneIsAViolation) {
  EXPECT_EQ(violations_after(Shrink::LengthOnly, false), 2u) << "one per dropped slot";
  // Control: the same shortening, the slots cleared first.
  EXPECT_EQ(violations_after(Shrink::ClearRange, false), 0u);
  EXPECT_EQ(violations_after(Shrink::StoreNull, false), 0u);
}

TEST(TracedSet, EveryCollectionReportsItUntilTheSlotIsStoredTo) {
  EXPECT_EQ(violations_after(Shrink::LengthOnly, true), 4u) << "the verify call and the collection";
  EXPECT_EQ(violations_after(Shrink::ClearRange, true), 0u);
}

TEST(TracedSet, ALengthThatGrowsBackIsReportedAgainAndNoLongerViolates) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kVec, &root), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(root);
  ASSERT_EQ(grheap_store(w.heap, v, &v->slot[0], new_node(w.heap, 1, &kPlainNode)), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, v, &v->slot[1], new_node(w.heap, 2, &kPlainNode)), GRHEAP_OK);
  v->length = 1;
  uint64_t found = 0;
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 1u);
  v->length = 2;  // the slot is reported again: in the traced set, agreeing
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(TracedSet, AnObjectThatDiesTakesItsEntriesWithIt) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kVec, &root), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(root);
  ASSERT_EQ(grheap_store(w.heap, v, &v->slot[0], new_node(w.heap, 1, &kPlainNode)), GRHEAP_OK);
  v->length = 0;  // a violation while it lives
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
  uint64_t counted = w.stats().verify_violations;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);  // the walk sees it once, then it is swept
  EXPECT_EQ(w.stats().verify_violations - counted, 1u);
  // A new object in the same cell starts with no history.
  void * again = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &again), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kVec, &again), GRHEAP_OK);
  uint64_t found = 99;
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &again), GRHEAP_OK);
}

TEST(TracedSet, AStoreToAnUntracedFieldIsAViolationAndAWeakSlotIsNot) {
  // A type whose trace reports nothing: a reference stored into it through
  // the entry is outside the traced set from the start.
  static const GRHEAP_Type kBlind = GRHEAP_TYPE_INIT("blind", 16, nullptr, nullptr, nullptr, nullptr, nullptr);
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kBlind, &root), GRHEAP_OK);
  void ** field = static_cast<void **>(root);
  ASSERT_EQ(grheap_store(w.heap, root, field, new_node(w.heap, 1, &kPlainNode)), GRHEAP_OK);
  uint64_t found = 0;
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 1u);
  ASSERT_EQ(grheap_store(w.heap, root, field, nullptr), GRHEAP_OK);
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  // A weak cell's slot is not reported by trace either; the heap reports it.
  static const GRHEAP_WeakSpec kSpec = {GRHEAP_WEAK_CELL, 0, 0, 0, false, nullptr};
  static const GRHEAP_Type kCell = GRHEAP_TYPE_INIT("cell", 8, nullptr, nullptr, &kSpec, nullptr, nullptr);
  void * cell = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &cell), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, &cell), GRHEAP_OK);
  Node * t = new_node(w.heap, 2, &kPlainNode);
  void * hold = t;
  ASSERT_EQ(grheap_root_add(w.heap, &hold), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, cell, static_cast<void **>(cell), t), GRHEAP_OK);
  ASSERT_EQ(grheap_verify(w.heap, &found), GRHEAP_OK);
  EXPECT_EQ(found, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &hold), GRHEAP_OK);
  ASSERT_EQ(grheap_root_remove(w.heap, &cell), GRHEAP_OK);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(TracedSetDeathTest, AbortModeNamesTheTypeAndTheRule) {
  // Threadsafe re-executes the binary, so the aborting child's live heap is not
  // what a memory checker reports on; an emulator that cannot re-execute sets
  // GRHEAP_TEST_DEATH_FAST.
  ::testing::FLAGS_gtest_death_test_style =
      std::getenv("GRHEAP_TEST_DEATH_FAST") != nullptr ? "fast" : "threadsafe";
  EXPECT_DEATH(
      {
        WorldConfig c = steady();
        c.verify = 2;
        HeapWorld w(c);
        void * root = nullptr;
        (void)grheap_root_add(w.heap, &root);
        (void)grheap_alloc(w.heap, &kVec, &root);
        Vec * v = static_cast<Vec *>(root);
        (void)grheap_store(w.heap, v, &v->slot[0], new_node(w.heap, 1, &kPlainNode));
        v->length = 0;
        (void)grheap_collect(w.heap);
      },
      "a slot left the traced set without a store: object type \"vec\"");
}

/* Under the mark-step instrument's deletion discipline: an element dropped by
 * the length alone and moved to an object the marker already finished is lost
 * (the instrument reports it); cleared through the entry first, the barrier
 * sees it leave and it survives. */
namespace {

WorldConfig marking() {
  WorldConfig c = steady();
  c.mark_torture = GRHEAP_MARK_TORTURE_COUNT;
  c.verify = 0;  // the plant is a length change on purpose
  return c;
}

void point(HeapWorld & w) {
  ASSERT_EQ(grheap_gc_point(w.heap, GRHEAP_GC_POINT_CALL_OUT), GRHEAP_OK);
}

void to_deletion_boundary(HeapWorld & w) {
  for (int guard = 0; guard < 10000; guard++) {
    uint64_t before = w.stats().mark_cycles;
    point(w);
    uint64_t now = w.stats().mark_cycles;
    if (now != before && now % 2 == 1) {
      return;
    }
  }
  FAIL() << "no cycle boundary was reached";
}

uint64_t marking_violations(bool clear_first) {
  HeapWorld w(marking());
  void * a = nullptr;  // A -> V (vec) -> B
  void * n = nullptr;  // a root slot for a new object N
  EXPECT_EQ(grheap_root_add(w.heap, &a), GRHEAP_OK);
  EXPECT_EQ(grheap_root_add(w.heap, &n), GRHEAP_OK);
  EXPECT_EQ(grheap_alloc(w.heap, &kPlainNode, &a), GRHEAP_OK);
  void * vp = nullptr;
  EXPECT_EQ(grheap_alloc(w.heap, &kVec, &vp), GRHEAP_OK);
  EXPECT_EQ(grheap_store(w.heap, a, &static_cast<Node *>(a)->a, vp), GRHEAP_OK);
  Vec * v = static_cast<Vec *>(vp);
  EXPECT_EQ(grheap_store(w.heap, v, &v->slot[0], new_node(w.heap, 3, &kPlainNode)), GRHEAP_OK);
  v->length = 1;
  to_deletion_boundary(w);
  point(w);  // the cycle starts: A is grey
  EXPECT_EQ(grheap_alloc(w.heap, &kPlainNode, &n), GRHEAP_OK);  // N is born marked
  void * b = v->slot[0];
  EXPECT_EQ(grheap_store(w.heap, n, &static_cast<Node *>(n)->a, b), GRHEAP_OK);
  if (clear_first) {
    EXPECT_EQ(grheap_clear_range(w.heap, v, &v->slot[0], sizeof(void *)), GRHEAP_OK);
  }
  v->length = 0;
  uint64_t before = w.stats().mark_cycles;
  for (int guard = 0; guard < 10000 && w.stats().mark_cycles == before; guard++) {
    point(w);
  }
  EXPECT_GT(w.stats().mark_cycles, before);
  return w.stats().mark_violations;
}

}  // namespace

TEST(TracedSet, ALengthOnlyShrinkLosesAnEdgeWhileMarkingAndTheRangeClearKeepsIt) {
  EXPECT_GT(marking_violations(false), 0u);
  EXPECT_EQ(marking_violations(true), 0u);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
