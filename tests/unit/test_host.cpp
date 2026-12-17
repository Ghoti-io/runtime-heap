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
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <gtest/gtest.h>

// The instance of a host-defined type in the collector (host.h): strong slots
// traced, weak slots cleared, raw bytes never traced; the torture canary and
// stray-word scan, each seen to fail and seen silent without torture; the
// finalizer given the detached bytes; images through `encode`/`decode`.

namespace {

// The heap's codec here: a reference is `address | 1`.
const GRHEAP_ValueCodec kTagged = {3, 1, ~UINT64_C(3), 0, 0};
// A second engine's: a reference is `address | 2`.
const GRHEAP_ValueCodec kOther = {3, 2, ~UINT64_C(3), 0, 0};

uint64_t ref(const void * p) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) | 1u; }
uint64_t other_ref(const void * p) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) | 2u; }

const GRHEAP_WeakSpec kWeakSpec = {GRHEAP_WEAK_RANGE, 0, 0, 0, true, nullptr};
const GRHEAP_Type kHostPlain = GRHEAP_HOST_INSTANCE_TYPE("host plain", nullptr, false, nullptr);
const GRHEAP_Type kHostFinal = GRHEAP_HOST_INSTANCE_TYPE("host final", nullptr, true, nullptr);
const GRHEAP_Type kHostWeak = GRHEAP_HOST_INSTANCE_TYPE("host weak", nullptr, false, &kWeakSpec);
const GRHEAP_Type kHostOther = GRHEAP_HOST_INSTANCE_TYPE("host other", &kOther, false, nullptr);
// Made by hand with the instance hooks but a trace of its own: it carries no
// host-instance mark, which only GRHEAP_HOST_INSTANCE_TYPE sets.
const GRHEAP_Type kMixed = GRHEAP_TYPE_INIT_ALL("mixed", sizeof(GRHEAP_HostInstance), node_trace,
    nullptr, nullptr, grheap_host_instance_snapshot, grheap_host_instance_restore, nullptr,
    nullptr, grheap_host_instance_weak_range, nullptr);

// --- the finalizer's record ---
struct Finals {
  int calls = 0;
  const GRCORE_HostType * type = nullptr;
  size_t byte_count = 0;
  std::vector<unsigned char> bytes;
  const GRHEAP_HostInstance * watched = nullptr;  // an instance to inspect while it dies
  const GRCORE_HostType * watched_type = reinterpret_cast<const GRCORE_HostType *>(1);
  uint64_t watched_slots = 1;
};
Finals & finals() {
  static Finals f;
  return f;
}
void record_final(const GRCORE_HostType * type, void * bytes, size_t n) {
  Finals & f = finals();
  f.calls++;
  f.type = type;
  f.byte_count = n;
  f.bytes.assign(static_cast<unsigned char *>(bytes), static_cast<unsigned char *>(bytes) + n);
  if (f.watched != nullptr &&
      static_cast<const unsigned char *>(bytes) ==
          reinterpret_cast<const unsigned char *>(
              &grheap_host_instance_words(const_cast<GRHEAP_HostInstance *>(f.watched))[f.watched->slot_count])) {
    f.watched_type = f.watched->type;
    const uint64_t * words = grheap_host_instance_words(const_cast<GRHEAP_HostInstance *>(f.watched));
    f.watched_slots = words[0] | words[1];
  }
}

// --- encode/decode: the bytes are written inverted, so a copy of them would differ ---
GRCORE_Result enc(const GRCORE_HostType *, const void * bytes, uint8_t * out, size_t cap, size_t * len) {
  *len = 8;
  if (cap < 8) {
    return GRCORE_ERR_LIMIT;
  }
  for (size_t i = 0; i < 8; i++) {
    out[i] = static_cast<uint8_t>(~static_cast<const uint8_t *>(bytes)[i]);
  }
  return GRCORE_OK;
}
GRCORE_Result dec(const GRCORE_HostType *, const uint8_t * in, size_t len, void * bytes) {
  if (len != 8) {
    return GRCORE_ERR_CORRUPT;
  }
  for (size_t i = 0; i < 8; i++) {
    static_cast<uint8_t *>(bytes)[i] = static_cast<uint8_t>(~in[i]);
  }
  return GRCORE_OK;
}

const uint32_t kWeakOne[] = {1};

GRCORE_HostType make_type(const char * name, uint32_t slots, uint32_t bytes) {
  GRCORE_HostType t = GRCORE_HOST_TYPE_INIT(name, 1);
  t.slot_count = slots;
  t.byte_count = bytes;
  return t;
}

const GRCORE_HostType kPoint = make_type("point", 2, 24);
const GRCORE_HostType kPointAgain = make_type("point", 2, 24);   // same name and version, another header
const GRCORE_HostType kWeakT = [] {
  GRCORE_HostType t = make_type("weakish", 3, 24);
  t.weak_slots = kWeakOne;
  t.weak_slot_count = 1;
  return t;
}();
const GRCORE_HostType kFinalT = [] {
  GRCORE_HostType t = make_type("finalized", 2, 16);
  t.finalizer = record_final;
  return t;
}();
const GRCORE_HostType kCoded = [] {
  GRCORE_HostType t = make_type("coded", 1, 8);
  t.encode = enc;
  t.decode = dec;
  return t;
}();
const GRCORE_HostType kCodedFinal = [] {
  GRCORE_HostType t = make_type("coded_final", 1, 8);
  t.encode = enc;
  t.decode = dec;
  t.finalizer = record_final;
  return t;
}();
const GRCORE_HostType kOtherT = make_type("other", 1, 0);
const uint32_t kWeakZero[] = {0};
const GRCORE_HostType kPairWeak0 = [] {  // two slots, the first weak
  GRCORE_HostType t = make_type("pairw", 2, 0);
  t.weak_slots = kWeakZero;
  t.weak_slot_count = 1;
  return t;
}();
const GRCORE_HostType kPairWeak1 = [] {  // the same name, version and counts; the second weak
  GRCORE_HostType t = make_type("pairw", 2, 0);
  t.weak_slots = kWeakOne;
  t.weak_slot_count = 1;
  return t;
}();
const GRCORE_HostType kBad = make_type("9bad", 1, 0);  // a name starting with a digit

WorldConfig cfg(int torture = 0, int verify = 1) {
  WorldConfig c = steady();
  c.auto_collect = false;
  c.codec_set = true;
  c.codec = kTagged;
  c.torture = torture;
  c.verify = verify;
  return c;
}

/** Registers the tests' types. */
void register_all(GRHEAP_Heap * heap) {
  for (const GRCORE_HostType * t : {&kPoint, &kWeakT, &kFinalT, &kCoded, &kOtherT}) {
    EXPECT_EQ(grheap_host_type_register(heap, t), GRHEAP_OK) << t->name;
  }
}

bool was_destroyed(uint64_t id) {
  auto & log = destroyed_log();
  return std::find(log.begin(), log.end(), id) != log.end();
}

/** An instance rooted for its lifetime. */
struct RootedInstance {
  HeapWorld & w;
  GRHEAP_HostInstance * inst = nullptr;
  RootedInstance(HeapWorld & world, const GRHEAP_Type * heap_type, const GRCORE_HostType * type,
      uint32_t engine_word = 7)
      : w(world) {
    EXPECT_EQ(grheap_root_add(w.heap, reinterpret_cast<void **>(&inst)), GRHEAP_OK);
    EXPECT_EQ(grheap_host_instance_alloc(w.heap, heap_type, type, engine_word, &inst), GRHEAP_OK);
  }
  ~RootedInstance() { grheap_root_remove(w.heap, reinterpret_cast<void **>(&inst)); }
  uint64_t * slot(uint32_t i) { return grheap_host_instance_slot(inst, i); }
  unsigned char * bytes() { return static_cast<unsigned char *>(grheap_host_instance_bytes(inst)); }
};

}  // namespace

TEST(HostInstance, ATypeIsRegisteredOnceAndAnotherHeaderUnderItsNameAndVersionIsRefused) {
  HeapWorld w(cfg());
  EXPECT_EQ(grheap_host_type_find(w.heap, "point", 1), nullptr);
  ASSERT_EQ(grheap_host_type_register(w.heap, &kPoint), GRHEAP_OK);
  EXPECT_EQ(grheap_host_type_register(w.heap, &kPoint), GRHEAP_OK) << "the same pointer again";
  EXPECT_EQ(grheap_host_type_register(w.heap, &kPointAgain), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_host_type_register(w.heap, &kBad), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_host_type_register(w.heap, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_host_type_register(nullptr, &kPoint), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_host_type_find(w.heap, "point", 1), &kPoint);
  EXPECT_EQ(grheap_host_type_find(w.heap, "point", 2), nullptr);
  EXPECT_EQ(grheap_host_type_find(w.heap, "poin", 1), nullptr);
  // Many types: the registry grows past its first capacity.
  std::vector<GRCORE_HostType> many;
  std::vector<std::string> names;
  for (int i = 0; i < 20; i++) {
    names.push_back("t" + std::to_string(i));
  }
  for (int i = 0; i < 20; i++) {
    many.push_back(make_type(names[static_cast<size_t>(i)].c_str(), 0, 0));
  }
  for (auto & t : many) {
    ASSERT_EQ(grheap_host_type_register(w.heap, &t), GRHEAP_OK);
  }
  for (auto & t : many) {
    EXPECT_EQ(grheap_host_type_find(w.heap, t.name, 1), &t);
  }
  EXPECT_EQ(grheap_host_type_find(w.heap, "point", 1), &kPoint);
}

TEST(HostInstance, AllocationRefusesAnUnregisteredTypeAndAHeapTypeThatDoesNotFit) {
  HeapWorld w(cfg());
  GRHEAP_HostInstance * inst = nullptr;
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kHostPlain, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "not registered";
  register_all(w.heap);
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kHostFinal, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "a destroy hook for a type with no finalizer";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kHostPlain, &kFinalT, 0, &inst), GRHEAP_ERR_INVALID)
      << "no destroy hook for a type with a finalizer";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kHostPlain, &kWeakT, 0, &inst), GRHEAP_ERR_INVALID)
      << "no weak range for a type with weak slots";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kHostWeak, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "a weak range for a type with none";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kNode, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "a heap type whose hooks are not the instance's";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kPlainNode, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "no destroy hook and no weak spec, as the type asks, but another engine's trace";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &kMixed, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "the instance's image and weak hooks with another engine's trace";
  GRHEAP_Type unmarked = kHostPlain;
  unmarked.host_instance = false;
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &unmarked, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "the instance's hooks in a type the macro did not make";
  GRHEAP_Type older = kHostPlain;
  older.struct_size = offsetof(GRHEAP_Type, host_instance);
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, &older, &kPoint, 0, &inst), GRHEAP_ERR_INVALID)
      << "the mark is beyond the type's stated size, so it is not read";
  EXPECT_EQ(grheap_host_instance_alloc(w.heap, nullptr, &kPoint, 0, &inst), GRHEAP_ERR_INVALID);
  EXPECT_EQ(inst, nullptr) << "nothing written on a refusal";
  ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostPlain, &kPoint, 42, &inst), GRHEAP_OK);
  EXPECT_EQ(inst->engine_word, 42u);
  EXPECT_EQ(inst->engine_flags, 0u);
  EXPECT_EQ(inst->heap_flags, 0u) << "no canary without torture";
  EXPECT_EQ(inst->type, &kPoint);
  EXPECT_EQ(inst->slot_count, 2u);
  EXPECT_EQ(inst->weak_count, 0u);
  size_t size = 0;
  ASSERT_EQ(grheap_size_of(w.heap, inst, &size), GRHEAP_OK);
  EXPECT_EQ(size, GRHEAP_HOST_HEADER_BYTES + 2 * 8 + 24);
  EXPECT_EQ(*grheap_host_instance_slot(inst, 0), 0u);
  EXPECT_EQ(*grheap_host_instance_slot(inst, 1), 0u);
  EXPECT_EQ(grheap_host_instance_slot(inst, 2), nullptr);
  auto * raw = static_cast<unsigned char *>(grheap_host_instance_bytes(inst));
  EXPECT_EQ(raw, reinterpret_cast<unsigned char *>(&grheap_host_instance_words(inst)[2]));
  for (int i = 0; i < 24; i++) {
    EXPECT_EQ(raw[i], 0u);
  }
}

TEST(HostInstance, StrongSlotsKeepWeakSlotsClearAndRawBytesNeverHoldTheirReferents) {
  HeapWorld w(cfg());
  register_all(w.heap);
  destroyed_log().clear();
  RootedInstance r(w, &kHostWeak, &kWeakT);
  ASSERT_NE(r.inst, nullptr);
  EXPECT_EQ(r.inst->weak_count, 1u);
  // Declared slot 1 is weak, so it is placed last.
  EXPECT_EQ(r.slot(0), &grheap_host_instance_words(r.inst)[0]);
  EXPECT_EQ(r.slot(2), &grheap_host_instance_words(r.inst)[1]);
  EXPECT_EQ(r.slot(1), &grheap_host_instance_words(r.inst)[2]);
  Node * a = new_node(w.heap, 1);
  Node * b = new_node(w.heap, 2);
  Node * c = new_node(w.heap, 3);
  Node * d = new_node(w.heap, 4);
  ASSERT_EQ(grheap_store_word(w.heap, r.inst, r.slot(0), ref(a)), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.inst, r.slot(1), ref(b)), GRHEAP_OK);
  ASSERT_EQ(grheap_store_word(w.heap, r.inst, r.slot(2), ref(c)), GRHEAP_OK);
  uint64_t hidden = ref(d);
  std::memcpy(r.bytes() + 8, &hidden, sizeof hidden);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(was_destroyed(1)) << "a strong slot keeps its referent";
  EXPECT_FALSE(was_destroyed(3)) << "the strong slot after the weak one in declaration order";
  EXPECT_TRUE(was_destroyed(2)) << "a weak slot does not";
  EXPECT_TRUE(was_destroyed(4)) << "raw bytes are never traced";
  EXPECT_EQ(grheap_weak_read_word(w.heap, r.inst, r.slot(1)), 0u) << "the weak slot is cleared";
  EXPECT_EQ(*r.slot(0), ref(a));
  EXPECT_EQ(w.stats().verify_violations, 0u);
  EXPECT_EQ(w.stats().invalid_pointers, 0u);
}

TEST(HostInstance, AnUnheldInstanceDiesAndANewOneIsCollectedLikeAnyObject) {
  HeapWorld w(cfg());
  register_all(w.heap);
  GRHEAP_Stats before = w.stats();
  GRHEAP_HostInstance * inst = nullptr;
  ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostPlain, &kPoint, 0, &inst), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(grheap_contains(w.heap, inst));
  EXPECT_EQ(w.stats().live_objects, before.live_objects);
}

TEST(HostInstance, TheFinalizerGetsTheDetachedBytesOnceAndATypeWithNoneHasNoHook) {
  finals() = Finals();
  {
    HeapWorld w(cfg());
    register_all(w.heap);
    GRHEAP_HostInstance * inst = nullptr;
    ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostFinal, &kFinalT, 0, &inst), GRHEAP_OK);
    Node * n = new_node(w.heap, 9);
    ASSERT_EQ(grheap_store_word(w.heap, inst, grheap_host_instance_slot(inst, 0), ref(n)), GRHEAP_OK);
    auto * raw = static_cast<unsigned char *>(grheap_host_instance_bytes(inst));
    for (int i = 0; i < 16; i++) {
      raw[i] = static_cast<unsigned char>(0xA0 + i);
    }
    finals().watched = inst;
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(finals().calls, 1);
    EXPECT_EQ(finals().type, &kFinalT) << "the type, which outlives the instance";
    EXPECT_EQ(finals().byte_count, 16u);
    std::vector<unsigned char> want;
    for (int i = 0; i < 16; i++) {
      want.push_back(static_cast<unsigned char>(0xA0 + i));
    }
    EXPECT_EQ(finals().bytes, want);
    EXPECT_EQ(finals().watched_type, nullptr) << "the instance has no type while its finalizer runs";
    EXPECT_EQ(finals().watched_slots, 0u) << "nor any slot";
    finals().watched = nullptr;
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(finals().calls, 1) << "once per instance";
    // Three more, two dead at a collection, one live until the heap goes.
    for (int i = 0; i < 2; i++) {
      ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostFinal, &kFinalT, 0, &inst), GRHEAP_OK);
    }
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(finals().calls, 3);
    GRHEAP_HostInstance * kept = nullptr;
    ASSERT_EQ(grheap_root_add(w.heap, reinterpret_cast<void **>(&kept)), GRHEAP_OK);
    ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostFinal, &kFinalT, 0, &kept), GRHEAP_OK);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(finals().calls, 3);
  }
  EXPECT_EQ(finals().calls, 4) << "the heap's destruction finalizes what is left";
  EXPECT_EQ(kHostPlain.destroy, nullptr) << "a type with no finalizer has no destroy hook to run";
}

// --- what the host asked the heap to keep until after the last finalizer ---
struct Releases {
  std::vector<int> order;       // which hold, in the order they ran
  std::vector<int> finals_seen; // the finalizer calls so far, as each ran
};
Releases & releases() {
  static Releases r;
  return r;
}
void release_hold(void * user) {
  releases().order.push_back(static_cast<int>(reinterpret_cast<intptr_t>(user)));
  releases().finals_seen.push_back(finals().calls);
}

TEST(HostInstance, AHoldIsReleasedOnceAfterTheLastFinalizerAndLastInFirstOut) {
  finals() = Finals();
  releases() = Releases();
  // Rooted, so a collection leaves them for the heap's destruction to finalize; declared before the world so
  // the roots outlive it.
  GRHEAP_HostInstance * kept[3] = {nullptr, nullptr, nullptr};
  {
    HeapWorld w(cfg());
    register_all(w.heap);
    ASSERT_EQ(grheap_host_type_hold(w.heap, release_hold, reinterpret_cast<void *>(1)), GRHEAP_OK);
    ASSERT_EQ(grheap_host_type_hold(w.heap, release_hold, reinterpret_cast<void *>(2)), GRHEAP_OK);
    // Enough holds to grow the table past its first size.
    for (intptr_t i = 3; i <= 9; i++) {
      ASSERT_EQ(grheap_host_type_hold(w.heap, release_hold, reinterpret_cast<void *>(i)), GRHEAP_OK);
    }
    for (int i = 0; i < 3; i++) {
      ASSERT_EQ(grheap_root_add(w.heap, reinterpret_cast<void **>(&kept[i])), GRHEAP_OK);
      ASSERT_EQ(grheap_host_instance_alloc(w.heap, &kHostFinal, &kFinalT, 0, &kept[i]), GRHEAP_OK);
    }
    EXPECT_TRUE(releases().order.empty()) << "nothing is released while the heap lives";
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_TRUE(releases().order.empty()) << "nor by a collection";
    EXPECT_EQ(finals().calls, 0) << "the instances are held, so only the heap's destruction finalizes them";
  }
  EXPECT_EQ(finals().calls, 3);
  ASSERT_EQ(releases().order.size(), 9u) << "each hold exactly once";
  for (size_t i = 0; i < 9; i++) {
    EXPECT_EQ(releases().order[i], static_cast<int>(9 - i)) << "last in, first out";
    EXPECT_EQ(releases().finals_seen[i], 3) << "after every finalizer: a finalizer reads its type";
  }
}

TEST(HostInstance, AHoldRefusesWhatCannotBeKept) {
  HeapWorld w(cfg());
  EXPECT_EQ(grheap_host_type_hold(nullptr, release_hold, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_host_type_hold(w.heap, nullptr, nullptr), GRHEAP_ERR_INVALID);
}

TEST(HostInstance, UnderTortureARawByteReferenceAndAnOverwrittenCanaryAreCounted) {
  HeapWorld w(cfg(1, 1));
  register_all(w.heap);
  RootedInstance r(w, &kHostPlain, &kPoint);
  ASSERT_NE(r.inst, nullptr);
  EXPECT_EQ(r.inst->heap_flags, GRHEAP_HOST_CANARY);
  size_t size = 0;
  ASSERT_EQ(grheap_size_of(w.heap, r.inst, &size), GRHEAP_OK);
  EXPECT_EQ(size, GRHEAP_HOST_HEADER_BYTES + 2 * 8 + 24 + GRHEAP_HOST_CANARY_BYTES);
  Node * n = new_node(w.heap, 5);
  GRHEAP_Handle * h = nullptr;
  ASSERT_EQ(grheap_handle_create(w.heap, n, &h), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().host_stray_words, 0u) << "control: clean bytes";
  EXPECT_EQ(w.stats().host_canary_violations, 0u) << "control: intact canary";
  uint64_t hidden = ref(n);
  std::memcpy(r.bytes() + 16, &hidden, sizeof hidden);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_GE(w.stats().host_stray_words, 1u);
  std::memset(r.bytes() + 16, 0, 8);
  uint64_t strays = w.stats().host_stray_words;
  r.bytes()[24] = 0;  // one byte past the raw bytes: the canary's first
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_GE(w.stats().host_canary_violations, 1u);
  EXPECT_EQ(w.stats().host_stray_words, strays) << "the cleared word is no longer found";
  r.bytes()[24] = GRHEAP_HOST_CANARY_BYTE;
  grheap_handle_destroy(h);
}

TEST(HostInstance, WithoutTortureThereIsNoCanaryAndNoScan) {
  HeapWorld w(cfg(0, 1));
  register_all(w.heap);
  RootedInstance r(w, &kHostPlain, &kPoint);
  EXPECT_EQ(r.inst->heap_flags, 0u);
  Node * n = new_node(w.heap, 6);
  GRHEAP_Handle * h = nullptr;
  ASSERT_EQ(grheap_handle_create(w.heap, n, &h), GRHEAP_OK);
  uint64_t hidden = ref(n);
  std::memcpy(r.bytes() + 16, &hidden, sizeof hidden);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_EQ(w.stats().host_stray_words, 0u);
  EXPECT_EQ(w.stats().host_canary_violations, 0u);
  grheap_handle_destroy(h);
}

TEST(HostInstanceDeathTest, UnderVerifyAbortAStrayWordAbortsNamingTheType) {
  // Threadsafe re-executes the binary; an emulator that cannot sets
  // GRHEAP_TEST_DEATH_FAST, as the other death tests read it.
  ::testing::FLAGS_gtest_death_test_style =
      std::getenv("GRHEAP_TEST_DEATH_FAST") != nullptr ? "fast" : "threadsafe";
  EXPECT_DEATH(
      {
        HeapWorld w(cfg(1, 2));
        register_all(w.heap);
        RootedInstance r(w, &kHostPlain, &kPoint);
        Node * n = new_node(w.heap, 7);
        GRHEAP_Handle * h = nullptr;
        (void)grheap_handle_create(w.heap, n, &h);
        uint64_t hidden = ref(n);
        std::memcpy(r.bytes(), &hidden, sizeof hidden);
        (void)grheap_collect(w.heap);
      },
      "host-instance torture: a live reference in raw bytes: type \"point\" version 1");
}

TEST(HostInstance, TwoCodecsShareOneHeapEachDecodingItsOwnSlots) {
  HeapWorld w(cfg());
  register_all(w.heap);
  destroyed_log().clear();
  RootedInstance mine(w, &kHostOther, &kOtherT);
  RootedInstance theirs(w, &kHostOther, &kOtherT);
  Node * kept = new_node(w.heap, 11);
  Node * lost = new_node(w.heap, 12);
  ASSERT_EQ(grheap_store_word(w.heap, mine.inst, mine.slot(0), other_ref(kept)), GRHEAP_OK);
  // The heap codec's word for `lost` fails the other codec's tag test: an immediate.
  ASSERT_EQ(grheap_store_word(w.heap, theirs.inst, theirs.slot(0), ref(lost)), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  EXPECT_FALSE(was_destroyed(11)) << "a reference in the instance's codec keeps its referent";
  EXPECT_TRUE(was_destroyed(12)) << "another codec's word is not a reference here";
  EXPECT_EQ(w.stats().invalid_pointers, 0u);
}

namespace {

struct Slots {
  std::vector<uint64_t> words;
};
void slots_enumerate(GRCORE_Context *, void * v, const GRCORE_RootVisitor * visitor) {
  for (uint64_t & word : static_cast<Slots *>(v)->words) {
    visitor->slot(visitor->user, &word);
  }
}
const GRCORE_RootSource kSource = GRCORE_ROOT_SOURCE_INIT("slots", slots_enumerate);

struct ImgWorld {
  HeapWorld w;
  Slots s;
  ImgWorld() : w(cfg()) {
    s.words.assign(1, 0);
    EXPECT_EQ(grcore_context_add_root_source(w.ctx, &kSource, &s), GRCORE_OK);
  }
};

const GRHEAP_Type * resolve(void *, const char * name) {
  for (const GRHEAP_Type * t : {&kNode, &kHostPlain, &kHostFinal, &kHostWeak, &kHostOther}) {
    if (std::strcmp(t->name, name) == 0) {
      return t;
    }
  }
  return nullptr;
}

}  // namespace

TEST(HostInstance, AnImageCarriesTheBytesThroughEncodeAndNoHostPointer) {
  ImgWorld src;
  register_all(src.w.heap);
  GRHEAP_HostInstance * inst = nullptr;
  ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostPlain, &kCoded, 3, &inst), GRHEAP_OK);
  src.s.words[0] = ref(inst);
  Node * n = new_node(src.w.heap, 21);
  ASSERT_EQ(grheap_store_word(src.w.heap, inst, grheap_host_instance_slot(inst, 0), ref(n)), GRHEAP_OK);
  const unsigned char want[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  std::memcpy(grheap_host_instance_bytes(inst), want, 8);
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
  size_t image_size = 0;
  auto * bytes = static_cast<const unsigned char *>(grheap_image_bytes(image, &image_size));
  uintptr_t type_address = reinterpret_cast<uintptr_t>(&kCoded);
  for (size_t off = 0; off + sizeof type_address <= image_size; off++) {
    uintptr_t word;
    std::memcpy(&word, bytes + off, sizeof word);
    ASSERT_NE(word, type_address) << "the type's address is in the image at " << off;
  }
  EXPECT_EQ(std::search(bytes, bytes + image_size, want, want + 8), bytes + image_size)
      << "the raw bytes are in the image only in their encoded form";
  ImgWorld dst;
  register_all(dst.w.heap);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, nullptr);
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_OK);
  auto * copy = reinterpret_cast<GRHEAP_HostInstance *>(static_cast<uintptr_t>(dst.s.words[0] & ~UINT64_C(3)));
  ASSERT_TRUE(grheap_contains(dst.w.heap, copy));
  EXPECT_EQ(copy->type, &kCoded);
  EXPECT_EQ(copy->engine_word, 3u);
  EXPECT_EQ(std::memcmp(grheap_host_instance_bytes(copy), want, 8), 0);
  uint64_t slot = *grheap_host_instance_slot(copy, 0);
  auto * node = reinterpret_cast<Node *>(static_cast<uintptr_t>(slot & ~UINT64_C(3)));
  ASSERT_TRUE(grheap_contains(dst.w.heap, node)) << "the slot was patched to the new object";
  EXPECT_EQ(node->id, 21u);
  EXPECT_EQ(dst.w.stats().verify_violations, 0u);
  grheap_image_release(image);
}

TEST(HostInstance, AnInstanceIsLaidOutByTheHeapSoItsImageReadsOnAnotherByteOrderOrWidth) {
  // The header's integers are little-endian in the image and its type
  // pointer is padding, so an image holding only instances does not depend on
  // the taker's byte order or pointer width, which the header records. Both
  // are flipped here; a host-order type would be refused (test_image.cpp).
  for (int field : {0, 1}) {
    ImgWorld src;
    register_all(src.w.heap);
    GRHEAP_HostInstance * inst = nullptr;
    ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostPlain, &kCoded, 0x01020304u, &inst),
        GRHEAP_OK);
    src.s.words[0] = ref(inst);
    const unsigned char want[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::memcpy(grheap_host_instance_bytes(inst), want, 8);
    GRHEAP_Image * image = nullptr;
    ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
    size_t size = 0;
    const auto * taken = static_cast<const unsigned char *>(grheap_image_bytes(image, &size));
    std::vector<unsigned char> b(taken, taken + size);
    grheap_image_release(image);
    // The header follows the prefix: flags first, then the pointer width.
    const size_t producer = b[12];
    unsigned char * header = b.data() + 14 + producer + b[13 + producer];
    if (field == 0) {
      header[0] ^= 1u;
    } else {
      header[8] = static_cast<unsigned char>(12u - sizeof(void *));
    }
    GRHEAP_Image * read = nullptr;
    ASSERT_EQ(grheap_image_from_bytes(b.data(), b.size(), nullptr, &read, nullptr), GRHEAP_OK);
    ImgWorld dst;
    register_all(dst.w.heap);
    GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, nullptr);
    ASSERT_EQ(grheap_image_instantiate(dst.w.heap, read, &env), GRHEAP_OK) << field;
    auto * copy = reinterpret_cast<GRHEAP_HostInstance *>(
        static_cast<uintptr_t>(dst.s.words[0] & ~UINT64_C(3)));
    ASSERT_TRUE(grheap_contains(dst.w.heap, copy));
    EXPECT_EQ(copy->type, &kCoded);
    EXPECT_EQ(copy->engine_word, 0x01020304u);
    EXPECT_EQ(std::memcmp(grheap_host_instance_bytes(copy), want, 8), 0);
    grheap_image_release(read);
  }
}

TEST(HostInstance, AnAddressPlantedWhereAnImagedInstanceKeepsItsTypeIsNeverTrusted) {
  // The type pointer's bytes are padding in an instance's layout, so a
  // restore zeroes them whatever the image holds. Here an image holds the
  // address of a real host type with a finalizer there, and the restore is
  // refused (the destination never registered the type) before its hook sets
  // the type: the removed instance must not be finalized through the planted
  // pointer.
  ImgWorld src;
  ASSERT_EQ(grheap_host_type_register(src.w.heap, &kCodedFinal), GRHEAP_OK);
  GRHEAP_HostInstance * inst = nullptr;
  ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostFinal, &kCodedFinal, 0, &inst), GRHEAP_OK);
  src.s.words[0] = ref(inst);
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
  size_t size = 0;
  const auto * taken = static_cast<const unsigned char *>(grheap_image_bytes(image, &size));
  std::vector<unsigned char> b(taken, taken + size);
  grheap_image_release(image);
  auto field = [&](size_t index) {
    const size_t producer = b[12];
    const unsigned char * h = b.data() + 14 + producer + b[13 + producer] + 8 * index;
    uint64_t v = 0;
    for (size_t i = 0; i < 8; i++) {
      v |= static_cast<uint64_t>(h[i]) << (8 * i);
    }
    return v;
  };
  const size_t objects = field(9), data = field(15);
  uint64_t payload = 0;
  for (size_t i = 0; i < 8; i++) {
    payload |= static_cast<uint64_t>(b[objects + 16 + i]) << (8 * i);
  }
  const GRCORE_HostType * planted = &kCodedFinal;
  unsigned char * where = b.data() + data + payload + offsetof(GRHEAP_HostInstance, type);
  for (size_t i = 0; i < sizeof planted; i++) {
    ASSERT_EQ(where[i], 0u) << "the take wrote no address";
  }
  std::memcpy(where, &planted, sizeof planted);
  GRHEAP_Image * read = nullptr;
  ASSERT_EQ(grheap_image_from_bytes(b.data(), b.size(), nullptr, &read, nullptr), GRHEAP_OK);
  const int before = finals().calls;
  {
    ImgWorld dst;
    GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, nullptr);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, read, &env), GRHEAP_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().live_objects, 0u);
  }
  EXPECT_EQ(finals().calls, before) << "a finalizer ran through an address the image planted";
  grheap_image_release(read);
}

TEST(HostInstance, AnImageIsRefusedForBytesWithoutEncodeAndAnUnregisteredOrChangedType) {
  {
    ImgWorld src;
    register_all(src.w.heap);
    GRHEAP_HostInstance * inst = nullptr;
    ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostPlain, &kPoint, 0, &inst), GRHEAP_OK);
    src.s.words[0] = ref(inst);
    GRHEAP_Image * image = nullptr;
    EXPECT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "24 raw bytes and no encode";
  }
  ImgWorld src;
  register_all(src.w.heap);
  GRHEAP_HostInstance * inst = nullptr;
  ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostPlain, &kCoded, 0, &inst), GRHEAP_OK);
  src.s.words[0] = ref(inst);
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, nullptr);
  {
    ImgWorld dst;  // nothing registered
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_ERR_INVALID);
  }
  {
    ImgWorld dst;  // "coded" version 1 registered with another byte count
    GRCORE_HostType changed = kCoded;
    changed.byte_count = 16;
    ASSERT_EQ(grheap_host_type_register(dst.w.heap, &changed), GRHEAP_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_ERR_INVALID);
  }
  {
    ImgWorld dst;  // the same type: accepted, as a control
    register_all(dst.w.heap);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_OK);
  }
  grheap_image_release(image);
}

TEST(HostInstance, AnImageIsRefusedWhereTheSameCountsMakeADifferentSlotWeak) {
  ImgWorld src;
  ASSERT_EQ(grheap_host_type_register(src.w.heap, &kPairWeak0), GRHEAP_OK);
  GRHEAP_HostInstance * inst = nullptr;
  ASSERT_EQ(grheap_host_instance_alloc(src.w.heap, &kHostWeak, &kPairWeak0, 0, &inst), GRHEAP_OK);
  src.s.words[0] = ref(inst);
  GRHEAP_Image * image = nullptr;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve, nullptr);
  {
    ImgWorld dst;  // slot 1 weak where the image's slot 0 was: the slots would swap meaning
    ASSERT_EQ(grheap_host_type_register(dst.w.heap, &kPairWeak1), GRHEAP_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_ERR_INVALID);
  }
  {
    ImgWorld dst;  // control
    ASSERT_EQ(grheap_host_type_register(dst.w.heap, &kPairWeak0), GRHEAP_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_OK);
  }
  grheap_image_release(image);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
