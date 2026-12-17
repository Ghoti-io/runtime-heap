/**
 * @file
 *
 * The ephemeron table (GRHEAP_EPHEMERON_TABLE): many key-value ephemerons in
 * one object, each pair judged exactly as a single ephemeron is, in the one
 * fixpoint every ephemeron shares, with a report of the cleared pairs that the
 * collector makes without allocating.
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

constexpr size_t kHead = 16;  // an id and a spare word, the engine's own

struct Tab {
  uint64_t id;
  uint64_t spare;
  void * slot[2];  // really 2 * pairs: key, value, key, value, ...
};

struct Report {
  std::vector<size_t> cleared;
  int calls = 0;
  void reset() { cleared.clear(); calls = 0; }
};

Report & report() {
  static Report r;
  return r;
}

void tab_cleared(GRHEAP_Heap * heap, void * payload) {
  Report & r = report();
  r.calls++;
  size_t cursor = 0;
  size_t index = 0;
  while (grheap_weak_cleared_next(heap, payload, &cursor, &index)) {
    r.cleared.push_back(index);
  }
}

const GRHEAP_WeakSpec kTabSpec = {GRHEAP_EPHEMERON_TABLE, kHead, 0, 0, false, tab_cleared};
const GRHEAP_Type kTab = GRHEAP_TYPE_INIT("eph-table", kHead, nullptr, nullptr, &kTabSpec,
    nullptr, nullptr);

// A table of codec-encoded words: a reference is `address | 1`; a word whose
// low bits are 2 is an immediate that never dies.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
const GRHEAP_WeakSpec kWordTabSpec = {GRHEAP_EPHEMERON_TABLE, kHead, 0, 0, true, tab_cleared};
const GRHEAP_Type kWordTab = GRHEAP_TYPE_INIT_CODEC("word-eph-table", kHead, nullptr, nullptr,
    &kWordTabSpec, nullptr, nullptr, &kTagged);

// A single ephemeron, to chain with the tables.
struct Eph {
  void * key;
  void * value;
};
const GRHEAP_WeakSpec kEphSpec = {GRHEAP_EPHEMERON, 0, offsetof(Eph, key),
    offsetof(Eph, value), false, nullptr};
const GRHEAP_Type kEph = GRHEAP_TYPE_INIT("ephemeron", sizeof(Eph), nullptr, nullptr, &kEphSpec,
    nullptr, nullptr);

WorldConfig quiet(int verify = 0, int poison = 0) {
  WorldConfig c = steady();
  c.auto_collect = false;
  c.verify = verify;
  c.weak_poison = poison;
  return c;
}

/* A table of `pairs` pairs, kept by a root slot. */
struct Rooted {
  HeapWorld & w;
  void * tab = nullptr;
  Rooted(HeapWorld & world, size_t pairs, const GRHEAP_Type * type = &kTab) : w(world) {
    EXPECT_EQ(grheap_root_add(w.heap, &tab), GRHEAP_OK);
    EXPECT_EQ(grheap_alloc_sized(w.heap, type, kHead + pairs * 16, &tab), GRHEAP_OK);
    report().reset();
  }
  ~Rooted() { grheap_root_remove(w.heap, &tab); }
  Tab * t() { return static_cast<Tab *>(tab); }
  void ** key(size_t k) { return &t()->slot[2 * k]; }
  void ** value(size_t k) { return &t()->slot[2 * k + 1]; }
  // An encoded pair is two eight-byte words on every target, so it is not
  // where the pointer-wide pair of the same number is.
  uint64_t * words() { return reinterpret_cast<uint64_t *>(t()->slot); }
  uint64_t * kword(size_t k) { return words() + 2 * k; }
  uint64_t * vword(size_t k) { return words() + 2 * k + 1; }
};

void put(HeapWorld & w, Rooted & r, size_t k, void * key, void * value) {
  // The key first: a value with a null key is cleared.
  ASSERT_EQ(grheap_store(w.heap, r.tab, r.key(k), key), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, r.tab, r.value(k), value), GRHEAP_OK);
}

GRHEAP_Handle * hold(HeapWorld & w, void * p) {
  GRHEAP_Handle * h = nullptr;
  EXPECT_EQ(grheap_handle_create(w.heap, p, &h), GRHEAP_OK);
  return h;
}

/* Reads a slot as the heap keeps it, poison or not. */
void * weak(HeapWorld & w, Rooted & r, void ** slot) {
  return grheap_weak_read(w.heap, r.tab, slot);
}

} // namespace

class EphTable : public ::testing::Test {
 protected:
  void SetUp() override {
    destroyed_log().clear();
    report().reset();
  }
};

TEST_F(EphTable, EachPairIsAnEphemeronItsLiveKeyKeepsItsValueAndADeadKeyClearsBoth) {
  HeapWorld w(quiet());
  Rooted r(w, 4);
  Node * key0 = new_node(w.heap, 10);
  GRHEAP_Handle * k0 = hold(w, key0);
  put(w, r, 0, key0, new_node(w.heap, 11));      // key held: value kept
  put(w, r, 1, new_node(w.heap, 20), new_node(w.heap, 21));  // key dead: both go
  // pair 2 empty
  put(w, r, 3, key0, nullptr);                   // key held, no value
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(destroyed(11)) << "a value held only by its pair, whose key lives";
  EXPECT_TRUE(destroyed(20));
  EXPECT_TRUE(destroyed(21)) << "the value of a pair whose key died";
  EXPECT_EQ(weak(w, r, r.key(0)), key0);
  ASSERT_NE(weak(w, r, r.value(0)), nullptr);
  EXPECT_EQ(static_cast<Node *>(weak(w, r, r.value(0)))->id, 11u);
  EXPECT_EQ(weak(w, r, r.key(1)), nullptr);
  EXPECT_EQ(weak(w, r, r.value(1)), nullptr);
  EXPECT_EQ(weak(w, r, r.key(3)), key0);
  EXPECT_EQ(w.stats().ephemerons_cleared, 1u) << "one pair, counted once";
  EXPECT_EQ(report().calls, 1);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{1}));
  EXPECT_EQ(w.stats().weak_objects, 1u) << "a table is one registry entry";
  // The key goes: its pairs are cleared, and the value with it.
  ASSERT_EQ(grheap_handle_destroy(k0), GRHEAP_OK);
  report().reset();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_TRUE(destroyed(10));
  EXPECT_TRUE(destroyed(11));
  EXPECT_EQ(report().cleared, (std::vector<size_t>{0, 3}));
  EXPECT_EQ(w.stats().ephemerons_cleared, 3u);
}

TEST_F(EphTable, AValueThatPointsBackAtItsOwnKeyKeepsNeither) {
  HeapWorld w(quiet());
  Rooted r(w, 1);
  Node * key = new_node(w.heap, 1);
  GRHEAP_Handle * hk = hold(w, key);
  Node * value = new_node(w.heap, 2);
  ASSERT_EQ(grheap_store(w.heap, value, &value->a, key), GRHEAP_OK);
  put(w, r, 0, key, value);
  ASSERT_EQ(grheap_handle_destroy(hk), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_TRUE(destroyed(1));
  EXPECT_TRUE(destroyed(2));
  EXPECT_EQ(report().cleared, (std::vector<size_t>{0}));
}

TEST_F(EphTable, ADeadTableIsDroppedWithItsPairsAndNoReport) {
  HeapWorld w(quiet());
  Node * key = new_node(w.heap, 1);
  GRHEAP_Handle * hk = hold(w, key);
  {
    Rooted r(w, 2);
    put(w, r, 0, key, new_node(w.heap, 2));
  }  // the table's root is gone
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_TRUE(destroyed(2)) << "a dead table keeps no value, whatever its key";
  EXPECT_FALSE(destroyed(1));
  EXPECT_EQ(report().calls, 0);
  EXPECT_EQ(w.stats().weak_objects, 0u);
  ASSERT_EQ(grheap_handle_destroy(hk), GRHEAP_OK);
}

TEST_F(EphTable, AnImmediateKeyKeepsItsValueAndAnEncodedKeyIsDecoded) {
  HeapWorld w(quiet());
  Rooted r(w, 3, &kWordTab);
  Node * held = new_node(w.heap, 1);
  GRHEAP_Handle * hh = hold(w, held);
  Node * v0 = new_node(w.heap, 10);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.kword(0), (UINT64_C(77) << 2) | 2u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.vword(0), addr(v0) | 1u), GRHEAP_OK);
  Node * v1 = new_node(w.heap, 11);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.kword(1), addr(held) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.vword(1), addr(v1) | 1u), GRHEAP_OK);
  Node * dead = new_node(w.heap, 20);
  Node * v2 = new_node(w.heap, 21);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.kword(2), addr(dead) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.tab, r.vword(2), addr(v2) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(destroyed(10)) << "an immediate key never dies";
  EXPECT_FALSE(destroyed(11)) << "a tagged key is decoded to the live object";
  EXPECT_TRUE(destroyed(21));
  EXPECT_EQ(grheap_weak_read_word(w.heap, r.tab, r.kword(0)), (UINT64_C(77) << 2) | 2u);
  EXPECT_EQ(grheap_weak_read_word(w.heap, r.tab, r.kword(2)), 0u);
  EXPECT_EQ(grheap_weak_read_word(w.heap, r.tab, r.vword(2)), 0u);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{2}));
  ASSERT_EQ(grheap_handle_destroy(hh), GRHEAP_OK);
}

TEST_F(EphTable, PairsTablesAndSingleEphemeronsShareOneFixpointInEitherOrder) {
  // K -> (table A, pair 0) -> V1 -> (table B, pair 0) -> V2 -> (table A,
  // pair 1) -> V3 -> (single ephemeron) -> V4 -> (table B, pair 1) -> V5.
  // Only K is held; B is made before A, so the registry runs against the
  // chain.
  for (bool fail_all : {false, true}) {
    destroyed_log().clear();
    HeapWorld w(quiet());
    Rooted b(w, 2);
    Rooted a(w, 2);
    void * eph = nullptr;
    ASSERT_EQ(grheap_root_add(w.heap, &eph), GRHEAP_OK);
    ASSERT_EQ(grheap_alloc(w.heap, &kEph, &eph), GRHEAP_OK);
    Node * k = new_node(w.heap, 0);
    GRHEAP_Handle * hk = hold(w, k);
    std::vector<GRHEAP_Handle *> keep;
    std::vector<Node *> v(6, nullptr);
    for (uint64_t i = 1; i <= 5; i++) {
      v[i] = new_node(w.heap, i);
      keep.push_back(hold(w, v[i]));
    }
    put(w, a, 0, k, v[1]);
    put(w, b, 0, v[1], v[2]);
    put(w, a, 1, v[2], v[3]);
    auto * e = static_cast<Eph *>(eph);
    ASSERT_EQ(grheap_store(w.heap, e, &e->key, v[3]), GRHEAP_OK);
    ASSERT_EQ(grheap_store(w.heap, e, &e->value, v[4]), GRHEAP_OK);
    put(w, b, 1, v[4], v[5]);
    for (GRHEAP_Handle * h : keep) {
      ASSERT_EQ(grheap_handle_destroy(h), GRHEAP_OK);
    }
    // With the allocator failing, the indexed fixpoint cannot get its tables
    // and the rescanning one does the work.
    w.allocator.fail_all = fail_all;
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    w.allocator.fail_all = false;
    for (uint64_t i = 0; i <= 5; i++) {
      EXPECT_FALSE(destroyed(i)) << i << " fail_all " << fail_all;
    }
    EXPECT_EQ(w.stats().ephemerons_cleared, 0u);
    ASSERT_EQ(grheap_handle_destroy(hk), GRHEAP_OK);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    for (uint64_t i = 0; i <= 5; i++) {
      EXPECT_TRUE(destroyed(i)) << i << " fail_all " << fail_all;
    }
    EXPECT_EQ(w.stats().ephemerons_cleared, 5u) << "four pairs and one ephemeron";
    ASSERT_EQ(grheap_root_remove(w.heap, &eph), GRHEAP_OK);
  }
}

TEST_F(EphTable, ALongChainWithinOneTableStoredAgainstItsLinksIsResolvedWhole) {
  // Pair p holds key V[i], value V[i+1] with i = n - 1 - p: the chain runs
  // backwards through the table.
  constexpr size_t kLinks = 600;
  for (bool fail_all : {false, true}) {
    destroyed_log().clear();
    HeapWorld w(quiet());
    Rooted r(w, kLinks);
    std::vector<Node *> v(kLinks + 1);
    std::vector<GRHEAP_Handle *> keep(kLinks + 1);
    for (size_t i = 0; i <= kLinks; i++) {
      v[i] = new_node(w.heap, 1000 + i);
      keep[i] = hold(w, v[i]);
    }
    for (size_t i = 0; i < kLinks; i++) {
      put(w, r, kLinks - 1 - i, v[i], v[i + 1]);
    }
    for (size_t i = 1; i <= kLinks; i++) {
      ASSERT_EQ(grheap_handle_destroy(keep[i]), GRHEAP_OK);
    }
    w.allocator.fail_all = fail_all;
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    w.allocator.fail_all = false;
    size_t alive = 0;
    for (size_t i = 0; i <= kLinks; i++) {
      alive += !destroyed(1000 + i);
    }
    EXPECT_EQ(alive, kLinks + 1) << "fail_all " << fail_all;
    EXPECT_EQ(w.stats().ephemerons_cleared, 0u);
    ASSERT_EQ(grheap_handle_destroy(keep[0]), GRHEAP_OK);
  }
}

TEST_F(EphTable, TheReportNamesEveryClearedPairOnceInOrderWithNoAllocation) {
  HeapWorld w(quiet());
  Rooted r(w, 130);  // two bit words and a part
  Node * held = new_node(w.heap, 1);
  GRHEAP_Handle * hh = hold(w, held);
  const std::vector<size_t> dies = {0, 3, 63, 64, 65, 127, 129};
  for (size_t k = 0; k < 130; k++) {
    bool dead = false;
    for (size_t d : dies) {
      dead = dead || d == k;
    }
    if (dead) {
      put(w, r, k, new_node(w.heap, 100 + k), nullptr);
    } else if (k % 2 == 0) {
      put(w, r, k, held, held);
    }
  }
  // The report is kept in bits made with the table: a collection that can
  // allocate nothing still makes it.
  w.allocator.fail_all = true;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  w.allocator.fail_all = false;
  EXPECT_EQ(report().calls, 1);
  EXPECT_EQ(report().cleared, dies);
  for (size_t k : report().cleared) {
    EXPECT_EQ(weak(w, r, r.key(k)), nullptr) << k;
  }
  EXPECT_EQ(weak(w, r, r.key(2)), held);
  EXPECT_EQ(w.stats().ephemerons_cleared, dies.size());
  // Nothing left to report: no call, and the bits were reset.
  report().reset();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 0);
  // One collection's report is not the next one's.
  put(w, r, 5, new_node(w.heap, 999), nullptr);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().cleared, (std::vector<size_t>{5}));
  ASSERT_EQ(grheap_handle_destroy(hh), GRHEAP_OK);
}

TEST_F(EphTable, ATailThatIsNotWholePairsIsRefusedAtAllocation) {
  HeapWorld w(quiet());
  void * p = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &p), GRHEAP_OK);
  // A raw slot is pointer-wide, so a pair's size is the target's.
  constexpr size_t kSlot = sizeof(void *);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kTab, kHead + kSlot, &p), GRHEAP_ERR_INVALID)
      << "half a pair";
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kTab, kHead + 3 * kSlot, &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kTab, kHead + 4 * kSlot, &p), GRHEAP_OK);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kTab, kHead, &p), GRHEAP_OK) << "no pairs";
  static const GRHEAP_WeakSpec odd = {GRHEAP_EPHEMERON_TABLE, kSlot / 2, 0, 0, false, nullptr};
  static const GRHEAP_Type kOdd = GRHEAP_TYPE_INIT("odd-table", kSlot / 2, nullptr, nullptr, &odd,
      nullptr, nullptr);
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kOdd, kSlot / 2 + 4 * kSlot, &p), GRHEAP_ERR_INVALID)
      << "a first pair that is not aligned";
  ASSERT_EQ(grheap_root_remove(w.heap, &p), GRHEAP_OK);
}

TEST_F(EphTable, EveryPairSlotIsAWeakSlotUnderThePoisonArm) {
  HeapWorld w(quiet(0, 1));
  Rooted r(w, 2);
  Node * key = new_node(w.heap, 1);
  GRHEAP_Handle * hk = hold(w, key);
  Node * value = new_node(w.heap, 2);
  put(w, r, 1, key, value);
  uint64_t raw = 0;
  std::memcpy(&raw, r.key(1), sizeof raw);
  EXPECT_NE(raw, addr(key)) << "the poison arm masks a table's key";
  std::memcpy(&raw, r.value(1), sizeof raw);
  EXPECT_NE(raw, addr(value)) << "and its value";
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(weak(w, r, r.key(1)), key);
  EXPECT_EQ(weak(w, r, r.value(1)), value);
  EXPECT_TRUE(grheap_weak_equals(w.heap, r.key(1), key));
  ASSERT_EQ(grheap_handle_destroy(hk), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(weak(w, r, r.key(1)), nullptr);
  EXPECT_EQ(weak(w, r, r.value(1)), nullptr);
  EXPECT_EQ(w.stats().invalid_pointers, 0u);
}

TEST_F(EphTable, BarrierVerifyWatchesThePairsAndKnowsTheCollectorsClears) {
  HeapWorld w(quiet(1));
  Rooted r(w, 3);
  Node * key = new_node(w.heap, 1);
  GRHEAP_Handle * hk = hold(w, key);
  put(w, r, 0, key, new_node(w.heap, 2));
  put(w, r, 2, new_node(w.heap, 3), new_node(w.heap, 4));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().verify_violations, 0u) << "the collector's clears are known";
  // A raw store into a pair, past the barrier, is seen.
  Node * other = new_node(w.heap, 5);
  GRHEAP_Handle * ho = hold(w, other);
  *r.value(0) = other;
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_GT(w.stats().verify_violations, 0u) << "a pair's value slot is watched";
  ASSERT_EQ(grheap_handle_destroy(ho), GRHEAP_OK);
  ASSERT_EQ(grheap_handle_destroy(hk), GRHEAP_OK);
}

TEST_F(EphTable, AnArenaAllocatesATableAndNeverClearsIt) {
  WorldConfig c = quiet();
  c.mode = GRHEAP_MODE_ARENA;
  HeapWorld w(c);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc_sized(w.heap, &kTab, kHead + 32, &p), GRHEAP_OK);
  auto * t = static_cast<Tab *>(p);
  Node * key = new_node(w.heap, 1);
  ASSERT_EQ(grheap_store(w.heap, t, &t->slot[0], key), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, t, &t->slot[0]), key) << "an arena never collects";
  EXPECT_EQ(w.stats().ephemerons_cleared, 0u);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
