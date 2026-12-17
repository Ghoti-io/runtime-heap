/**
 * @file
 *
 * The weak range: weak slots inside an object at a place the object itself
 * names, so that one heap type serves objects of different layouts (the
 * instances of every host-defined type: a header, strong slots, weak slots,
 * raw bytes). Each slot is judged, cleared, reported, imaged and read as a
 * weak array's.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "../test_helpers.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

namespace {

/* A host-type instance: counts, then `nstrong` strong slots, then `nweak` weak
 * slots, then raw bytes. The counts are written by the engine after the
 * allocation; a new object reads as no slots at all. */
struct Inst {
  uint32_t nstrong;
  uint32_t nweak;
  uint64_t id;
  void * slot[1];  // really nstrong + nweak, then raw bytes
};
constexpr size_t kHead = offsetof(Inst, slot);

void inst_range(const void * payload, size_t, size_t * first, size_t * count) {
  auto * i = static_cast<const Inst *>(payload);
  *first = kHead + i->nstrong * sizeof(void *);
  *count = i->nweak;
}
void inst_trace(GRHEAP_Tracer * t, void * payload) {
  auto * i = static_cast<Inst *>(payload);
  for (uint32_t k = 0; k < i->nstrong; k++) {
    grheap_trace_slot(t, &i->slot[k]);
  }
}

struct Report {
  GRHEAP_Heap * expected = nullptr;
  int calls = 0;
  int wrong_heap = 0;
  std::vector<std::pair<uint64_t, size_t>> cleared;  // (object id, index in its range)
};
Report & report() {
  static Report r;
  return r;
}
void inst_cleared(GRHEAP_Heap * heap, void * payload) {
  Report & r = report();
  r.calls++;
  r.wrong_heap += heap != r.expected;
  size_t cursor = 0;
  size_t index = 0;
  while (grheap_weak_cleared_next(heap, payload, &cursor, &index)) {
    r.cleared.emplace_back(static_cast<Inst *>(payload)->id, index);
  }
}

const GRHEAP_WeakSpec kInstSpec = {GRHEAP_WEAK_RANGE, 0, 0, 0, false, inst_cleared};
const GRHEAP_Type kInst = GRHEAP_TYPE_INIT_ALL("host-instance", kHead, inst_trace, nullptr,
    &kInstSpec, nullptr, nullptr, nullptr, nullptr, inst_range, nullptr);

// The same with codec-encoded words: a reference is `address | 1`, a word
// whose low bits are 2 an immediate that never dies.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
const GRHEAP_WeakSpec kWordSpec = {GRHEAP_WEAK_RANGE, 0, 0, 0, true, inst_cleared};
const GRHEAP_Type kWordInst = GRHEAP_TYPE_INIT_ALL("word-instance", kHead, nullptr, nullptr,
    &kWordSpec, nullptr, nullptr, &kTagged, nullptr, inst_range, nullptr);

// A weak range with no range function: not a usable spec.
const GRHEAP_WeakSpec kNoRangeSpec = {GRHEAP_WEAK_RANGE, 0, 0, 0, false, nullptr};
const GRHEAP_Type kNoRange = GRHEAP_TYPE_INIT("no-range", kHead, nullptr, nullptr,
    &kNoRangeSpec, nullptr, nullptr);

WorldConfig quiet(int verify = 1) {
  WorldConfig c = steady();
  c.auto_collect = false;
  c.verify = verify;
  return c;
}

/* An instance of `nstrong` + `nweak` slots and `raw` bytes, rooted. */
struct Rooted {
  HeapWorld & w;
  void * obj = nullptr;
  Rooted(HeapWorld & world, uint32_t nstrong, uint32_t nweak, size_t raw = 0,
      const GRHEAP_Type * type = &kInst, uint64_t id = 1)
      : w(world) {
    EXPECT_EQ(grheap_root_add(w.heap, &obj), GRHEAP_OK);
    EXPECT_EQ(grheap_alloc_sized(w.heap, type,
                  kHead + (nstrong + nweak) * sizeof(void *) + raw, &obj),
        GRHEAP_OK);
    // The engine writes the header after the allocation.
    i()->nstrong = nstrong;
    i()->nweak = nweak;
    i()->id = id;
  }
  ~Rooted() { grheap_root_remove(w.heap, &obj); }
  Inst * i() { return static_cast<Inst *>(obj); }
  void ** weak(size_t k) { return &i()->slot[i()->nstrong + k]; }
};

GRHEAP_Handle * hold(HeapWorld & w, void * p) {
  GRHEAP_Handle * h = nullptr;
  EXPECT_EQ(grheap_handle_create(w.heap, p, &h), GRHEAP_OK);
  return h;
}

uint64_t found(HeapWorld & w) {
  uint64_t n = 0;
  EXPECT_EQ(grheap_verify(w.heap, &n), GRHEAP_OK);
  return n;
}

void reset(HeapWorld & w) {
  report() = Report();
  report().expected = w.heap;
}

}  // namespace

TEST(WeakRange, TwoLayoutsOfOneTypeEachClearTheirOwnDeadSlotsAndReportThemFromTheRangesStart) {
  HeapWorld w(quiet());
  reset(w);
  Rooted a(w, 2, 3, 24, &kInst, 1);   // two strong, three weak, raw bytes
  Rooted b(w, 0, 2, 0, &kInst, 2);    // no strong slot at all
  Node * live = new_node(w.heap, 10);
  GRHEAP_Handle * keep = hold(w, live);
  Node * kept_strongly = new_node(w.heap, 11);
  ASSERT_EQ(grheap_store(w.heap, a.i(), &a.i()->slot[0], kept_strongly), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(0), new_node(w.heap, 12)), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(1), live), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(2), kept_strongly), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, b.i(), b.weak(1), new_node(w.heap, 13)), GRHEAP_OK);
  std::memset(reinterpret_cast<unsigned char *>(a.weak(3)), 0x5A, 24); // raw: never read
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(*a.weak(0), nullptr);
  EXPECT_EQ(*a.weak(1), live);
  EXPECT_EQ(*a.weak(2), a.i()->slot[0]) << "a strong slot of the same object keeps its target";
  EXPECT_EQ(*b.weak(0), nullptr);
  EXPECT_EQ(*b.weak(1), nullptr);
  EXPECT_EQ(w.stats().weak_cleared, 2u);
  EXPECT_EQ(report().calls, 2);
  EXPECT_EQ(report().wrong_heap, 0) << "cleared is handed the heap that cleared";
  std::vector<std::pair<uint64_t, size_t>> want = {{1, 0}, {2, 1}};
  std::sort(report().cleared.begin(), report().cleared.end());
  EXPECT_EQ(report().cleared, want) << "indices count from the range's first slot";
  EXPECT_EQ(w.stats().verify_violations, 0u);
  EXPECT_EQ(w.stats().invalid_pointers, 0u);
  // Nothing new to clear: no call, the report bits were reset.
  reset(w);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(report().calls, 0);
  grheap_handle_destroy(keep);
}

TEST(WeakRange, ANewObjectNamesNoSlotsAndATypeWithNoRangeFunctionIsRefused) {
  HeapWorld w(quiet());
  reset(w);
  void * obj = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &obj), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc_sized(w.heap, &kInst, kHead + 4 * sizeof(void *), &obj), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK) << "zero counts: no slots, nothing read";
  EXPECT_EQ(report().calls, 0);
  void * bad = nullptr;
  EXPECT_EQ(grheap_alloc_sized(w.heap, &kNoRange, kHead + 8, &bad), GRHEAP_ERR_INVALID);
  EXPECT_EQ(bad, nullptr);
  ASSERT_EQ(grheap_root_remove(w.heap, &obj), GRHEAP_OK);
}

TEST(WeakRange, ARangeOutsideThePayloadIsEmptyAndBarrierVerifyReportsIt) {
  HeapWorld w(quiet());
  reset(w);
  Rooted a(w, 1, 1);
  Node * target = new_node(w.heap, 5);
  GRHEAP_Handle * keep = hold(w, target);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(0), target), GRHEAP_OK);
  EXPECT_EQ(found(w), 0u);  // the control: a range that fits
  // One slot past the payload's end. The slot inside still holds its value, so
  // the range is taken as empty, and that slot reads as having left the traced
  // set; the range itself is a second report.
  a.i()->nweak = 2;
  EXPECT_EQ(found(w), 2u);
  // With the slot emptied by a store, the range is the only report.
  a.i()->nweak = 1;
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(0), nullptr), GRHEAP_OK);
  EXPECT_EQ(found(w), 0u);
  a.i()->nweak = 2;
  EXPECT_EQ(found(w), 1u) << "the range that does not fit is reported";
  a.i()->nweak = 1;
  grheap_handle_destroy(keep);
}

TEST(WeakRange, ASlotLeavesTheRangeOnlyByAStore) {
  HeapWorld w(quiet());
  reset(w);
  Rooted a(w, 0, 2);
  Node * target = new_node(w.heap, 5);
  GRHEAP_Handle * keep = hold(w, target);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(1), target), GRHEAP_OK);
  // Shrinking the count alone takes a slot that holds a value out of the
  // range, which nothing then judges: barrier-verify reports it.
  a.i()->nweak = 1;
  EXPECT_EQ(found(w), 1u);
  // The control: store 0 into it first, then shrink.
  a.i()->nweak = 2;
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(1), nullptr), GRHEAP_OK);
  a.i()->nweak = 1;
  EXPECT_EQ(found(w), 0u);
  grheap_handle_destroy(keep);
}

TEST(WeakRange, ASlotIsReadThroughTheWeakReadEntryUnderThePoisonArm) {
  WorldConfig c = quiet();
  c.weak_poison = 1;
  HeapWorld w(c);
  reset(w);
  Rooted a(w, 1, 2);
  Node * target = new_node(w.heap, 5);
  GRHEAP_Handle * keep = hold(w, target);
  ASSERT_EQ(grheap_store(w.heap, a.i(), a.weak(0), target), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, a.i(), &a.i()->slot[0], target), GRHEAP_OK);
  EXPECT_NE(*a.weak(0), static_cast<void *>(target)) << "a weak slot of the range is masked";
  EXPECT_EQ(a.i()->slot[0], static_cast<void *>(target)) << "a strong slot is not";
  EXPECT_EQ(grheap_weak_read(w.heap, a.i(), a.weak(0)), target);
  EXPECT_TRUE(grheap_weak_equals(w.heap, a.weak(0), target));
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, a.i(), a.weak(0)), target);
  grheap_handle_destroy(keep);
  ASSERT_EQ(grheap_store(w.heap, a.i(), &a.i()->slot[0], nullptr), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, a.i(), a.weak(0)), nullptr);
  EXPECT_EQ(report().calls, 1);
  EXPECT_EQ(w.stats().verify_violations, 0u);
}

TEST(WeakRange, AnEncodedRangeLeavesImmediatesAndClearsDeadReferences) {
  WorldConfig c = quiet();
  c.codec_set = true;
  c.codec = kTagged;
  HeapWorld w(c);
  reset(w);
  // An encoded slot is eight bytes on every target, and Rooted sizes slots as
  // pointers: the difference is made up as raw bytes.
  Rooted a(w, 0, 3, 3 * (sizeof(uint64_t) - sizeof(void *)), &kWordInst);
  auto * words = reinterpret_cast<uint64_t *>(a.weak(0));
  Node * live = new_node(w.heap, 1);
  GRHEAP_Handle * keep = hold(w, live);
  ASSERT_EQ(grheap_store_word(w.heap, a.i(), &words[0], addr(new_node(w.heap, 2)) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, a.i(), &words[1], addr(live) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, a.i(), &words[2], 0x2Au), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(words[0], 0u);
  EXPECT_EQ(words[1], addr(live) | 1u);
  EXPECT_EQ(words[2], 0x2Au) << "an immediate never dies";
  EXPECT_EQ(report().cleared, (std::vector<std::pair<uint64_t, size_t>>{{1, 0}}));
  grheap_handle_destroy(keep);
}

TEST(WeakRange, AnImageCarriesATargetOnlyWhereSomethingElseReachesItAndTheRestoreRegistersTheObject) {
  struct Slots {
    std::vector<uint64_t> words;
  };
  static const GRCORE_RootSource kSource = GRCORE_ROOT_SOURCE_INIT("slots",
      [](GRCORE_Context *, void * v, const GRCORE_RootVisitor * visitor) {
        for (uint64_t & word : static_cast<Slots *>(v)->words) {
          visitor->slot(visitor->user, &word);
        }
      });
  HeapWorld src(quiet(0));
  Slots ss;
  ss.words.assign(2, 0);
  ASSERT_EQ(grcore_context_add_root_source(src.ctx, &kSource, &ss), GRCORE_OK);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc_sized(src.heap, &kInst, kHead + 3 * sizeof(void *), &p), GRHEAP_OK);
  ss.words[0] = addr(p);
  auto * inst = static_cast<Inst *>(p);
  inst->nstrong = 1;
  inst->nweak = 2;
  inst->id = 7;
  Node * reached = new_node(src.heap, 1, &kPlainNode);
  ss.words[1] = addr(reached);
  Node * unreached = new_node(src.heap, 2, &kPlainNode);
  inst = reinterpret_cast<Inst *>(ss.words[0]);
  ASSERT_EQ(grheap_store(src.heap, inst, &inst->slot[1], reinterpret_cast<void *>(ss.words[1])), GRHEAP_OK);
  ASSERT_EQ(grheap_store(src.heap, inst, &inst->slot[2], unreached), GRHEAP_OK);
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.heap, nullptr, &image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(image), 2u) << "the weakly held object alone is not carried";
  EXPECT_EQ(inst->slot[2], static_cast<void *>(unreached)) << "the source is untouched";

  HeapWorld dst(quiet(0));
  reset(dst);
  Slots ds;
  ds.words.assign(2, 0);
  ASSERT_EQ(grcore_context_add_root_source(dst.ctx, &kSource, &ds), GRCORE_OK);
  static const GRHEAP_Type * table[] = {&kInst, &kPlainNode, nullptr};
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(nullptr, nullptr);
  env.resolve = [](void * user, const char * name) -> const GRHEAP_Type * {
    for (const GRHEAP_Type ** t = static_cast<const GRHEAP_Type **>(user); *t != nullptr; t++) {
      if (std::strcmp((*t)->name, name) == 0) {
        return *t;
      }
    }
    return nullptr;
  };
  env.user = table;
  ASSERT_EQ(grheap_image_instantiate(dst.heap, image, &env), GRHEAP_OK);
  grheap_image_release(image);
  auto * restored = reinterpret_cast<Inst *>(ds.words[0]);
  EXPECT_EQ(dst.stats().weak_objects, 1u) << "the restored object is registered";
  EXPECT_EQ(restored->slot[1], reinterpret_cast<void *>(ds.words[1]));
  EXPECT_EQ(restored->slot[2], nullptr) << "written cleared, as a collection would have";
  // Registered: unreach the kept target and the next collection judges it.
  ds.words[1] = 0;
  ASSERT_EQ(grheap_collect(dst.heap), GRHEAP_OK);
  restored = reinterpret_cast<Inst *>(ds.words[0]);
  EXPECT_EQ(restored->slot[1], nullptr);
  EXPECT_EQ(report().cleared, (std::vector<std::pair<uint64_t, size_t>>{{7, 0}}));
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
