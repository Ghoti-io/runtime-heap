/**
 * @file
 *
 * Reading weak slots through the heap (grheap_weak_read and its relatives) and
 * the poison arm that makes a plain load visible.
 *
 * The planted defects are the point: a weak slot loaded directly, and stored
 * into another object, must be caught by the poison arm, and under a snapshot
 * barrier by the mark-step torture; the same code through the entry must not.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "../test_helpers.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

namespace {

// A weak cell with a strong slot beside it.
struct Cell {
  void * strong;
  void * weak;
  uint64_t id;
};
void cell_trace(GRHEAP_Tracer * t, void * p) {
  grheap_trace_slot(t, &static_cast<Cell *>(p)->strong);
}
const GRHEAP_WeakSpec kCellSpec = {GRHEAP_WEAK_CELL, offsetof(Cell, weak), 0, 0, false, nullptr};
const GRHEAP_Type kCell = GRHEAP_TYPE_INIT("cell", sizeof(Cell), cell_trace, nullptr, &kCellSpec, nullptr, nullptr);

// A weak array after a two-word head.
struct Arr {
  uint64_t id;
  uint64_t spare;
  void * slot[1];
};
const GRHEAP_WeakSpec kArrSpec = {GRHEAP_WEAK_ARRAY, 16, 0, 0, false, nullptr};
const GRHEAP_Type kArr = GRHEAP_TYPE_INIT("arr", 16, nullptr, nullptr, &kArrSpec, nullptr, nullptr);

// An ephemeron.
struct Eph {
  void * key;
  void * value;
};
const GRHEAP_WeakSpec kEphSpec = {GRHEAP_EPHEMERON, 0, offsetof(Eph, key), offsetof(Eph, value), false, nullptr};
const GRHEAP_Type kEph = GRHEAP_TYPE_INIT("eph", sizeof(Eph), nullptr, nullptr, &kEphSpec, nullptr, nullptr);

// Encoded words: a reference is `address | 1`; low bits 2 is an immediate.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
struct WordCell {
  uint64_t weak;
};
const GRHEAP_WeakSpec kWordSpec = {GRHEAP_WEAK_CELL, 0, 0, 0, true, nullptr};
const GRHEAP_Type kWordCell = GRHEAP_TYPE_INIT_CODEC("word-cell", sizeof(WordCell), nullptr,
    nullptr, &kWordSpec, nullptr, nullptr, &kTagged);

WorldConfig plain() {
  WorldConfig c = steady();
  c.auto_collect = false;
  c.weak_poison = 0;
  c.verify = 1;  // count
  return c;
}
WorldConfig plain_codec() {
  WorldConfig c = plain();
  c.codec_set = true;
  c.codec = kTagged;
  return c;
}
WorldConfig poisoned() {
  WorldConfig c = plain();
  c.weak_poison = 1;
  return c;
}
WorldConfig poisoned_codec() {
  WorldConfig c = poisoned();
  c.codec_set = true;
  c.codec = kTagged;
  return c;
}

struct Rooted {
  HeapWorld & w;
  void * p = nullptr;
  Rooted(HeapWorld & world, const GRHEAP_Type * type, size_t bytes = 0) : w(world) {
    EXPECT_EQ(grheap_root_add(w.heap, &p), GRHEAP_OK);
    EXPECT_EQ(bytes == 0 ? grheap_alloc(w.heap, type, &p)
                         : grheap_alloc_sized(w.heap, type, bytes, &p), GRHEAP_OK);
  }
  ~Rooted() { grheap_root_remove(w.heap, &p); }
  template <typename T> T * as() { return static_cast<T *>(p); }
};

GRHEAP_Handle * hold(HeapWorld & w, void * p) {
  GRHEAP_Handle * h = nullptr;
  EXPECT_EQ(grheap_handle_create(w.heap, p, &h), GRHEAP_OK);
  return h;
}

uint64_t raw_word(const void * slot) {
  uint64_t v;
  std::memcpy(&v, slot, sizeof v);
  return v;
}

}  // namespace

// ---- what a read returns --------------------------------------------------

TEST(WeakRead, ReturnsTheReferentOfACellAnArrayElementAndAnEphemeronsKeyAndValue) {
  HeapWorld w(plain());
  Rooted cell(w, &kCell);
  Rooted arr(w, &kArr, 16 + 3 * 8);
  Rooted eph(w, &kEph);
  Node * t = new_node(w.heap, 1);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[2], t), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, eph.as<Eph>(), &eph.as<Eph>()->key, t), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, eph.as<Eph>(), &eph.as<Eph>()->value, t), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak), t);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[2]), t);
  EXPECT_EQ(grheap_weak_read(w.heap, eph.p, &eph.as<Eph>()->key), t);
  EXPECT_EQ(grheap_weak_read(w.heap, eph.p, &eph.as<Eph>()->value), t);
  // The holder may be left out: it is found from the slot.
  EXPECT_EQ(grheap_weak_read(w.heap, nullptr, &arr.as<Arr>()->slot[2]), t);
  // Empty slots read NULL.
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[0]), nullptr);
  EXPECT_EQ(w.stats().verify_violations, 0u);
}

TEST(WeakRead, AClearedSlotReadsNullAndSoDoesAnEmptyOne) {
  HeapWorld w(plain());
  Rooted cell(w, &kCell);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, new_node(w.heap, 1)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak), nullptr);
  EXPECT_TRUE(grheap_weak_equals(w.heap, &cell.as<Cell>()->weak, nullptr));
}

TEST(WeakRead, AWordThatNamesNoLiveObjectReadsAsClearedWhateverTheCause) {
  // What a freed referent leaves in a slot not yet reached by clearing.
  HeapWorld w(plain());
  Rooted arr(w, &kArr, 16 + 2 * sizeof(void *));
  arr.as<Arr>()->slot[0] = reinterpret_cast<void *>(0x7f0000001230);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[0]), nullptr);
  EXPECT_TRUE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[0], nullptr));
  EXPECT_FALSE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[0], arr.p));
  EXPECT_EQ(w.stats().invalid_pointers, 0u) << "a read does not count; the collector does";
}

TEST(WeakRead, ReadWordReturnsTheStoredWordImmediatesIncluded) {
  HeapWorld w(plain_codec());
  Rooted cell(w, &kWordCell);
  Node * t = new_node(w.heap, 1);
  uint64_t * slot = &cell.as<WordCell>()->weak;
  uint64_t word = reinterpret_cast<uint64_t>(t) | 1u;
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, word), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read_word(w.heap, cell.p, slot), word);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, slot), t) << "decoded with the type's codec";
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, 0x2Au), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read_word(w.heap, cell.p, slot), 0x2Au) << "an immediate is kept";
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, slot), nullptr) << "and is no object";
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, word), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read_word(w.heap, cell.p, slot), 0u) << "a dead referent reads 0";
}

TEST(WeakRead, EqualsComparesWithoutMakingAStrongReference) {
  HeapWorld w(plain());
  Rooted arr(w, &kArr, 16 + 2 * sizeof(void *));
  Node * a = new_node(w.heap, 1);
  Node * b = new_node(w.heap, 2);
  ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[0], a), GRHEAP_OK);
  EXPECT_TRUE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[0], a));
  EXPECT_FALSE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[0], b));
  EXPECT_FALSE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[0], nullptr));
  EXPECT_TRUE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[1], nullptr));
  EXPECT_FALSE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[1], a));
}

TEST(WeakRead, AnEncodedSlotThatIsEmptyOrClearedEqualsNull) {
  // Under this codec the word 0 is no reference, so decoding alone would take
  // an empty slot for one that holds an immediate.
  HeapWorld w(plain_codec());
  Rooted cell(w, &kWordCell);
  uint64_t * slot = &cell.as<WordCell>()->weak;
  EXPECT_TRUE(grheap_weak_equals(w.heap, slot, nullptr)) << "never stored to";
  Node * t = new_node(w.heap, 1);
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, reinterpret_cast<uint64_t>(t) | 1u), GRHEAP_OK);
  EXPECT_TRUE(grheap_weak_equals(w.heap, slot, t));
  EXPECT_FALSE(grheap_weak_equals(w.heap, slot, nullptr));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_TRUE(grheap_weak_equals(w.heap, slot, nullptr)) << "cleared by the collection";
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, 0x2Au), GRHEAP_OK);
  EXPECT_FALSE(grheap_weak_equals(w.heap, slot, nullptr)) << "an immediate is not empty";
}

TEST(WeakRead, ASlotThatIsNotWeakIsAViolationAndReadsNull) {
  HeapWorld w(plain());
  Rooted cell(w, &kCell);
  Node * t = new_node(w.heap, 1);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->strong, t), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->strong), nullptr);
  EXPECT_EQ(w.stats().verify_violations, 1u);
  void * on_the_stack = t;
  EXPECT_EQ(grheap_weak_read(w.heap, nullptr, &on_the_stack), nullptr);
  EXPECT_EQ(w.stats().verify_violations, 2u);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, nullptr), nullptr);
  EXPECT_EQ(grheap_weak_read(nullptr, cell.p, &cell.as<Cell>()->weak), nullptr);
  // A slot past the end of an array is not one of its slots.
  Rooted arr(w, &kArr, 16 + 2 * sizeof(void *));
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[2]), nullptr);
  EXPECT_EQ(w.stats().verify_violations, 3u);
}

TEST(WeakRead, AReadIsNotAGcPointAndNeverCollects) {
  WorldConfig c = plain();
  c.torture = 1;  // a collection at every allocation point
  c.relocate = 0;
  HeapWorld w(c);
  Rooted cell(w, &kCell);
  Node * t = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, t);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t), GRHEAP_OK);
  uint64_t collections = w.stats().collections;
  auto seen_points = [&] {
    uint64_t total = 0;
    for (int k = 0; k < GRHEAP_GC_POINT_KIND_COUNT; k++) {
      uint64_t n = 0;
      EXPECT_EQ(grheap_gc_point_counts(w.heap, static_cast<GRHEAP_GcPointKind>(k), &n, nullptr), GRHEAP_OK);
      total += n;
    }
    return total;
  };
  uint64_t seen = seen_points();
  for (int i = 0; i < 100; i++) {
    EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak), t);
    EXPECT_TRUE(grheap_weak_equals(w.heap, &cell.as<Cell>()->weak, t));
  }
  EXPECT_EQ(w.stats().collections, collections);
  EXPECT_EQ(seen_points(), seen);
  grheap_handle_destroy(keep);
}

// ---- the poison arm -------------------------------------------------------

TEST(WeakPoison, AWeakSlotIsNotAReferenceInMemoryAndReadsBackThroughTheEntry) {
  HeapWorld w(poisoned());
  Rooted cell(w, &kCell);
  Rooted arr(w, &kArr, 16 + 4 * 8);
  Node * t = new_node(w.heap, 1);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[3], t), GRHEAP_OK);
  EXPECT_NE(raw_word(&cell.as<Cell>()->weak), reinterpret_cast<uint64_t>(t));
  EXPECT_NE(raw_word(&arr.as<Arr>()->slot[3]), reinterpret_cast<uint64_t>(t));
  EXPECT_EQ(raw_word(&arr.as<Arr>()->slot[0]), 0u) << "empty stays empty";
  EXPECT_FALSE(grheap_contains(w.heap, cell.as<Cell>()->weak)) << "no longer a reference";
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak), t);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[3]), t);
  EXPECT_TRUE(grheap_weak_equals(w.heap, &arr.as<Arr>()->slot[3], t));
  EXPECT_EQ(w.stats().verify_violations, 0u);
  // A strong slot is not touched.
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->strong, t), GRHEAP_OK);
  EXPECT_EQ(cell.as<Cell>()->strong, t);
}

TEST(WeakPoison, StoringNullEmptiesASlotAndARangeStoreMasksEachWeakSlot) {
  HeapWorld w(poisoned());
  Rooted arr(w, &kArr, 16 + 4 * 8);
  Node * t = new_node(w.heap, 1);
  void * src[4] = {t, nullptr, t, nullptr};
  ASSERT_EQ(grheap_store_range(w.heap, arr.p, &arr.as<Arr>()->slot[0], src, 4), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[0]), t);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[1]), nullptr);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[2]), t);
  EXPECT_NE(raw_word(&arr.as<Arr>()->slot[0]), reinterpret_cast<uint64_t>(t));
  ASSERT_EQ(grheap_store(w.heap, arr.p, &arr.as<Arr>()->slot[0], nullptr), GRHEAP_OK);
  EXPECT_EQ(raw_word(&arr.as<Arr>()->slot[0]), 0u);
  EXPECT_EQ(w.stats().verify_violations, 0u);
}

TEST(WeakPoison, TheCollectorStillClearsDeadSlotsAndKeepsLiveOnes) {
  HeapWorld w(poisoned());
  Rooted cell(w, &kCell);
  Rooted arr(w, &kArr, 16 + 4 * 8);
  Rooted eph(w, &kEph);
  Node * live = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, live);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, new_node(w.heap, 2)), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[0], live), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[1], new_node(w.heap, 3)), GRHEAP_OK);
  Node * key = new_node(w.heap, 4);
  GRHEAP_Handle * hk = hold(w, key);
  ASSERT_EQ(grheap_store(w.heap, eph.as<Eph>(), &eph.as<Eph>()->key, key), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, eph.as<Eph>(), &eph.as<Eph>()->value, new_node(w.heap, 5)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak), nullptr);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[0]), live);
  EXPECT_EQ(grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[1]), nullptr);
  EXPECT_EQ(raw_word(&arr.as<Arr>()->slot[1]), 0u);
  // The ephemeron's value is held while its key is live.
  EXPECT_EQ(grheap_weak_read(w.heap, eph.p, &eph.as<Eph>()->key), key);
  Node * value = static_cast<Node *>(grheap_weak_read(w.heap, eph.p, &eph.as<Eph>()->value));
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->id, 5u);
  EXPECT_EQ(w.stats().invalid_pointers, 0u);
  EXPECT_EQ(w.stats().verify_violations, 0u);
  grheap_handle_destroy(hk);
  grheap_handle_destroy(keep);
}

TEST(WeakPoison, EncodedSlotsAreMaskedToo) {
  HeapWorld w(poisoned_codec());
  Rooted cell(w, &kWordCell);
  Node * t = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, t);
  uint64_t word = reinterpret_cast<uint64_t>(t) | 1u;
  uint64_t * slot = &cell.as<WordCell>()->weak;
  ASSERT_EQ(grheap_store_word(w.heap, cell.p, slot, word), GRHEAP_OK);
  EXPECT_NE(raw_word(slot), word);
  EXPECT_EQ(grheap_weak_read_word(w.heap, cell.p, slot), word);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell.p, slot), t);
  grheap_handle_destroy(keep);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(raw_word(slot), 0u);
  EXPECT_EQ(w.stats().verify_violations, 0u);
}

// The planted plain load: the weak slot is read directly and the value stored
// into a strong slot of another object.
TEST(WeakPoison, APlainLoadStoredIntoATracedSlotIsCaughtAtTheNextCollection) {
  for (bool through_the_entry : {false, true}) {
    HeapWorld w(poisoned());
    Rooted cell(w, &kCell);
    Rooted holder(w, &kPlainNode);
    Node * t = new_node(w.heap, 1);
    GRHEAP_Handle * keep = hold(w, t);
    ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t), GRHEAP_OK);
    void * loaded = through_the_entry
        ? grheap_weak_read(w.heap, cell.p, &cell.as<Cell>()->weak)
        : cell.as<Cell>()->weak;  // the defect: a plain load
    ASSERT_EQ(grheap_store(w.heap, holder.as<Node>(), &holder.as<Node>()->a, loaded), GRHEAP_OK);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    if (through_the_entry) {
      EXPECT_EQ(w.stats().verify_violations, 0u) << "the control: the same code through the entry";
      EXPECT_EQ(holder.as<Node>()->a, t);
    } else {
      EXPECT_GE(w.stats().verify_violations, 1u) << "the planted plain load went unseen";
    }
    grheap_handle_destroy(keep);
  }
}

TEST(WeakPoison, APlainLoadOfAnArrayElementOrAnEncodedWordIsCaughtToo) {
  {
    HeapWorld w(poisoned());
    Rooted arr(w, &kArr, 16 + 2 * sizeof(void *));
    Rooted holder(w, &kPlainNode);
    Node * t = new_node(w.heap, 1);
    GRHEAP_Handle * keep = hold(w, t);
    ASSERT_EQ(grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[1], t), GRHEAP_OK);
    ASSERT_EQ(grheap_store(w.heap, holder.as<Node>(), &holder.as<Node>()->b, arr.as<Arr>()->slot[1]), GRHEAP_OK);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_GE(w.stats().verify_violations, 1u);
    grheap_handle_destroy(keep);
  }
  {
    // An encoded holder slot that takes the plainly loaded word.
    struct Both {
      uint64_t strong;
    };
    static const GRHEAP_Type kBoth = GRHEAP_TYPE_INIT_CODEC("both", sizeof(Both),
        [](GRHEAP_Tracer * tr, void * p) { grheap_trace_word(tr, &static_cast<Both *>(p)->strong); },
        nullptr, nullptr, nullptr, nullptr, &kTagged);
    HeapWorld w(poisoned_codec());
    Rooted cell(w, &kWordCell);
    Rooted holder(w, &kBoth);
    Node * t = new_node(w.heap, 1);
    GRHEAP_Handle * keep = hold(w, t);
    ASSERT_EQ(grheap_store_word(w.heap, cell.p, &cell.as<WordCell>()->weak, reinterpret_cast<uint64_t>(t) | 1u), GRHEAP_OK);
    ASSERT_EQ(grheap_store_word(w.heap, holder.p, &holder.as<Both>()->strong, cell.as<WordCell>()->weak), GRHEAP_OK);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_GE(w.stats().verify_violations, 1u);
    grheap_handle_destroy(keep);
  }
}

TEST(WeakPoison, WithoutTheArmAPlainLoadIsNotSeen) {
  // The arm is what finds it: this is why a gate runs with it on.
  HeapWorld w(plain());
  Rooted cell(w, &kCell);
  Rooted holder(w, &kPlainNode);
  Node * t = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, t);
  ASSERT_EQ(grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, holder.as<Node>(), &holder.as<Node>()->a, cell.as<Cell>()->weak), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().verify_violations, 0u);
  grheap_handle_destroy(keep);
}

TEST(WeakPoison, AbortModeNamesThePlainLoad) {
  ::testing::FLAGS_gtest_death_test_style =
      std::getenv("GRHEAP_TEST_DEATH_FAST") != nullptr ? "fast" : "threadsafe";
  EXPECT_DEATH(
      {
        WorldConfig c = poisoned();
        c.verify = 2;  // abort
        HeapWorld w(c);
        Rooted cell(w, &kCell);
        Rooted holder(w, &kPlainNode);
        Node * t = new_node(w.heap, 1);
        GRHEAP_Handle * keep = hold(w, t);
        grheap_store(w.heap, cell.as<Cell>(), &cell.as<Cell>()->weak, t);
        grheap_store(w.heap, holder.as<Node>(), &holder.as<Node>()->a, cell.as<Cell>()->weak);
        grheap_collect(w.heap);
        grheap_handle_destroy(keep);
      },
      "loaded without grheap_weak_read");
}


// ---- a snapshot barrier ---------------------------------------------------

namespace {

WorldConfig cycling() {
  WorldConfig c = steady();
  c.auto_collect = false;
  c.mark_torture = GRHEAP_MARK_TORTURE_COUNT;
  c.verify = 0;
  c.weak_poison = 0;
  return c;
}

void point(HeapWorld & w) {
  ASSERT_EQ(grheap_gc_point(w.heap, GRHEAP_GC_POINT_CALL_OUT), GRHEAP_OK);
}

// Runs points until a cycle has just finished, leaving the next to be the
// deletion (true) or the insertion (false) discipline; they alternate, from
// insertion.
void to_boundary(HeapWorld & w, bool deletion) {
  for (int guard = 0; guard < 10000; guard++) {
    uint64_t before = w.stats().mark_cycles;
    point(w);
    uint64_t now = w.stats().mark_cycles;
    if (now != before && (now % 2 == 1) == deletion) {
      return;
    }
  }
  FAIL() << "no cycle boundary was reached";
}

void finish_cycle(HeapWorld & w) {
  uint64_t before = w.stats().mark_cycles;
  for (int guard = 0; guard < 10000 && w.stats().mark_cycles == before; guard++) {
    point(w);
  }
  ASSERT_GT(w.stats().mark_cycles, before);
}

// An object held only weakly is loaded from its slot mid-cycle and stored into
// an object the marker has finished (born marked). The weakly held object must
// exist, unmarked and not born marked, when the cycle starts: it is held by a
// root across the end of the previous cycle, and the root is dropped while the
// marker is idle.
uint64_t violations(bool deletion, int how /* 0 plain, 1 entry */) {
  HeapWorld w(cycling());
  Rooted arr(w, &kArr, 16 + 2 * sizeof(void *));
  Rooted chain(w, &kPlainNode);  // grey work, so the cycle outlasts the steps
  void * tail = chain.p;
  for (int i = 0; i < 40; i++) {
    Node * next = new_node(w.heap, i, &kPlainNode);
    grheap_store(w.heap, tail, &static_cast<Node *>(tail)->a, next);
    tail = next;
  }
  Rooted keep(w, &kPlainNode);
  void * weak_only = keep.p;
  grheap_store(w.heap, arr.as<Arr>(), &arr.as<Arr>()->slot[0], weak_only);
  to_boundary(w, deletion);
  keep.p = nullptr;  // the marker is idle: no GC point, no barrier
  point(w);  // the cycle starts: the roots are scanned, weak_only is not among them
  void * n = nullptr;
  EXPECT_EQ(grheap_alloc(w.heap, &kPlainNode, &n), GRHEAP_OK);  // born marked
  void * loaded = how == 0 ? arr.as<Arr>()->slot[0]
                           : grheap_weak_read(w.heap, arr.p, &arr.as<Arr>()->slot[0]);
  EXPECT_EQ(loaded, weak_only);
  EXPECT_EQ(grheap_store(w.heap, n, &static_cast<Node *>(n)->a, loaded), GRHEAP_OK);
  EXPECT_EQ(grheap_root_add(w.heap, &n), GRHEAP_OK);
  finish_cycle(w);
  uint64_t v = w.stats().mark_violations;
  grheap_root_remove(w.heap, &n);
  return v;
}

}  // namespace

TEST(WeakRead, ALoadThatSkipsTheEntryIsCaughtUnderASnapshotBarrier) {
  EXPECT_GT(violations(true, 0), 0u) << "the planted plain load went unseen";
  EXPECT_EQ(violations(true, 1), 0u) << "the control: the same code through the entry";
}

TEST(WeakRead, UnderAnInsertionBarrierTheEntryNeedsNoHelpAndPlainIsAlsoRight) {
  EXPECT_EQ(violations(false, 0), 0u);
  EXPECT_EQ(violations(false, 1), 0u);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
