/**
 * @file
 *
 * The inline forms of inline.h: the type read agrees with the checked one, the
 * root store counts as the checked store does, and every instrument that wants
 * to see a store sends it there.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-heap/inline.h>

class InlineTest : public ::testing::Test {
 protected:
  void SetUp() override { destroyed_log().clear(); }
};

// An instrument set by the configuration, the others off whatever the
// environment says.
static WorldConfig only(int torture, int verify, int mark_torture, int weak_poison) {
  WorldConfig c;
  c.torture = torture;
  c.verify = verify;
  c.mark_torture = mark_torture;
  c.weak_poison = weak_poison;
  c.relocate = 0;
  return c;
}

TEST_F(InlineTest, TheLiveTypeIsTheCheckedType) {
  HeapWorld w;
  Node * node = new_node(w.heap, 1);
  EXPECT_EQ(grheap_live_type(node), grheap_type_of(w.heap, node));
  EXPECT_NE(grheap_live_type(node), nullptr);
}

TEST_F(InlineTest, TheRootStoreWritesAndCounts) {
  HeapWorld w(only(0, 0, 0, 0));
  EXPECT_FALSE(grheap_barrier_needed(w.heap));
  EXPECT_FALSE(grheap_instrumented(w.heap));
  uint64_t slot = 0;
  grheap_store_root_word(w.heap, &slot, 0x55AA);
  EXPECT_EQ(slot, 0x55AAu);
  EXPECT_EQ(w.stats().stores, 1u);
}

// A slot inside a heap object is no root slot, and verify counts a store into
// one with no holder: the count shows that the store took the checked entry.
TEST_F(InlineTest, VerifySeesTheRootStore) {
  HeapWorld w(only(0, 1, 0, 0));
  EXPECT_TRUE(grheap_barrier_needed(w.heap));
  Node * node = new_node(w.heap, 1);
  uint64_t before = w.stats().verify_violations;
  grheap_store_root_word(w.heap, reinterpret_cast<uint64_t *>(&node->a), 0);
  EXPECT_EQ(w.stats().verify_violations, before + 1u);
  EXPECT_EQ(w.stats().stores, 1u);
}

TEST_F(InlineTest, AMarkingCycleAndThePoisonArmNeedTheBarrier) {
  for (int mode : {static_cast<int>(GRHEAP_MARK_TORTURE_COUNT), static_cast<int>(GRHEAP_MARK_TORTURE_ABORT)}) {
    HeapWorld w(only(0, 0, mode, 0));
    EXPECT_TRUE(grheap_barrier_needed(w.heap)) << mode;
    EXPECT_TRUE(grheap_instrumented(w.heap)) << mode;
  }
  HeapWorld poisoned(only(0, 0, 0, 1));
  EXPECT_TRUE(grheap_barrier_needed(poisoned.heap));
}

// Torture moves and frees, which a type read must catch and a store need not.
TEST_F(InlineTest, TortureInstrumentsTheReadAndNotTheStore) {
  HeapWorld w(only(1, 0, 0, 0));
  EXPECT_FALSE(grheap_barrier_needed(w.heap));
  EXPECT_TRUE(grheap_instrumented(w.heap));
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
