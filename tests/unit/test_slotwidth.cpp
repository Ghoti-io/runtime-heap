/**
 * @file
 *
 * A raw pointer slot is pointer-wide and an encoded word eight bytes, and a
 * slot of either kind is only pointer-aligned (i386 lays out a uint64_t member
 * at a multiple of four). On a 64-bit target these tests are ordinary; on a
 * 32-bit one each puts two slots, or a slot and a field, inside the eight
 * bytes a heap that read every slot as a 64-bit word would read or write, and
 * so fails there if any part of the heap still does.
 */

#include "../test_helpers.h"

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>

namespace {

// A reference is `address | 1`.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};

/* A pointer, a word after it, and a pointer after that: on i386 the word is
 * right after the pointer, at offset 4. A 32-bit target that aligns uint64_t to
 * 8 has padding between them. */
struct Mixed {
  void * p;
  uint64_t w;
  void * q;
  uint64_t id;
};

void mixed_trace(GRHEAP_Tracer * t, void * payload) {
  Mixed * m = static_cast<Mixed *>(payload);
  grheap_trace_slot(t, &m->p);
  grheap_trace_word(t, &m->w);
  grheap_trace_slot(t, &m->q);
}

const GRHEAP_Type kMixed = GRHEAP_TYPE_INIT_CODEC("mixed", sizeof(Mixed), mixed_trace, nullptr,
    nullptr, nullptr, nullptr, &kTagged);

/* A weak cell whose next field is a strong pointer the trace reports. */
struct Cell {
  void * target;  // weak
  void * strong;
};

void cell_trace(GRHEAP_Tracer * t, void * payload) {
  grheap_trace_slot(t, &static_cast<Cell *>(payload)->strong);
}

const GRHEAP_WeakSpec kCellSpec = {GRHEAP_WEAK_CELL, offsetof(Cell, target), 0, 0, false, nullptr};
const GRHEAP_Type kCell = GRHEAP_TYPE_INIT("cell", sizeof(Cell), cell_trace, nullptr, &kCellSpec,
    nullptr, nullptr);

/* A weak array of raw pointers after a 16-byte head. */
const GRHEAP_WeakSpec kArrSpec = {GRHEAP_WEAK_ARRAY, 16, 0, 0, false, nullptr};
const GRHEAP_Type kArr = GRHEAP_TYPE_INIT("array", 16, nullptr, nullptr, &kArrSpec, nullptr, nullptr);

WorldConfig counting() {
  WorldConfig c = steady();
  c.verify = 1;  // count
  return c;
}

uint64_t violations(HeapWorld & w) {
  uint64_t v = 12345;
  EXPECT_EQ(grheap_verify(w.heap, &v), GRHEAP_OK);
  return v;
}

}  // namespace

TEST(SlotWidth, ThePointerAndWordSlotsOfOneObjectAreEachTheirOwnWidth) {
#if defined(__i386__)
  static_assert(offsetof(Mixed, w) == sizeof(void *),
      "on i386 the word follows the pointer with no padding");
#endif
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kMixed, &root), GRHEAP_OK);
  Mixed * m = static_cast<Mixed *>(root);
  Node * a = new_node(w.heap, 1, &kPlainNode);
  Node * b = new_node(w.heap, 2, &kPlainNode);
  Node * c = new_node(w.heap, 3, &kPlainNode);
  ASSERT_EQ(grheap_store_word(w.heap, m, &m->w, addr(b) | 1u), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, m, &m->p, a), GRHEAP_OK);  // must not touch w
  ASSERT_EQ(grheap_store(w.heap, m, &m->q, c), GRHEAP_OK);
  m->id = 77;  // a plain field after the last slot
  EXPECT_EQ(m->w, addr(b) | 1u);
  EXPECT_EQ(violations(w), 0u);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().live_objects, 4u) << "the object and the three it names";
  EXPECT_EQ(w.stats().verify_violations, 0u);
  // A raw write to the pointer alone is found, and only it.
  m->q = a;
  EXPECT_EQ(violations(w), 1u);
  ASSERT_EQ(grheap_store(w.heap, m, &m->q, c), GRHEAP_OK);
  EXPECT_EQ(violations(w), 0u);
  // A range clear of the first two slots clears exactly their bytes.
  ASSERT_EQ(grheap_clear_range(w.heap, m, &m->p, offsetof(Mixed, q)), GRHEAP_OK);
  EXPECT_EQ(m->p, nullptr);
  EXPECT_EQ(m->w, 0u);
  EXPECT_EQ(m->q, static_cast<void *>(c));
  EXPECT_EQ(violations(w), 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(SlotWidth, ClearingADeadWeakTargetLeavesTheFieldAfterIt) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, &root), GRHEAP_OK);
  Cell * cell = static_cast<Cell *>(root);
  Node * kept = new_node(w.heap, 1, &kPlainNode);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->strong, kept), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, new_node(w.heap, 2, &kPlainNode)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(cell->target, nullptr) << "the target died";
  EXPECT_EQ(cell->strong, static_cast<void *>(kept)) << "and the next slot is untouched";
  EXPECT_EQ(w.stats().live_objects, 2u);
  EXPECT_EQ(w.stats().verify_violations, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(SlotWidth, AWeakArrayOfPointersHasAPointerWideSlotForEachPointer) {
  HeapWorld w(counting());
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc_sized(w.heap, &kArr, 16 + 3 * sizeof(void *), &root), GRHEAP_OK);
  auto ** slot = reinterpret_cast<void **>(static_cast<unsigned char *>(root) + 16);
  void * keep = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &keep), GRHEAP_OK);
  keep = new_node(w.heap, 1, &kPlainNode);
  ASSERT_EQ(grheap_store(w.heap, root, &slot[0], new_node(w.heap, 2, &kPlainNode)), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, root, &slot[1], keep), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, root, &slot[2], new_node(w.heap, 3, &kPlainNode)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(slot[0], nullptr);
  EXPECT_EQ(slot[1], keep) << "the live middle slot is kept, whatever its neighbours";
  EXPECT_EQ(slot[2], nullptr);
  EXPECT_EQ(grheap_weak_read(w.heap, root, &slot[1]), keep);
  EXPECT_EQ(w.stats().verify_violations, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &keep), GRHEAP_OK);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(SlotWidth, TheWeakPoisonArmMasksAPointerSlotInItsOwnWidth) {
  WorldConfig c = counting();
  c.weak_poison = 1;
  HeapWorld w(c);
  void * root = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &root), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kCell, &root), GRHEAP_OK);
  Cell * cell = static_cast<Cell *>(root);
  Node * kept = new_node(w.heap, 1, &kPlainNode);
  void * held = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &held), GRHEAP_OK);
  held = new_node(w.heap, 2, &kPlainNode);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->strong, kept), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, cell, &cell->target, held), GRHEAP_OK);
  EXPECT_NE(cell->target, held) << "kept masked in memory";
  EXPECT_EQ(cell->strong, static_cast<void *>(kept));
  EXPECT_EQ(grheap_weak_read(w.heap, cell, &cell->target), held);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(grheap_weak_read(w.heap, cell, &cell->target), held) << "a live target survives";
  EXPECT_EQ(w.stats().verify_violations, 0u);
  ASSERT_EQ(grheap_root_remove(w.heap, &held), GRHEAP_OK);
  ASSERT_EQ(grheap_root_remove(w.heap, &root), GRHEAP_OK);
}

TEST(SlotWidth, AConservativeRangeFindsAWordAndAPointerAtEveryPointerAlignedPlace) {
  HeapWorld w(steady());
  // A frame of 8-aligned storage with a word at the first pointer-aligned
  // place that is not 8-aligned on a 32-bit target, and a raw pointer in the
  // last pointer-wide slot of the range (no 8 bytes fit there on 32-bit).
  alignas(8) unsigned char frame[8 + sizeof(void *) + 8 + sizeof(void *)] = {};
  Node * by_word = new_node(w.heap, 1, &kPlainNode);
  Node * by_pointer = new_node(w.heap, 2, &kPlainNode);
  uint64_t word = addr(by_word);
  std::memcpy(frame + sizeof(void *), &word, sizeof word);
  void * last = by_pointer;
  std::memcpy(frame + sizeof frame - sizeof(void *), &last, sizeof last);
  HeldRoots held;
  auto lo = reinterpret_cast<uint64_t>(frame);
  // Low pointer-wide bits only, so a 64-bit read that straddles two slots
  // still names the pointer in its low half on a little-endian target; the
  // pointer-wide read is what finds it on a big-endian one, and at the end.
  held.ranges.push_back(GRCORE_ConservativeRange{
      lo, lo + sizeof frame, static_cast<uint64_t>(UINTPTR_MAX), 0, 0});
  ASSERT_EQ(grcore_context_add_root_source(w.ctx, &kHeldSource, &held), GRCORE_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().live_objects, 2u) << "both are held by the frame";
}

TEST(SlotWidth, AnImageOfTheOtherPointerWidthIsRefused) {
  // An image holds what a context root source reports (a raw root slot is
  // the host's, and refused).
  HeapWorld src(steady());
  uint64_t slot = 0;
  HeldRoots roots;
  roots.slots = {&slot};
  ASSERT_EQ(grcore_context_add_root_source(src.ctx, &kHeldSource, &roots), GRCORE_OK);
  slot = addr(new_node(src.heap, 1, &kPlainNode));
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.heap, nullptr, &image), GRHEAP_OK);
  size_t size = 0;
  // The header's second little-endian word, after the prefix (magic, kind,
  // version, producer, build identity), is the taking machine's pointer
  // width. The bytes belong to the image, which this test alone holds.
  auto * bytes = static_cast<unsigned char *>(const_cast<void *>(grheap_image_bytes(image, &size)));
  ASSERT_GE(size, 14u);
  const size_t producer = bytes[12];
  unsigned char * field = bytes + 14 + producer + bytes[13 + producer] + 8;
  ASSERT_LE(static_cast<size_t>(field + 8 - bytes), size);
  const unsigned char original = field[0];
  EXPECT_EQ(original, sizeof(void *));
  field[0] = static_cast<unsigned char>(12u - sizeof(void *));
  const GRHEAP_Type * table[] = {&kPlainNode, nullptr};
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(nullptr, nullptr);
  env.resolve = [](void * user, const char * name) -> const GRHEAP_Type * {
    for (auto ** t = static_cast<const GRHEAP_Type **>(user); *t != nullptr; t++) {
      if (std::strcmp((*t)->name, name) == 0) {
        return *t;
      }
    }
    return nullptr;
  };
  env.user = table;
  {
    HeapWorld dst(steady());
    uint64_t dslot = 0;
    HeldRoots droots;
    droots.slots = {&dslot};
    ASSERT_EQ(grcore_context_add_root_source(dst.ctx, &kHeldSource, &droots), GRCORE_OK);
    // The type has no layout, so its payload is the taker's: another
    // pointer width is unsupported, and the failure names the type.
    EXPECT_EQ(grheap_image_instantiate(dst.heap, image, &env), GRHEAP_ERR_UNSUPPORTED);
    EXPECT_EQ(dst.stats().live_objects, 0u);
    GRHEAP_ImageFailure f;
    ASSERT_EQ(grheap_image_failure(dst.heap, &f), GRHEAP_OK);
    EXPECT_STREQ(f.type, "plain");
  }
  field[0] = original;  // the control
  {
    HeapWorld dst(steady());
    uint64_t dslot = 0;
    HeldRoots droots;
    droots.slots = {&dslot};
    ASSERT_EQ(grcore_context_add_root_source(dst.ctx, &kHeldSource, &droots), GRCORE_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.heap, image, &env), GRHEAP_OK);
    EXPECT_EQ(dst.stats().live_objects, 1u);
    EXPECT_NE(dslot, 0u);
  }
  grheap_image_release(image);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
