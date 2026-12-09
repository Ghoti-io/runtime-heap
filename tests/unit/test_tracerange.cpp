/**
 * @file
 *
 * The ranged trace of a type (E-8): `trace_range` reports exactly the slots
 * `trace` reports in a byte range. A correct one agrees with `trace` over
 * every partition ::grheap_trace_range_check makes and at every verify walk;
 * each planted defect (the range ignored, an end excluded, a slot tested by
 * its last byte, a codec dropped, a slot missed) is found by the check, and
 * the ones that change the whole payload's slots by barrier-verify too.
 */

#include "../test_helpers.h"

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>

namespace {

// A reference is `address | 1`.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
// A slot of another engine's words: the reference is `address | 2`.
const GRHEAP_ValueCodec kOther = {3, 2, ~UINT64_C(3), 0, 0};

/* Elements in encoded words, a pointer, a slot of another engine's words, and
 * a buffer the object owns (which lies in no range). */
struct Arr {
  uint64_t length;
  uint64_t word[6];
  void * ptr;
  uint64_t other;
  uint64_t * owned;
};

void arr_trace(GRHEAP_Tracer * t, void * p) {
  Arr * a = static_cast<Arr *>(p);
  for (uint64_t i = 0; i < a->length && i < 6; i++) {
    grheap_trace_word(t, &a->word[i]);
  }
  grheap_trace_slot(t, &a->ptr);
  grheap_trace_word_with(t, &a->other, &kOther);
  if (a->owned != nullptr) {
    grheap_trace_word(t, a->owned);
  }
}

enum class Plant { None, IgnoresRange, ExcludesLast, TestsLastByte, TestsSecondByte, OnlyFirst,
  RepeatsPtr, DropsCodec, MissesPtr };
int g_ranged_calls = 0;  // ranged traces of a part of the payload
Plant g_plant = Plant::None;

bool in(size_t off, size_t size, size_t first, size_t last) {
  switch (g_plant) {
  case Plant::IgnoresRange:
    return true;
  case Plant::ExcludesLast:
    return off >= first && off < last;
  case Plant::TestsLastByte:
    return off + size - 1 >= first && off + size - 1 <= last;
  case Plant::TestsSecondByte:
    return off + 1 >= first && off + 1 <= last;
  default:
    return off >= first && off <= last;
  }
}

void arr_trace_range(GRHEAP_Tracer * t, void * p, size_t first, size_t last) {
  Arr * a = static_cast<Arr *>(p);
  if (first != 0 || last + 1 != sizeof(Arr)) {
    g_ranged_calls++;
  }
  for (uint64_t i = 0; i < a->length && i < 6; i++) {
    if (in(offsetof(Arr, word) + i * 8, 8, first, last)) {
      grheap_trace_word(t, &a->word[i]);
      if (g_plant == Plant::OnlyFirst) {
        return;
      }
    }
  }
  if (g_plant != Plant::MissesPtr && in(offsetof(Arr, ptr), 8, first, last)) {
    grheap_trace_slot(t, &a->ptr);
    if (g_plant == Plant::RepeatsPtr) {  // three times in all: an odd count
      grheap_trace_slot(t, &a->ptr);
      grheap_trace_slot(t, &a->ptr);
    }
  }
  if (in(offsetof(Arr, other), 8, first, last)) {
    if (g_plant == Plant::DropsCodec) {
      grheap_trace_word(t, &a->other);
    } else {
      grheap_trace_word_with(t, &a->other, &kOther);
    }
  }
}

const GRHEAP_Type kArr = GRHEAP_TYPE_INIT_RANGED("arr", sizeof(Arr), arr_trace, nullptr,
    nullptr, nullptr, nullptr, &kTagged, arr_trace_range);

WorldConfig counting() {
  WorldConfig c = steady();
  c.verify = 1;  // count
  return c;
}

struct Filled {
  HeapWorld w;
  void * root = nullptr;
  uint64_t buffer = 0;
  explicit Filled(WorldConfig c = counting()) : w(c) {
    EXPECT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
    EXPECT_EQ(grheap_alloc(w.heap, &kArr, &root), GRHEAP_OK);
    Arr * a = arr();
    for (int i = 0; i < 5; i++) {
      Node * n = new_node(w.heap, i, &kPlainNode);
      EXPECT_EQ(grheap_store_word(w.heap, a, &a->word[i], addr(n) | 1u), GRHEAP_OK);
      a->length = static_cast<uint64_t>(i) + 1;
    }
    EXPECT_EQ(grheap_store(w.heap, a, &a->ptr, new_node(w.heap, 7, &kPlainNode)), GRHEAP_OK);
    EXPECT_EQ(grheap_store_word(w.heap, a, &a->other, addr(new_node(w.heap, 8, &kPlainNode)) | 2u),
        GRHEAP_OK);
    a->owned = &buffer;
  }
  Arr * arr() { return static_cast<Arr *>(root); }
  static uint64_t addr(const void * p) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)); }
  uint64_t mismatches() {
    uint64_t m = 12345;
    EXPECT_EQ(grheap_trace_range_check(w.heap, root, &m), GRHEAP_OK);
    return m;
  }
  uint64_t violations() {
    uint64_t v = 12345;
    EXPECT_EQ(grheap_verify(w.heap, &v), GRHEAP_OK);
    return v;
  }
};

struct PlantGuard {
  explicit PlantGuard(Plant p) { g_plant = p; }
  ~PlantGuard() { g_plant = Plant::None; }
};

}  // namespace

TEST(TraceRange, ACorrectRangedTraceAgreesOverEveryPartitionAndAtEveryWalk) {
  Filled f;
  EXPECT_EQ(f.mismatches(), 0u);
  EXPECT_EQ(f.violations(), 0u);
  ASSERT_EQ(grheap_collect(f.w.heap), GRHEAP_OK);
  EXPECT_EQ(f.w.stats().verify_violations, 0u);
  EXPECT_EQ(f.w.stats().live_objects, 8u) << "the array, its five elements, ptr, other";
}

TEST(TraceRange, ARangedTraceThatIgnoresTheRangeIsFoundByTheCheckButNotTheWalk) {
  Filled f;
  PlantGuard g(Plant::IgnoresRange);
  EXPECT_GT(f.mismatches(), 0u);
  EXPECT_EQ(f.violations(), 0u) << "over the whole payload it is right";
}

TEST(TraceRange, AnExcludedLastByteIsFoundByTheCheck) {
  Filled f;
  PlantGuard g(Plant::ExcludesLast);
  EXPECT_GT(f.mismatches(), 0u);
}

TEST(TraceRange, ASlotTestedByItsLastByteIsFoundByTheCheck) {
  Filled f;
  PlantGuard g(Plant::TestsLastByte);
  EXPECT_GT(f.mismatches(), 0u);
}

TEST(TraceRange, ASlotTestedByItsSecondByteIsFoundOnlyByTheSingleByteRanges) {
  Filled f;
  PlantGuard g(Plant::TestsSecondByte);
  EXPECT_GT(f.mismatches(), 0u);
  EXPECT_EQ(f.violations(), 0u) << "over the whole payload it is right";
}

TEST(TraceRange, ATraceThatStopsAtTheFirstSlotIsFoundOverTheWholePayload) {
  Filled f;
  PlantGuard g(Plant::OnlyFirst);
  EXPECT_EQ(f.mismatches(), 1u) << "no single byte holds two slots";
  EXPECT_EQ(f.violations(), 1u);
}

TEST(TraceRange, ASlotReportedThreeTimesIsFoundByTheCheckAndTheWalk) {
  Filled f;
  PlantGuard g(Plant::RepeatsPtr);
  EXPECT_EQ(f.mismatches(), 2u) << "the whole payload and the slot's first byte";
  EXPECT_EQ(f.violations(), 1u);
}

TEST(TraceRange, ADroppedCodecIsFoundByTheCheckAndTheWalk) {
  Filled f;
  PlantGuard g(Plant::DropsCodec);
  EXPECT_GT(f.mismatches(), 0u);
  EXPECT_EQ(f.violations(), 1u);
}

TEST(TraceRange, AMissedSlotIsFoundByTheCheckAndAtEveryCollection) {
  Filled f;
  PlantGuard g(Plant::MissesPtr);
  EXPECT_GT(f.mismatches(), 0u);
  EXPECT_EQ(f.violations(), 1u);
  ASSERT_EQ(grheap_collect(f.w.heap), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(f.w.heap), GRHEAP_OK);
  EXPECT_EQ(f.w.stats().verify_violations, 3u);
}

TEST(TraceRange, TheInitialisersLeaveItAbsent) {
  static const GRHEAP_Type plain = GRHEAP_TYPE_INIT("plain", 8, arr_trace, nullptr,
      nullptr, nullptr, nullptr);
  static const GRHEAP_Type coded = GRHEAP_TYPE_INIT_CODEC("coded", 8, arr_trace, nullptr,
      nullptr, nullptr, nullptr, &kTagged);
  EXPECT_EQ(plain.trace_range, nullptr);
  EXPECT_EQ(plain.codec, nullptr);
  EXPECT_EQ(coded.trace_range, nullptr);
  EXPECT_EQ(coded.codec, &kTagged);
  EXPECT_EQ(kArr.trace_range, &arr_trace_range);
  EXPECT_EQ(kArr.struct_size, sizeof(GRHEAP_Type));
}

TEST(TraceRange, ARangeWithoutATraceIsAnInvalidType) {
  HeapWorld w(counting());
  GRHEAP_Type leaf = kArr;
  leaf.trace = nullptr;
  void * p = nullptr;
  EXPECT_EQ(grheap_alloc(w.heap, &leaf, &p), GRHEAP_ERR_INVALID);
  EXPECT_EQ(p, nullptr);
}

TEST(TraceRange, AMemberBeyondTheStatedSizeIsNotRead) {
  // A wrong ranged trace, hidden by a struct_size that ends before it: the
  // walk and the check both treat the type as having none.
  HeapWorld w(counting());
  GRHEAP_Type cut = kArr;
  cut.struct_size = offsetof(GRHEAP_Type, trace_range);
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &cut, &root), GRHEAP_OK);
  Arr * a = static_cast<Arr *>(root);
  ASSERT_EQ(grheap_store(w.heap, a, &a->ptr, new_node(w.heap, 1, &kPlainNode)), GRHEAP_OK);
  PlantGuard g(Plant::MissesPtr);
  uint64_t m = 12345;
  ASSERT_EQ(grheap_trace_range_check(w.heap, root, &m), GRHEAP_OK);
  EXPECT_EQ(m, 0u);
  uint64_t v = 12345;
  ASSERT_EQ(grheap_verify(w.heap, &v), GRHEAP_OK);
  EXPECT_EQ(v, 0u);
}

TEST(TraceRange, TheCheckRefusesWhatIsNotALiveObjectAndPassesATypeWithoutOne) {
  Filled f;
  uint64_t m = 12345;
  EXPECT_EQ(grheap_trace_range_check(nullptr, f.root, &m), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_trace_range_check(f.w.heap, nullptr, &m), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_trace_range_check(f.w.heap, f.root, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_trace_range_check(f.w.heap, &m, &m), GRHEAP_ERR_INVALID);
  void * node = f.arr()->ptr;
  EXPECT_EQ(grheap_trace_range_check(f.w.heap, node, &m), GRHEAP_OK);
  EXPECT_EQ(m, 0u) << "a type without a ranged trace has nothing to disagree";
}

/* Under the mark-step instrument a store's barrier traces the stored range
 * with the ranged trace; a correct one loses nothing. */
TEST(TraceRange, TheMarkStepBarrierTracesTheStoredRange) {
  WorldConfig c = steady();
  c.mark_torture = GRHEAP_MARK_TORTURE_COUNT;
  c.verify = 0;
  Filled f(c);
  g_ranged_calls = 0;
  for (int round = 0; round < 200; round++) {
    Arr * a = f.arr();
    int i = round % 5;
    Node * n = new_node(f.w.heap, 100 + round, &kPlainNode);
    ASSERT_EQ(grheap_store_word(f.w.heap, a, &a->word[i], Filled::addr(n) | 1u), GRHEAP_OK);
    ASSERT_EQ(grheap_clear_range(f.w.heap, a, &a->word[(i + 1) % 5], sizeof(uint64_t)), GRHEAP_OK);
    ASSERT_EQ(grheap_store_word(f.w.heap, a, &a->word[(i + 1) % 5],
        Filled::addr(new_node(f.w.heap, 1000 + round, &kPlainNode)) | 1u), GRHEAP_OK);
    ASSERT_EQ(grheap_gc_point(f.w.heap, GRHEAP_GC_POINT_CALL_OUT), GRHEAP_OK);
  }
  EXPECT_GT(f.w.stats().mark_cycles, 0u);
  EXPECT_EQ(f.w.stats().mark_violations, 0u);
  EXPECT_GT(g_ranged_calls, 0) << "the barrier asked for the stored slot alone";
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
