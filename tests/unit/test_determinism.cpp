/**
 * @file
 *
 * A deterministic heap (RH-9): the trigger is allocated bytes only, only a
 * deciding collection decides weak references, a conservative hit is never
 * liveness a weak reference observes, and the safeguard reports a native that
 * brings such an object back.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

/* A weak cell: two strong slots, an id, and the weak slot `target`. */
struct Cell {
  void * a;
  void * b;
  uint64_t id;
  void * target;
};

void cell_trace(GRHEAP_Tracer * t, void * payload) {
  auto * c = static_cast<Cell *>(payload);
  grheap_trace_slot(t, &c->a);
  grheap_trace_slot(t, &c->b);
}

const GRHEAP_WeakSpec kSpec = {GRHEAP_WEAK_CELL, offsetof(Cell, target), 0, 0, false, nullptr};
const GRHEAP_Type kCell = GRHEAP_TYPE_INIT("cell", sizeof(Cell), cell_trace, nullptr, &kSpec,
    nullptr, nullptr);

constexpr uint64_t kThreshold = 4096;
constexpr long kSteps = 2000; // several thresholds' worth of 16-byte leaves

WorldConfig deterministic(WorldConfig config = steady()) {
  config.threshold = kThreshold;
  config.trigger = GRHEAP_TRIGGER_ALLOCATED;
  return config;
}

/* What one run of the workload observed. */
struct Trace {
  long cleared_at = -1;          // allocation index at which the weak slot read NULL
  uint64_t deciding = 0;         // deciding collections in all
  std::vector<uint64_t> deciding_at; // the allocation index of each
  bool operator==(const Trace & o) const {
    return cleared_at == o.cleared_at && deciding == o.deciding && deciding_at == o.deciding_at;
  }
};

/* The workload: a cell and its target, both precisely rooted; the target's
 * root is dropped at allocation 40, and garbage is allocated until kSteps. With
 * `noise`, a conservative range keeps naming the target after its root goes,
 * as a stale word on a native stack would. With `reclaim_every`, the heap is
 * asked to reclaim before each allocation of that multiple. */
Trace workload(WorldConfig config, bool noise, long reclaim_every = 0) {
  HeapWorld w(config);
  Cell * cell = nullptr;
  uint64_t cell_word = 0;
  uint64_t target_word = 0;
  HeldRoots held;
  held.slots = {&cell_word, &target_word};
  EXPECT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  // Each object is rooted before the next allocation, which torture collects at.
  EXPECT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&cell)), GRHEAP_OK);
  cell_word = addr(cell);
  Node * target = new_node(w.heap, 1);
  target_word = addr(target);
  EXPECT_EQ(grheap_store(w.heap, cell, &cell->target, target), GRHEAP_OK);
  uint64_t stale[1] = {addr(target)};
  Trace t;
  uint64_t seen = w.stats().deciding_collections;
  for (long i = 0; i < kSteps; i++) {
    if (i == 40) {
      target_word = 0;
      if (noise) {
        held.ranges = {range_of(stale, 1)};
      }
    }
    if (reclaim_every != 0 && i % reclaim_every == 0) {
      uint64_t collections = w.stats().collections;
      EXPECT_EQ(grheap_reclaim(w.heap), GRHEAP_OK);
      EXPECT_EQ(w.stats().collections, collections + 1);
    }
    void * garbage;
    EXPECT_EQ(grheap_alloc(w.heap, &kLeaf, &garbage), GRHEAP_OK);
    uint64_t now = w.stats().deciding_collections;
    if (now != seen) {
      t.deciding_at.push_back(static_cast<uint64_t>(i));
      seen = now;
    }
    if (t.cleared_at < 0 && cell->target == nullptr) {
      t.cleared_at = i;
    }
  }
  t.deciding = w.stats().deciding_collections;
  return t;
}

} // namespace

TEST(Determinism, TheTriggerOptionRoundTripsAndRefusesAnUnknownValue) {
  GRHEAP_Options * o;
  ASSERT_EQ(grheap_options_create(nullptr, &o), GRHEAP_OK);
  EXPECT_EQ(grheap_options_get_trigger(o), GRHEAP_TRIGGER_LIVE);
  EXPECT_EQ(grheap_options_get_trigger(nullptr), GRHEAP_TRIGGER_LIVE);
  ASSERT_EQ(grheap_options_set_trigger(o, GRHEAP_TRIGGER_ALLOCATED), GRHEAP_OK);
  EXPECT_EQ(grheap_options_get_trigger(o), GRHEAP_TRIGGER_ALLOCATED);
  EXPECT_EQ(grheap_options_set_trigger(o, static_cast<GRHEAP_Trigger>(2)), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_options_get_trigger(o), GRHEAP_TRIGGER_ALLOCATED) << "unchanged";
  EXPECT_EQ(grheap_options_set_trigger(nullptr, GRHEAP_TRIGGER_LIVE), GRHEAP_ERR_INVALID);
  grheap_options_destroy(o);
}

TEST(Determinism, WeakObservationsAreTheSameUnderEveryInstrumentAndConservativeNoise) {
  Trace base = workload(deterministic(), false);
  ASSERT_GT(base.deciding, 2u) << "the workload crosses the threshold several times";
  ASSERT_GE(base.cleared_at, 40);
  // The trigger is bytes since the last deciding collection: with leaves of
  // one size, deciding collections come at one fixed spacing of many
  // allocations, never at every allocation once the first threshold passes.
  ASSERT_GE(base.deciding_at.size(), 3u);
  uint64_t gap = base.deciding_at[2] - base.deciding_at[1];
  EXPECT_GT(gap, 1u);
  for (size_t i = 2; i < base.deciding_at.size(); i++) {
    EXPECT_EQ(base.deciding_at[i] - base.deciding_at[i - 1], gap) << "at " << i;
  }
  WorldConfig tortured = deterministic();
  tortured.torture = 1;
  WorldConfig marking = deterministic();
  marking.mark_torture = GRHEAP_MARK_TORTURE_COUNT;
  WorldConfig verified = deterministic();
  verified.verify = 1;
  WorldConfig context = steady();
  context.threshold = kThreshold;
  context.deterministic_context = true; // the option left at LIVE
  for (bool noise : {false, true}) {
    EXPECT_EQ(workload(deterministic(), noise), base) << "noise " << noise;
    EXPECT_EQ(workload(tortured, noise), base) << "torture, noise " << noise;
    EXPECT_EQ(workload(marking, noise), base) << "mark torture, noise " << noise;
    EXPECT_EQ(workload(verified, noise), base) << "verify, noise " << noise;
    EXPECT_EQ(workload(context, noise), base) << "deterministic context, noise " << noise;
  }
}

TEST(Determinism, AnOrdinaryHeapLetsAConservativeHitKeepAWeakTarget) {
  // The contrast: without the trigger a conservative hit is liveness, so the
  // stale word delays the clearing. This is why a deterministic heap must not
  // count it.
  WorldConfig plain = steady();
  plain.threshold = kThreshold;
  Trace quiet = workload(plain, false);
  Trace noisy = workload(plain, true);
  ASSERT_GE(quiet.cleared_at, 40);
  EXPECT_EQ(noisy.cleared_at, -1) << "the stale word held it to the end";
}

TEST(Determinism, OnlyADecidingCollectionClearsAndTortureHoldsWeakTargets) {
  WorldConfig config = deterministic();
  config.torture = 1;
  HeapWorld w(config);
  Cell * cell = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&cell)), GRHEAP_OK);
  uint64_t cell_word = addr(cell);
  HeldRoots held;
  held.slots = {&cell_word};
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  Node * target = new_node(w.heap, 7);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, target), GRHEAP_OK);
  // Nothing but the weak slot names the target; torture collects at every
  // allocation below the threshold, and none of those decide.
  uint64_t torture_before = w.stats().torture_collections;
  for (int i = 0; i < 4; i++) {
    void * garbage;
    ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &garbage), GRHEAP_OK);
  }
  EXPECT_GT(w.stats().torture_collections, torture_before);
  EXPECT_EQ(w.stats().deciding_collections, 0u);
  EXPECT_EQ(cell->target, target) << "held as if strong";
  // The object itself, not just its address: a freed cell can be handed to
  // one of the garbage leaves, and then `contains` would still say yes.
  ASSERT_TRUE(grheap_contains(w.heap, target));
  EXPECT_EQ(grheap_type_of(w.heap, target), &kNode) << "still the node, not a reused cell";
  EXPECT_EQ(target->id, 7u);
  // An explicit collection decides.
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().deciding_collections, 1u);
  EXPECT_EQ(cell->target, nullptr);
  EXPECT_FALSE(grheap_contains(w.heap, target));
}

TEST(Determinism, AReclaimMovesNoWeakObservationAndNoDecidingPoint) {
  Trace base = workload(deterministic(), false);
  ASSERT_GT(base.deciding, 2u);
  ASSERT_GE(base.cleared_at, 40);
  WorldConfig context = steady();
  context.threshold = kThreshold;
  context.deterministic_context = true; // the option left at LIVE
  for (long every : {1L, 7L, 100L}) {
    for (bool noise : {false, true}) {
      EXPECT_EQ(workload(deterministic(), noise, every), base)
          << "every " << every << ", noise " << noise;
      EXPECT_EQ(workload(context, noise, every), base)
          << "deterministic context, every " << every << ", noise " << noise;
    }
  }
}

TEST(Determinism, AReclaimFreesGarbageAndHoldsWeakTargetsUntilACollectionDecides) {
  WorldConfig config = deterministic();
  config.auto_collect = false;
  HeapWorld w(config);
  Cell * cell = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&cell)), GRHEAP_OK);
  uint64_t cell_word = addr(cell);
  HeldRoots held;
  held.slots = {&cell_word};
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  Node * target = new_node(w.heap, 7);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, target), GRHEAP_OK);
  Node * garbage = new_node(w.heap, 8);
  ASSERT_EQ(grheap_reclaim(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().collections, 1u);
  EXPECT_EQ(w.stats().deciding_collections, 0u);
  EXPECT_FALSE(grheap_contains(w.heap, garbage));
  EXPECT_EQ(cell->target, target) << "held as if strong";
  ASSERT_TRUE(grheap_contains(w.heap, target));
  EXPECT_EQ(target->id, 7u);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().deciding_collections, 1u);
  EXPECT_EQ(cell->target, nullptr);
  EXPECT_FALSE(grheap_contains(w.heap, target));
}

TEST(Determinism, InAnOrdinaryHeapAReclaimClearsAtOnce) {
  HeapWorld w(steady());
  Cell * cell = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&cell)), GRHEAP_OK);
  uint64_t cell_word = addr(cell);
  HeldRoots held;
  held.slots = {&cell_word};
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  Node * target = new_node(w.heap, 7);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, target), GRHEAP_OK);
  ASSERT_EQ(grheap_reclaim(w.heap), GRHEAP_OK);
  EXPECT_EQ(cell->target, nullptr);
  EXPECT_FALSE(grheap_contains(w.heap, target));
}

TEST(Determinism, AConservativeHitKeepsTheObjectButNotItsWeakReference) {
  WorldConfig config = deterministic();
  config.verify = 1;
  // Collections here are explicit only: an automatic one would rebuild the
  // free lists below and hand the same few cells round forever.
  config.auto_collect = false;
  HeapWorld w(config);
  Cell * cell = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&cell)), GRHEAP_OK);
  // A rooted neighbour keeps the target's block from being handed back when
  // the target dies, so its cell can be given out again below.
  Node * keeper = new_node(w.heap, 6);
  uint64_t keeper_word = addr(keeper);
  Node * target = new_node(w.heap, 7);
  Node * child = new_node(w.heap, 8);
  ASSERT_EQ(grheap_store(w.heap, target, &target->a, child), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, target), GRHEAP_OK);
  uint64_t cell_word = addr(cell);
  uint64_t stale[1] = {addr(target)};
  HeldRoots held;
  held.slots = {&cell_word, &keeper_word};
  held.ranges = {range_of(stale, 1)};
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(cell->target, nullptr) << "counted dead";
  EXPECT_TRUE(grheap_contains(w.heap, target)) << "but kept in memory";
  EXPECT_TRUE(grheap_contains(w.heap, child)) << "with what it reaches";
  EXPECT_EQ(w.stats().rooting_defects, 0u) << "being kept is not the defect";
  // Once the stale word goes, the next collection frees it and the record:
  // a new object made in the same cell and stored is no defect.
  uint64_t old = addr(target);
  held.ranges.clear();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(grheap_contains(w.heap, target));
  uint64_t holder_word = 0;
  held.slots.push_back(&holder_word);
  Node * holder = new_node(w.heap, 9);
  holder_word = addr(holder);
  Node * reused = nullptr;
  for (int i = 0; i < 4096 && reused == nullptr; i++) {
    Node * n = new_node(w.heap, 10);
    if (addr(n) == old) {
      reused = n;
    }
  }
  ASSERT_NE(reused, nullptr) << "the freed cell is handed out again";
  ASSERT_EQ(grheap_store(w.heap, holder, &holder->a, reused), GRHEAP_OK);
  EXPECT_EQ(w.stats().rooting_defects, 0u);
}

namespace {

/* The planted native: it allocates a target, publishes it only through a
 * weak cell and a raw C variable (which the conservative range stands for),
 * allocates across a deciding collection, and then stores its raw pointer
 * into a live object. Correct code would have held it in a handle. */
struct Native {
  Cell * cell = nullptr;
  Node * holder = nullptr;
  uint64_t raw[1] = {0};
  HeldRoots held;
  uint64_t cell_word = 0;
  uint64_t holder_word = 0;
};

void plant(HeapWorld & w, Native & n) {
  n.held.slots = {&n.cell_word, &n.holder_word};
  n.held.ranges = {range_of(n.raw, 1)};
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &n.held), GRCORE_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, reinterpret_cast<void **>(&n.cell)), GRHEAP_OK);
  n.cell_word = addr(n.cell);
  n.holder = new_node(w.heap, 1);
  n.holder_word = addr(n.holder);
  Node * target = new_node(w.heap, 2);
  n.raw[0] = addr(target); // the raw pointer, kept across an allocation
  ASSERT_EQ(grheap_store(w.heap, n.cell, &n.cell->target, target), GRHEAP_OK);
  uint64_t before = w.stats().deciding_collections;
  while (w.stats().deciding_collections == before) {
    void * garbage;
    ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &garbage), GRHEAP_OK);
  }
  ASSERT_EQ(n.cell->target, nullptr) << "the deciding collection counted it dead";
}

} // namespace

TEST(Determinism, TheSafeguardReportsANativeThatStoresWhatItKeptRaw) {
  WorldConfig config = deterministic();
  config.verify = 1; // count
  HeapWorld w(config);
  Native n;
  plant(w, n);
  EXPECT_EQ(w.stats().rooting_defects, 0u);
  auto * revived = reinterpret_cast<void *>(static_cast<uintptr_t>(n.raw[0]));
  ASSERT_EQ(grheap_store(w.heap, n.holder, &n.holder->a, revived), GRHEAP_OK);
  EXPECT_EQ(w.stats().rooting_defects, 1u);
  ASSERT_EQ(grheap_store(w.heap, n.holder, &n.holder->b, revived), GRHEAP_OK);
  EXPECT_EQ(w.stats().rooting_defects, 1u) << "reported once";
}

TEST(Determinism, TheSafeguardReportsAPreciseRootReachingItAgain) {
  WorldConfig config = deterministic();
  config.torture = 1; // torture records too, with verify off
  config.verify = 0;
  HeapWorld w(config);
  Native n;
  plant(w, n);
  uint64_t revived = n.raw[0];
  n.held.slots.push_back(&revived); // a root slot written behind the heap's back
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().rooting_defects, 1u);
}

TEST(Determinism, TheSafeguardAbortsNamingTheDefectUnderVerifyAbort) {
  // The threadsafe style re-executes the binary, which an emulator that runs a foreign
  // binary cannot do; a run there sets GRHEAP_TEST_DEATH_FAST and takes the fast style.
  ::testing::FLAGS_gtest_death_test_style =
      std::getenv("GRHEAP_TEST_DEATH_FAST") != nullptr ? "fast" : "threadsafe";
  EXPECT_DEATH(
      {
        WorldConfig config = deterministic();
        config.verify = 2;
        HeapWorld w(config);
        Native n;
        plant(w, n);
        auto * revived = reinterpret_cast<void *>(static_cast<uintptr_t>(n.raw[0]));
        (void)grheap_store(w.heap, n.holder, &n.holder->a, revived);
      },
      "native rooting defect");
}

TEST(Determinism, InARunWithNoInstrumentTheRuleHoldsUnchecked) {
  WorldConfig config = deterministic();
  config.verify = 0;
  HeapWorld w(config);
  Native n;
  plant(w, n);
  auto * revived = reinterpret_cast<void *>(static_cast<uintptr_t>(n.raw[0]));
  ASSERT_EQ(grheap_store(w.heap, n.holder, &n.holder->a, revived), GRHEAP_OK);
  EXPECT_EQ(w.stats().rooting_defects, 0u) << "release: the same rule, not checked";
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
