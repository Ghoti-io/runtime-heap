/**
 * @file
 *
 * Heap images (image.h): taking one from the objects a context's roots reach,
 * instantiating it into a fresh heap, and the heap key's snapshot hooks.
 *
 * The roots are a root source the test owns (a box of words), because a heap
 * with a registered C root refuses to be imaged and an engine's frames are not
 * here. Objects are compared by identity numbers the test stored in them, and
 * the comparison itself is shown to fail on a planted difference.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/snapshot.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>

namespace {

/* ---- the roots a test owns ---------------------------------------------- */

struct RootBox {
  std::vector<uint64_t> words;
};

void box_enumerate(
    GRCORE_Context *, void * value, const GRCORE_RootVisitor * visitor) {
  auto * box = static_cast<RootBox *>(value);
  if (visitor->slot != nullptr) {
    for (uint64_t & w : box->words) {
      visitor->slot(visitor->user, &w);
    }
  }
}
const GRCORE_RootSource kBoxSource = GRCORE_ROOT_SOURCE_INIT("box", box_enumerate);

/* A source with a conservative range, for the refusal. */
struct RangeBox {
  uint64_t cell = 0;
  bool empty = false;
};
void range_enumerate(
    GRCORE_Context *, void * value, const GRCORE_RootVisitor * visitor) {
  auto * r = static_cast<RangeBox *>(value);
  if (visitor->range != nullptr) {
    uint64_t lo = reinterpret_cast<uint64_t>(&r->cell);
    GRCORE_ConservativeRange range = {lo, r->empty ? lo : lo + 8, UINT64_MAX, 0, 0};
    visitor->range(visitor->user, &range);
  }
}
const GRCORE_RootSource kRangeSource = GRCORE_ROOT_SOURCE_INIT("range", range_enumerate);

/* ---- types with host pointers --------------------------------------------- */

/* A label table: the host's names for things, which an object may point at. */
struct Labels {
  std::vector<const char *> names;
};
const char * const kA[] = {"red", "green", "blue"};
const char * const kB[] = {"blue", "red", "green"};

struct Named {
  void * next;
  const char * label; // a host pointer into a Labels table
  uint64_t n;
};
void named_trace(GRHEAP_Tracer * t, void * payload) {
  grheap_trace_slot(t, &static_cast<Named *>(payload)->next);
}
GRHEAP_Result named_snapshot(
    GRCORE_Context *, void * payload, GRHEAP_ImageWriter * w) {
  auto * n = static_cast<Named *>(payload);
  GRHEAP_Result r = grheap_image_writer_string(w, n->label);
  n->label = nullptr;
  return r;
}
GRHEAP_Result named_restore(
    GRCORE_Context *, void * payload, GRHEAP_ImageReader * r, void * user) {
  const char * text;
  GRHEAP_Result res = grheap_image_reader_string(r, &text, nullptr);
  if (res != GRHEAP_OK) {
    return res;
  }
  auto * n = static_cast<Named *>(payload);
  if (*text == '\0') {
    return GRHEAP_OK;
  }
  for (const char * name : static_cast<Labels *>(user)->names) {
    if (std::strcmp(name, text) == 0) {
      n->label = name;
      return GRHEAP_OK;
    }
  }
  return GRHEAP_ERR_INVALID; // a label the destination does not have
}
uint64_t g_named_destroyed = 0;
void named_destroy(void *) { g_named_destroyed++; }
const GRHEAP_Type kNamed = GRHEAP_TYPE_INIT("named", sizeof(Named), named_trace, named_destroy,
    nullptr, named_snapshot, named_restore);
/* The same layout with no hooks: the type that forgot, a control. */
const GRHEAP_Type kNamedForgot = GRHEAP_TYPE_INIT("named-forgot", sizeof(Named), named_trace,
    nullptr, nullptr, nullptr, nullptr);

/* A type whose restore refuses payloads with n == 3. */
GRHEAP_Result flaky_restore(
    GRCORE_Context *, void * payload, GRHEAP_ImageReader *, void *) {
  return static_cast<Named *>(payload)->n == 3 ? GRHEAP_ERR_INVALID : GRHEAP_OK;
}
GRHEAP_Result flaky_snapshot(GRCORE_Context *, void *, GRHEAP_ImageWriter * w) {
  return grheap_image_writer_string(w, "x");
}
/* What a destroy hook finds in a payload during a failed restore: the pointers
 * `snapshot` cleared, which are cleared until a `restore` stores a resolved
 * one (type.h). It must be able to take that, not only a restored payload. */
std::vector<const char *> g_flaky_seen;
void flaky_destroy(void * payload) {
  g_flaky_seen.push_back(static_cast<Named *>(payload)->label);
  g_named_destroyed++;
}
const GRHEAP_Type kFlaky = GRHEAP_TYPE_INIT("flaky", sizeof(Named), named_trace, flaky_destroy,
    nullptr, flaky_snapshot, flaky_restore);

/* A type whose restore reads past what its snapshot wrote. */
GRHEAP_Result g_reader_seen[3];
GRHEAP_Result reader_snapshot(GRCORE_Context *, void *, GRHEAP_ImageWriter * w) {
  return grheap_image_writer_write(w, "ab", 2); // no terminator
}
GRHEAP_Result reader_restore(
    GRCORE_Context *, void *, GRHEAP_ImageReader * r, void *) {
  const char * text = nullptr;
  g_reader_seen[0] = grheap_image_reader_string(r, &text, nullptr);
  char buf[8];
  g_reader_seen[1] = grheap_image_reader_read(r, buf, sizeof buf);
  g_reader_seen[2] = grheap_image_reader_read(r, buf, 1);
  return g_reader_seen[0];
}
const GRHEAP_Type kReader = GRHEAP_TYPE_INIT("reader", sizeof(Named), named_trace, nullptr,
    nullptr, reader_snapshot, reader_restore);

/* A type that reports a slot outside its payload. */
uint64_t g_outside = 0;
void outside_trace(GRHEAP_Tracer * t, void *) {
  grheap_trace_word(t, &g_outside);
}
const GRHEAP_Type kOutside = GRHEAP_TYPE_INIT("outside", 16, outside_trace, nullptr, nullptr,
    nullptr, nullptr);

/* A weak cell. */
struct WCell {
  void * target;
};
const GRHEAP_WeakSpec kWCellSpec = {
    GRHEAP_WEAK_CELL, offsetof(WCell, target), 0, 0, false, nullptr};
const GRHEAP_Type kWCell = GRHEAP_TYPE_INIT("wcell", sizeof(WCell), nullptr, nullptr, &kWCellSpec,
    nullptr, nullptr);

/* Two types with one name. */
const GRHEAP_Type kTwinOne = GRHEAP_TYPE_INIT("twin", 16, nullptr, nullptr, nullptr, nullptr, nullptr);
const GRHEAP_Type kTwinTwo = GRHEAP_TYPE_INIT("twin", 24, nullptr, nullptr, nullptr, nullptr, nullptr);
const GRHEAP_Type kNameless = GRHEAP_TYPE_INIT(nullptr, 16, nullptr, nullptr, nullptr, nullptr, nullptr);

/* ---- laid-out types (RH-8) ------------------------------------------------ */

/* A node with a layout: its two raw slots are integer fields of a pointer's
 * width and its id one of eight bytes, which on both word sizes covers the
 * struct exactly (i386 aligns the id to four). */
const GRHEAP_LayoutField kNodeFields[] = {
    {offsetof(Node, a), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, b), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, id), 8, GRHEAP_FIELD_UINT}};
const GRHEAP_Layout kNodeLayout = {sizeof(Node), kNodeFields, 3, 0, nullptr, 0};
const GRHEAP_Type kLaidNode = GRHEAP_TYPE_INIT_ALL("laid-node", sizeof(Node), node_trace, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &kNodeLayout);
/* The same name laid out another way (the id as two halves), as another build
 * of the type's library might have it. */
const GRHEAP_LayoutField kNodeSplitFields[] = {
    {offsetof(Node, a), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, b), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, id), 4, GRHEAP_FIELD_UINT},
    {offsetof(Node, id) + 4, 4, GRHEAP_FIELD_UINT}};
const GRHEAP_Layout kNodeSplitLayout = {sizeof(Node), kNodeSplitFields, 4, 0, nullptr, 0};
const GRHEAP_Type kLaidNodeSplit = GRHEAP_TYPE_INIT_ALL("laid-node", sizeof(Node), node_trace,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &kNodeSplitLayout);
/* The same name with the same offsets, the id as bytes rather than an
 * integer: equal positions are not an equal layout. */
const GRHEAP_LayoutField kNodeBytesFields[] = {
    {offsetof(Node, a), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, b), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, id), 8, GRHEAP_FIELD_BYTES}};
const GRHEAP_Layout kNodeBytesLayout = {sizeof(Node), kNodeBytesFields, 3, 0, nullptr, 0};
const GRHEAP_Type kLaidNodeBytes = GRHEAP_TYPE_INIT_ALL("laid-node", sizeof(Node), node_trace,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &kNodeBytesLayout);
/* The same name with no layout. */
const GRHEAP_Type kLaidNodeBare = GRHEAP_TYPE_INIT("laid-node", sizeof(Node), node_trace,
    nullptr, nullptr, nullptr, nullptr);

/* A payload holding a length that its restore hook must check (the planted
 * trusted length): the heap knows where the bytes are, not what they mean. */
struct Counted {
  uint32_t length;
  uint32_t pad;
  unsigned char bytes[16];
};
const GRHEAP_LayoutField kCountedFields[] = {{0, 4, GRHEAP_FIELD_UINT},
    {4, 4, GRHEAP_FIELD_PAD}, {8, 16, GRHEAP_FIELD_BYTES}};
const GRHEAP_Layout kCountedLayout = {sizeof(Counted), kCountedFields, 3, 0, nullptr, 0};
GRHEAP_Result counted_restore(GRCORE_Context *, void * payload, GRHEAP_ImageReader *, void *) {
  return static_cast<Counted *>(payload)->length <= sizeof(Counted::bytes) ? GRHEAP_OK
                                                                         : GRHEAP_ERR_INVALID;
}
const GRHEAP_Type kCounted = GRHEAP_TYPE_INIT_ALL("counted", sizeof(Counted), nullptr, nullptr,
    nullptr, nullptr, counted_restore, nullptr, nullptr, nullptr, &kCountedLayout);

/* A string: a head, then 16-bit units, allocated with grheap_alloc_sized. */
struct Str {
  uint32_t count;
  uint16_t flags;
  uint16_t pad;
};
const GRHEAP_LayoutField kStrHead[] = {
    {0, 4, GRHEAP_FIELD_UINT}, {4, 2, GRHEAP_FIELD_UINT}, {6, 2, GRHEAP_FIELD_PAD}};
const GRHEAP_LayoutField kStrUnit[] = {{0, 2, GRHEAP_FIELD_UINT}};
const GRHEAP_Layout kStrLayout = {sizeof(Str), kStrHead, 3, 2, kStrUnit, 1};
const GRHEAP_Type kStr = GRHEAP_TYPE_INIT_ALL("str", sizeof(Str), nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, &kStrLayout);

/* A laid-out type whose layout calls its traced slot bytes. */
const GRHEAP_LayoutField kSlotAsBytesFields[] = {
    {offsetof(Node, a), sizeof(void *), GRHEAP_FIELD_BYTES},
    {offsetof(Node, b), sizeof(void *), GRHEAP_FIELD_UINT},
    {offsetof(Node, id), 8, GRHEAP_FIELD_UINT}};
const GRHEAP_Layout kSlotAsBytesLayout = {sizeof(Node), kSlotAsBytesFields, 3, 0, nullptr, 0};
const GRHEAP_Type kSlotAsBytes = GRHEAP_TYPE_INIT_ALL("slot-as-bytes", sizeof(Node), node_trace,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &kSlotAsBytesLayout);
/* A weak cell whose layout calls its weak slot bytes. */
const GRHEAP_LayoutField kWeakAsBytesFields[] = {{0, sizeof(void *), GRHEAP_FIELD_BYTES}};
const GRHEAP_Layout kWeakAsBytesLayout = {sizeof(WCell), kWeakAsBytesFields, 1, 0, nullptr, 0};
const GRHEAP_Type kWeakAsBytes = GRHEAP_TYPE_INIT_ALL("weak-as-bytes", sizeof(WCell), nullptr,
    nullptr, &kWCellSpec, nullptr, nullptr, nullptr, nullptr, nullptr, &kWeakAsBytesLayout);
/* A laid-out type with a fixed size its layout does not describe. */
const GRHEAP_Type kTooBig = GRHEAP_TYPE_INIT_ALL("too-big", sizeof(Node) + 8, node_trace,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &kNodeLayout);
/* A laid-out type that keeps an address in bytes nobody reports: the control
 * for the address scan. */
const GRHEAP_LayoutField kLeakyFields[] = {{0, 8, GRHEAP_FIELD_BYTES}};
const GRHEAP_Layout kLeakyLayout = {8, kLeakyFields, 1, 0, nullptr, 0};
const GRHEAP_Type kLeaky = GRHEAP_TYPE_INIT_ALL("leaky", 8, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, &kLeakyLayout);

const GRHEAP_Type * const kKnown[] = {&kNode, &kPlainNode, &kLeaf, &kNamed,
    &kNamedForgot, &kFlaky, &kWCell, &kOutside, &kLaidNode, &kCounted, &kStr, &kLeaky};

const GRHEAP_Type * resolve_known(void *, const char * name) {
  for (const GRHEAP_Type * t : kKnown) {
    if (std::strcmp(t->name, name) == 0) {
      return t;
    }
  }
  return nullptr;
}

const GRHEAP_Type * resolve_nothing(void *, const char *) { return nullptr; }

/* ---- a world with a box of roots -------------------------------------------- */

struct ImgWorld {
  RootBox box;
  HeapWorld w;
  // Relocation is off in these worlds: the tests keep the nodes they build in C
  // variables. (test_relocate.cpp runs an image through relocating heaps.)
  explicit ImgWorld(size_t slots, const WorldConfig & config = WorldConfig())
      : w(unmoved(config)) {
    box.words.assign(slots, 0);
    EXPECT_EQ(grcore_context_add_root_source(w.ctx, &kBoxSource, &box), GRCORE_OK);
  }
  void set(size_t i, const void * p) { box.words[i] = addr(p); }
};

struct Taken {
  GRHEAP_Image * image = nullptr;
  ~Taken() { grheap_image_release(image); }
};

GRHEAP_RestoreEnv env_with(void * user = nullptr) {
  GRHEAP_RestoreEnv e = GRHEAP_RESTORE_ENV_INIT(nullptr, nullptr);
  e.resolve = resolve_known;
  e.user = user;
  return e;
}

/* Whether the bytes hold the word anywhere: as eight bytes, and, for a value
 * a pointer can hold, also as a pointer-wide one (a raw pointer slot is four
 * bytes on a 32-bit target). */
bool holds_word(const void * bytes, size_t size, uint64_t word) {
  const unsigned char * p = static_cast<const unsigned char *>(bytes);
  for (size_t i = 0; i + 8 <= size; i++) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    if (w == word) {
      return true;
    }
  }
  if (sizeof(void *) < 8 && word <= UINTPTR_MAX) {
    for (size_t i = 0; i + sizeof(uintptr_t) <= size; i++) {
      uintptr_t w;
      std::memcpy(&w, p + i, sizeof w);
      if (w == static_cast<uintptr_t>(word)) {
        return true;
      }
    }
  }
  return false;
}

/* Reading the image format (image.c's comment): little-endian fields, decoded
 * here byte by byte so the test does not share the code it checks. */
uint64_t le(const unsigned char * p, size_t width) {
  uint64_t v = 0;
  for (size_t i = 0; i < width; i++) {
    v |= static_cast<uint64_t>(p[i]) << (8u * i);
  }
  return v;
}
void put_le(unsigned char * p, uint64_t v, size_t width) {
  for (size_t i = 0; i < width; i++) {
    p[i] = static_cast<unsigned char>(v >> (8u * i));
  }
}
/* Where the header starts: past the magic, kind, version, producer and
 * identity. */
size_t prefix_end(const unsigned char * b) {
  size_t producer = b[12];
  size_t identity = b[13 + producer];
  return 14 + producer + identity;
}
enum HeaderField {
  kFlags, kPointerBytes, kNextId, kObjects, kTypes, kRoots, kSlots, kCodecs, kTypesOff,
  kObjectsOff, kSlotsOff, kCodecsOff, kRootsOff, kStringsOff, kLayoutsOff, kDataOff,
  kExtraOff, kTotal
};
uint64_t header(const unsigned char * b, HeaderField f) {
  return le(b + prefix_end(b) + 8u * f, 8);
}
void set_header(unsigned char * b, HeaderField f, uint64_t v) {
  put_le(b + prefix_end(b) + 8u * f, v, 8);
}
/* Object i's payload in the image. */
const unsigned char * image_payload(const unsigned char * b, size_t i) {
  return b + header(b, kDataOff) + le(b + header(b, kObjectsOff) + 64u * i + 16u, 8);
}

/* The graph a test builds, as a model: nodes numbered by their `id`. */
struct Model {
  std::vector<int> a, b;     // edge targets, -1 for none
  std::vector<int> root_of;  // for each root word, a node or -1
  std::vector<bool> reach() const {
    std::vector<bool> seen(a.size(), false);
    std::vector<int> stack;
    auto push = [&](int i) {
      if (i >= 0 && !seen[static_cast<size_t>(i)]) {
        seen[static_cast<size_t>(i)] = true;
        stack.push_back(i);
      }
    };
    for (int r : root_of) {
      push(r);
    }
    while (!stack.empty()) {
      int i = stack.back();
      stack.pop_back();
      push(a[static_cast<size_t>(i)]);
      push(b[static_cast<size_t>(i)]);
    }
    return seen;
  }
};

/* Builds `n` nodes on `w` (each rooted in its own word as it is made, so a
 * torture heap keeps it), writes edges through the barrier, then roots
 * exactly the model's roots and drops the rest. Slots 0..n-1 of the box hold
 * the nodes while building; afterwards the box holds `model.root_of`. */
void build(ImgWorld & w, Model & m, uint64_t seed, int n, int roots,
    const GRHEAP_Type * type = &kPlainNode) {
  uint64_t s = seed * 0x9E3779B97F4A7C15ull + 1;
  auto next = [&]() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return (s * 0x2545F4914F6CDD1Dull) >> 11;
  };
  w.box.words.assign(static_cast<size_t>(n > roots ? n : roots), 0);
  m.a.assign(static_cast<size_t>(n), -1);
  m.b.assign(static_cast<size_t>(n), -1);
  std::vector<Node *> nodes;
  for (int i = 0; i < n; i++) {
    Node * node = new_node(w.w.heap, static_cast<uint64_t>(i), type);
    w.set(static_cast<size_t>(i), node);
    nodes.push_back(node);
  }
  for (int i = 0; i < n; i++) {
    if (next() % 4 != 0) {
      int t = static_cast<int>(next() % static_cast<uint64_t>(n));
      m.a[static_cast<size_t>(i)] = t;
      ASSERT_EQ(grheap_store(w.w.heap, nodes[static_cast<size_t>(i)],
                    &nodes[static_cast<size_t>(i)]->a, nodes[static_cast<size_t>(t)]),
          GRHEAP_OK);
    }
    if (next() % 3 != 0) {
      int t = static_cast<int>(next() % static_cast<uint64_t>(n));
      m.b[static_cast<size_t>(i)] = t;
      ASSERT_EQ(grheap_store(w.w.heap, nodes[static_cast<size_t>(i)],
                    &nodes[static_cast<size_t>(i)]->b, nodes[static_cast<size_t>(t)]),
          GRHEAP_OK);
    }
  }
  m.root_of.assign(w.box.words.size(), -1);
  for (int r = 0; r < roots; r++) {
    m.root_of[static_cast<size_t>(r)] = static_cast<int>(next() % static_cast<uint64_t>(n));
  }
  for (size_t i = 0; i < w.box.words.size(); i++) {
    w.box.words[i] = m.root_of[i] < 0 ? 0 : addr(nodes[static_cast<size_t>(m.root_of[i])]);
  }
}

/* Compares what `w` holds with the model: every root word names the model's
 * node, every reachable node has the model's edges and `id`, and exactly the
 * reachable nodes are there. Returns an empty string, or what differs. */
std::string compare(ImgWorld & w, const Model & m, bool collect_first) {
  if (collect_first) {
    EXPECT_EQ(grheap_collect(w.w.heap), GRHEAP_OK);
  }
  std::map<const Node *, int> ids;
  std::vector<const Node *> stack;
  if (w.box.words.size() != m.root_of.size()) {
    return "root count";
  }
  for (size_t i = 0; i < w.box.words.size(); i++) {
    const Node * n = reinterpret_cast<const Node *>(w.box.words[i]);
    if ((n == nullptr) != (m.root_of[i] < 0)) {
      return "root " + std::to_string(i) + " null-ness";
    }
    if (n != nullptr) {
      if (!grheap_contains(w.w.heap, n)) {
        return "root " + std::to_string(i) + " is not an object";
      }
      if (static_cast<int>(n->id) != m.root_of[i]) {
        return "root " + std::to_string(i) + " names the wrong node";
      }
      if (ids.emplace(n, static_cast<int>(n->id)).second) {
        stack.push_back(n);
      }
    }
  }
  while (!stack.empty()) {
    const Node * n = stack.back();
    stack.pop_back();
    size_t id = static_cast<size_t>(n->id);
    const void * edges[2] = {n->a, n->b};
    const int want[2] = {m.a[id], m.b[id]};
    for (int k = 0; k < 2; k++) {
      const Node * t = static_cast<const Node *>(edges[k]);
      if ((t == nullptr) != (want[k] < 0)) {
        return "node " + std::to_string(id) + " edge " + std::to_string(k) + " null-ness";
      }
      if (t == nullptr) {
        continue;
      }
      if (!grheap_contains(w.w.heap, t)) {
        return "node " + std::to_string(id) + " edge is not an object";
      }
      if (static_cast<int>(t->id) != want[k]) {
        return "node " + std::to_string(id) + " edge " + std::to_string(k) +
            " goes to the wrong node";
      }
      if (ids.emplace(t, static_cast<int>(t->id)).second) {
        stack.push_back(t);
      }
    }
  }
  std::vector<bool> r = m.reach();
  size_t reachable = 0;
  for (bool b : r) {
    reachable += b;
  }
  if (ids.size() != reachable) {
    return "reachable count " + std::to_string(ids.size()) + " != " +
        std::to_string(reachable);
  }
  for (size_t i = 0; i < r.size(); i++) {
    bool found = false;
    for (auto & p : ids) {
      found = found || static_cast<size_t>(p.second) == i;
    }
    if (found != static_cast<bool>(r[i])) {
      return "node " + std::to_string(i) + " presence";
    }
  }
  return "";
}

class ImageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    destroyed_log().clear();
    g_named_destroyed = 0;
  }
};

size_t reach_count(const Model & m) {
  size_t n = 0;
  for (bool b : m.reach()) {
    n += b;
  }
  return n;
}

/* A type with no payload that reports the address its trace hook is given. */
const void * g_empty_payload_seen = reinterpret_cast<const void *>(1);
void empty_trace(GRHEAP_Tracer *, void * payload) { g_empty_payload_seen = payload; }
const GRHEAP_Type kEmptyObject = GRHEAP_TYPE_INIT("empty-object", 0, empty_trace, nullptr, nullptr, nullptr, nullptr);

} // namespace

/* ---- round trips ------------------------------------------------------------- */

TEST_F(ImageTest, AnObjectOfNoSizeFirstInAnImageStillGetsAPayloadAddressForItsHooks) {
  // Nothing was copied before it, so the image's data buffer was empty and had
  // no storage: the walk of the copy was handed NULL, and memcpy and memset
  // were called with it.
  ImgWorld src(1);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kEmptyObject, &p), GRHEAP_OK);
  src.set(0, p);
  g_empty_payload_seen = nullptr;
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(t.image), 1u);
  EXPECT_NE(g_empty_payload_seen, nullptr) << "the trace hook was given no payload address";
}

TEST_F(ImageTest, AGraphWithCyclesSharingAndNullsRoundTripsToTheSameShape) {
  ImgWorld src(4);
  Node * a = new_node(src.w.heap, 0, &kPlainNode);
  src.set(0, a);
  Node * b = new_node(src.w.heap, 1, &kPlainNode);
  src.set(1, b);
  Node * c = new_node(src.w.heap, 2, &kPlainNode);
  src.set(2, c);
  grheap_store(src.w.heap, a, &a->a, b);
  grheap_store(src.w.heap, a, &a->b, c);
  grheap_store(src.w.heap, b, &b->a, a); // a cycle
  grheap_store(src.w.heap, b, &b->b, c); // c is shared
  src.box.words[1] = 0;                  // b only through a
  src.box.words[2] = 0;
  src.box.words[3] = addr(c);            // c also a root
  Model m;
  m.a = {1, 0, -1};
  m.b = {2, 2, -1};
  m.root_of = {0, -1, -1, 2};

  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(t.image), 3u);
  EXPECT_EQ(grheap_image_root_count(t.image), 4u);
  EXPECT_EQ(grheap_image_refcount(t.image), 1u);
  EXPECT_GT(grheap_image_size(t.image), 3u * 32u);

  ImgWorld dst(4);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  EXPECT_EQ(compare(dst, m, false), "");
  EXPECT_EQ(dst.w.stats().live_objects, 3u);
  for (uint64_t word : dst.box.words) {
    EXPECT_NE(word, src.box.words[0]) << "a fresh object, not the old address";
  }
  // The source is untouched, and the shape holds after a collection too.
  EXPECT_EQ(compare(src, m, true), "");
  EXPECT_EQ(compare(dst, m, true), "");
}

TEST_F(ImageTest, AnEmptyHeapAndAHeapOfOnlyPlainRootWordsRoundTrip) {
  ImgWorld src(3);
  src.box.words = {0, 0x11, 0x22}; // not pointers into the heap: plain words
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(t.image), 0u);
  EXPECT_EQ(grheap_image_root_count(t.image), 3u);
  ImgWorld dst(3);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  EXPECT_EQ(dst.box.words, (std::vector<uint64_t>{0, 0, 0})) << "a stale word is not carried";
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
}

TEST_F(ImageTest, AnImageHoldsNoAddressAndTheControlThatForgotItsHookDoes) {
  // The scan that proves "no address in an image", and the type it must catch.
  static const char * const label = "red";
  ImgWorld src(2);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kNamed, &p), GRHEAP_OK);
  src.set(0, p);
  auto * hooked = static_cast<Named *>(p);
  hooked->label = label;
  hooked->n = 7;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kNamedForgot, &p), GRHEAP_OK);
  src.set(1, p);
  auto * forgot = static_cast<Named *>(p);
  forgot->label = label;
  forgot->n = 8;
  hooked->next = forgot;

  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  size_t size;
  const void * bytes = grheap_image_bytes(t.image, &size);
  // The hooked object's pointer is gone; the forgetful one's is in the image.
  EXPECT_TRUE(holds_word(bytes, size, addr(label)))
      << "the control: a type with no hook leaves its host pointer in the image";
  // Taking the hooked object alone leaves none.
  ImgWorld only(1);
  ASSERT_EQ(grheap_alloc(only.w.heap, &kNamed, &p), GRHEAP_OK);
  only.set(0, p);
  static_cast<Named *>(p)->label = label;
  Taken t2;
  ASSERT_EQ(grheap_image_take(only.w.heap, nullptr, &t2.image), GRHEAP_OK);
  bytes = grheap_image_bytes(t2.image, &size);
  EXPECT_FALSE(holds_word(bytes, size, addr(label)));
  EXPECT_FALSE(holds_word(bytes, size, addr(p)));
  EXPECT_FALSE(holds_word(bytes, size, addr(&kNamed))) << "a type is its name";
  EXPECT_NE(std::string(static_cast<const char *>(bytes), size).find("named"),
      std::string::npos);
}

TEST_F(ImageTest, NoSourceAddressSurvivesInAnImageOfARandomGraph) {
  for (uint64_t seed = 1; seed <= 25; seed++) {
    ImgWorld src(1);
    Model m;
    build(src, m, seed, 40, 5);
    Taken t;
    ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
    size_t size;
    const void * bytes = grheap_image_bytes(t.image, &size);
    for (uint64_t word : src.box.words) {
      if (word != 0) {
        EXPECT_FALSE(holds_word(bytes, size, word)) << "seed " << seed;
      }
    }
    // Every object's address: walk the source graph.
    std::set<const Node *> seen;
    std::vector<const Node *> stack;
    for (uint64_t word : src.box.words) {
      if (word != 0) {
        stack.push_back(reinterpret_cast<const Node *>(word));
      }
    }
    while (!stack.empty()) {
      const Node * n = stack.back();
      stack.pop_back();
      if (!seen.insert(n).second) {
        continue;
      }
      EXPECT_FALSE(holds_word(bytes, size, addr(n))) << "seed " << seed;
      for (const void * e : {n->a, n->b}) {
        if (e != nullptr) {
          stack.push_back(static_cast<const Node *>(e));
        }
      }
    }
  }
}

TEST_F(ImageTest, ARandomisedGraphRoundTripsAgainstTheModelInEveryModePair) {
  struct Pair {
    GRHEAP_Mode from, to;
  };
  const Pair pairs[] = {{GRHEAP_MODE_COLLECTED, GRHEAP_MODE_COLLECTED},
      {GRHEAP_MODE_COLLECTED, GRHEAP_MODE_ARENA},
      {GRHEAP_MODE_ARENA, GRHEAP_MODE_COLLECTED},
      {GRHEAP_MODE_ARENA, GRHEAP_MODE_ARENA}};
  for (const Pair & pair : pairs) {
    for (uint64_t seed = 1; seed <= 60; seed++) {
      WorldConfig from, to;
      from.mode = pair.from;
      to.mode = pair.to;
      ImgWorld src(1, from);
      Model m;
      int n = 5 + static_cast<int>(seed % 60);
      build(src, m, seed, n, 1 + static_cast<int>(seed % 5));
      Taken t;
      ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
      // Unreachable nodes are not in the image: it holds exactly what a
      // collection would keep.
      ASSERT_EQ(grheap_image_object_count(t.image), reach_count(m)) << "seed " << seed;
      ImgWorld dst(src.box.words.size(), to);
      GRHEAP_RestoreEnv env = env_with();
      ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK)
          << "seed " << seed;
      ASSERT_EQ(compare(dst, m, pair.to == GRHEAP_MODE_COLLECTED), "") << "seed " << seed;
      ASSERT_EQ(compare(src, m, pair.from == GRHEAP_MODE_COLLECTED), "") << "seed " << seed;
      if (pair.to == GRHEAP_MODE_COLLECTED) {
        EXPECT_EQ(dst.w.stats().live_objects, reach_count(m)) << "seed " << seed;
      }
    }
  }
}

TEST_F(ImageTest, TheComparisonSeesAPlantedDifference) {
  // A control for `compare`: change one edge of the restored graph and the
  // comparison must say so, or every test above proves nothing.
  ImgWorld src(1);
  Model m;
  build(src, m, 7, 30, 3);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(src.box.words.size());
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  ASSERT_EQ(compare(dst, m, false), "");
  Node * root = nullptr;
  for (uint64_t word : dst.box.words) {
    if (word != 0) {
      root = reinterpret_cast<Node *>(word);
      break;
    }
  }
  ASSERT_NE(root, nullptr);
  void * other = root->a == root ? nullptr : static_cast<void *>(root);
  ASSERT_EQ(grheap_store(dst.w.heap, root, &root->a, other), GRHEAP_OK);
  EXPECT_NE(compare(dst, m, false), "") << "the planted edge went unnoticed";
}

/* ---- stable IDs ----------------------------------------------------------------- */

TEST_F(ImageTest, StableIdsSurviveAndLaterIdsDoNotCollide) {
  ImgWorld src(3);
  Node * a = new_node(src.w.heap, 0, &kPlainNode);
  src.set(0, a);
  Node * b = new_node(src.w.heap, 1, &kPlainNode);
  src.set(1, b);
  Node * dead = new_node(src.w.heap, 2, &kPlainNode);
  src.set(2, dead);
  uint64_t ida, idb, iddead;
  ASSERT_EQ(grheap_id_of(src.w.heap, a, &ida), GRHEAP_OK);
  ASSERT_EQ(grheap_id_of(src.w.heap, dead, &iddead), GRHEAP_OK);
  ASSERT_EQ(grheap_id_of(src.w.heap, b, &idb), GRHEAP_OK);
  src.box.words[2] = 0; // `dead` is unreachable, its id is in the heap still
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);

  ImgWorld dst(3);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  void * got;
  ASSERT_EQ(grheap_object_of_id(dst.w.heap, ida, &got), GRHEAP_OK);
  EXPECT_EQ(static_cast<Node *>(got)->id, 0u);
  ASSERT_EQ(grheap_object_of_id(dst.w.heap, idb, &got), GRHEAP_OK);
  EXPECT_EQ(static_cast<Node *>(got)->id, 1u);
  EXPECT_EQ(grheap_object_of_id(dst.w.heap, iddead, &got), GRHEAP_ERR_INVALID)
      << "an object that was not reachable has no id after the restore";
  // The identity hash is a function of the id, so it is the same.
  uint64_t h_src, h_dst;
  ASSERT_EQ(grheap_identity_hash(src.w.heap, a, &h_src), GRHEAP_OK);
  ASSERT_EQ(grheap_identity_hash(dst.w.heap, reinterpret_cast<void *>(dst.box.words[0]), &h_dst),
      GRHEAP_OK);
  EXPECT_EQ(h_src, h_dst);
  // The next id issued is above every id the source ever issued.
  Node * fresh = new_node(dst.w.heap, 9, &kPlainNode);
  dst.box.words[2] = addr(fresh);
  uint64_t idfresh;
  ASSERT_EQ(grheap_id_of(dst.w.heap, fresh, &idfresh), GRHEAP_OK);
  EXPECT_GT(idfresh, iddead);
  EXPECT_GT(idfresh, ida);
  EXPECT_GT(idfresh, idb);
  EXPECT_EQ(dst.w.stats().ids_live, 3u);
}

/* ---- the instruments over a restored heap ------------------------------------------ */

TEST_F(ImageTest, TortureAndBarrierVerifyPassOverARestoredHeap) {
  for (uint64_t seed = 1; seed <= 15; seed++) {
    ImgWorld src(1);
    Model m;
    build(src, m, seed, 8 + static_cast<int>(seed * 3), 4);
    Taken t;
    ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
    WorldConfig c;
    c.torture = 1;
    c.verify = GRHEAP_VERIFY_ABORT;
    ImgWorld dst(src.box.words.size(), c);
    GRHEAP_RestoreEnv env = env_with();
    ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
    uint64_t violations = 99;
    ASSERT_EQ(grheap_verify(dst.w.heap, &violations), GRHEAP_OK);
    EXPECT_EQ(violations, 0u) << "every restored slot is recorded as stored";
    // Collections at every allocation, with the restored objects the only
    // thing keeping each other alive.
    for (int i = 0; i < 20; i++) {
      void * junk;
      ASSERT_EQ(grheap_alloc(dst.w.heap, &kLeaf, &junk), GRHEAP_OK);
    }
    EXPECT_EQ(compare(dst, m, true), "") << "seed " << seed;
    EXPECT_EQ(dst.w.stats().live_objects, reach_count(m));
    EXPECT_GT(dst.w.stats().torture_collections, 0u);
    // A store through the barrier after the restore verifies too.
    for (uint64_t word : dst.box.words) {
      if (word != 0) {
        auto * n = reinterpret_cast<Node *>(word);
        ASSERT_EQ(grheap_store(dst.w.heap, n, &n->b, nullptr), GRHEAP_OK);
        break;
      }
    }
    ASSERT_EQ(grheap_verify(dst.w.heap, &violations), GRHEAP_OK);
    EXPECT_EQ(violations, 0u);
  }
}

TEST_F(ImageTest, BarrierVerifyWouldHaveFoundARestoreThatForgotTheShadow) {
  // The control for the test above: a slot written without the barrier shows
  // as a violation, so "0 violations" over a restored heap means something.
  ImgWorld src(1);
  Model m;
  build(src, m, 3, 10, 2);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  WorldConfig c;
  c.torture = 0;
  c.verify = GRHEAP_VERIFY_COUNT;
  ImgWorld dst(src.box.words.size(), c);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  Node * victim = nullptr;
  for (uint64_t word : dst.box.words) {
    if (word != 0) {
      victim = reinterpret_cast<Node *>(word);
      break;
    }
  }
  ASSERT_NE(victim, nullptr);
  victim->a = victim; // not through grheap_store
  uint64_t violations = 0;
  ASSERT_EQ(grheap_verify(dst.w.heap, &violations), GRHEAP_OK);
  EXPECT_GT(violations, 0u);
}

/* ---- host pointers, by name ------------------------------------------------------------ */

TEST_F(ImageTest, ATypesHooksNameAHostPointerAndTheDestinationResolvesItByName) {
  ImgWorld src(1);
  void * p = nullptr;
  Named * prev = nullptr;
  for (int i = 0; i < 6; i++) {
    ASSERT_EQ(grheap_alloc(src.w.heap, &kNamed, &p), GRHEAP_OK);
    auto * n = static_cast<Named *>(p);
    n->label = kA[i % 3];
    n->n = static_cast<uint64_t>(i);
    if (prev != nullptr) {
      ASSERT_EQ(grheap_store(src.w.heap, n, &n->next, prev), GRHEAP_OK);
    }
    prev = n;
    src.set(0, n);
  }
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);

  Labels dest_labels{{kB[0], kB[1], kB[2]}}; // a table in another order
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with(&dest_labels);
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  auto * n = reinterpret_cast<Named *>(dst.box.words[0]);
  for (int i = 5; i >= 0; i--) {
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->n, static_cast<uint64_t>(i));
    EXPECT_STREQ(n->label, kA[i % 3]) << "the same name";
    bool in_table = false;
    for (const char * name : kB) {
      in_table = in_table || n->label == name;
    }
    EXPECT_TRUE(in_table) << "and the destination's own pointer for it";
    n = static_cast<Named *>(n->next);
  }
  EXPECT_EQ(n, nullptr);
}

TEST_F(ImageTest, ANameThatDoesNotResolveRefusesTheRestoreAndLeavesTheHeapEmpty) {
  ImgWorld src(1);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kNamed, &p), GRHEAP_OK);
  src.set(0, p);
  static_cast<Named *>(p)->label = "purple";
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  Labels labels{{kA[0], kA[1], kA[2]}};
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with(&labels);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  EXPECT_EQ(dst.box.words[0], 0u);
  EXPECT_EQ(g_named_destroyed, 1u) << "the object the restore made is destroyed once";
  // Still a fresh heap: a good image goes in.
  ImgWorld other(1);
  ASSERT_EQ(grheap_alloc(other.w.heap, &kNamed, &p), GRHEAP_OK);
  other.set(0, p);
  static_cast<Named *>(p)->label = kA[1];
  Taken t2;
  ASSERT_EQ(grheap_image_take(other.w.heap, nullptr, &t2.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t2.image, &env), GRHEAP_OK);
}

TEST_F(ImageTest, ARestoreHookThatFailsPartWayRemovesEveryObjectTheRestoreMade) {
  ImgWorld src(1);
  void * p = nullptr;
  Named * prev = nullptr;
  for (int i = 0; i < 6; i++) {
    ASSERT_EQ(grheap_alloc(src.w.heap, &kFlaky, &p), GRHEAP_OK);
    auto * n = static_cast<Named *>(p);
    n->n = static_cast<uint64_t>(i);
    if (prev != nullptr) {
      ASSERT_EQ(grheap_store(src.w.heap, n, &n->next, prev), GRHEAP_OK);
    }
    prev = n;
    src.set(0, n);
  }
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with();
  g_named_destroyed = 0;
  g_flaky_seen.clear();
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  EXPECT_EQ(dst.w.stats().ids_live, 0u);
  EXPECT_EQ(g_named_destroyed, 6u) << "each object destroyed once, none twice";
  // Objects whose restore ran, objects whose restore never did (the failure
  // was at the fourth) and the one that failed are all destroyed holding what
  // the snapshot left: a cleared host pointer, never one from the image.
  ASSERT_EQ(g_flaky_seen.size(), 6u);
  for (const char * label : g_flaky_seen) {
    EXPECT_EQ(label, nullptr);
  }
  EXPECT_EQ(dst.box.words[0], 0u);
}

TEST_F(ImageTest, AReaderThatRunsPastTheBlobOrFindsNoTerminatorIsCorruptAndTheHeapStaysEmpty) {
  ImgWorld src(1);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kReader, &p), GRHEAP_OK);
  src.set(0, p);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT([](void *, const char * name) -> const GRHEAP_Type * {
                             return std::strcmp(name, "reader") == 0 ? &kReader
                                                                     : nullptr;
                           },
      nullptr);
  g_reader_seen[0] = g_reader_seen[1] = g_reader_seen[2] = GRHEAP_OK;
  EXPECT_NE(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  EXPECT_EQ(g_reader_seen[0], GRHEAP_ERR_CORRUPT); // no terminator
  EXPECT_EQ(g_reader_seen[1], GRHEAP_ERR_CORRUPT); // past the end, and stays failed
  EXPECT_EQ(g_reader_seen[2], GRHEAP_ERR_CORRUPT);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
}

TEST_F(ImageTest, AHookThatRefusesToSnapshotRefusesTheImageAndChangesNothing) {
  static const GRHEAP_Type refuses = GRHEAP_TYPE_INIT("refuses", sizeof(Named), nullptr, nullptr,
      nullptr,
      [](GRCORE_Context *, void *, GRHEAP_ImageWriter *) -> GRHEAP_Result {
        return GRHEAP_ERR_INVALID;
      },
      nullptr);
  ImgWorld src(1);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &refuses, &p), GRHEAP_OK);
  src.set(0, p);
  GRHEAP_Image * image = nullptr;
  EXPECT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_ERR_INVALID);
  EXPECT_EQ(image, nullptr);
  EXPECT_EQ(src.w.stats().live_objects, 1u);
  GRHEAP_ImageFailure f;
  ASSERT_EQ(grheap_image_failure(src.w.heap, &f), GRHEAP_OK);
  EXPECT_EQ(f.result, GRHEAP_ERR_INVALID);
  EXPECT_STREQ(f.type, "refuses");
  EXPECT_STREQ(f.reason, "a type's snapshot hook refused its object");
}

/* ---- refusing to take ---------------------------------------------------------------------- */

TEST_F(ImageTest, EverythingTheImageCannotCarryRefusesATakeAndChangesNothing) {
  GRHEAP_Image * image = nullptr;
  {
    ImgWorld w(1);
    void * slot = nullptr;
    ASSERT_EQ(grheap_root_add(w.w.heap, &slot), GRHEAP_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "a C root";
    ASSERT_EQ(grheap_root_remove(w.w.heap, &slot), GRHEAP_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_OK);
    grheap_image_release(image);
    image = nullptr;
  }
  {
    ImgWorld w(1);
    Node * n = new_node(w.w.heap, 1, &kPlainNode);
    w.set(0, n);
    GRHEAP_Handle * h;
    ASSERT_EQ(grheap_handle_create(w.w.heap, n, &h), GRHEAP_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID) << "a handle";
    ASSERT_EQ(grheap_handle_destroy(h), GRHEAP_OK);
    ASSERT_EQ(grheap_pin(w.w.heap, n), GRHEAP_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID) << "a pin";
    ASSERT_EQ(grheap_unpin(w.w.heap, n), GRHEAP_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_OK);
    grheap_image_release(image);
    image = nullptr;
  }
  {
    ImgWorld w(1);
    void * p;
    ASSERT_EQ(grheap_alloc(w.w.heap, &kWCell, &p), GRHEAP_OK);
    w.set(0, p);
    // A weak cell is carried (RH-7): the image holds it, with its slot cleared.
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_OK)
        << "a weak cell";
    EXPECT_EQ(grheap_image_object_count(image), 1u);
    grheap_image_release(image);
    image = nullptr;
  }
  {
    ImgWorld w(1);
    RangeBox range;
    ASSERT_EQ(grcore_context_add_root_source(w.w.ctx, &kRangeSource, &range), GRCORE_OK);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "a conservative range";
    range.empty = true;
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_OK)
        << "an empty range is no range";
    grheap_image_release(image);
    image = nullptr;
  }
  {
    ImgWorld w(1);
    void * p;
    ASSERT_EQ(grheap_alloc(w.w.heap, &kNameless, &p), GRHEAP_OK);
    w.set(0, p);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "a type with no name";
  }
  {
    ImgWorld w(2);
    void * p;
    ASSERT_EQ(grheap_alloc(w.w.heap, &kTwinOne, &p), GRHEAP_OK);
    w.set(0, p);
    ASSERT_EQ(grheap_alloc(w.w.heap, &kTwinTwo, &p), GRHEAP_OK);
    w.set(1, p);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "two types, one name";
  }
  {
    ImgWorld w(1);
    void * p;
    ASSERT_EQ(grheap_alloc(w.w.heap, &kOutside, &p), GRHEAP_OK);
    w.set(0, p);
    EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_ERR_INVALID)
        << "a slot outside the payload";
  }
  {
    ImgWorld w(1);
    GRHEAP_Result r = GRHEAP_OK;
    std::thread([&] { r = grheap_image_take(w.w.heap, nullptr, &image); }).join();
    EXPECT_EQ(r, GRHEAP_ERR_INVALID) << "not the owner";
  }
  EXPECT_EQ(image, nullptr);
  GRHEAP_Image * unused;
  EXPECT_EQ(grheap_image_take(nullptr, nullptr, &unused), GRHEAP_ERR_INVALID);
  ImgWorld w(1);
  EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, nullptr), GRHEAP_ERR_INVALID);
}

TEST_F(ImageTest, AStaleRootWordIsNotCarriedAndTheImageStillTakes) {
  ImgWorld w(2);
  Node * n = new_node(w.w.heap, 1, &kPlainNode);
  w.set(0, n);
  w.box.words[1] = addr(n) + 8; // an interior address: names no object
  Taken t;
  ASSERT_EQ(grheap_image_take(w.w.heap, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(t.image), 1u);
  ImgWorld dst(2);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  EXPECT_NE(dst.box.words[0], 0u);
  EXPECT_EQ(dst.box.words[1], 0u);
}

/* ---- refusing to instantiate ---------------------------------------------------------------- */

TEST_F(ImageTest, InstantiateIsRefusedIntoAHeapThatIsNotEmptyOrHasIds) {
  ImgWorld src(1);
  Node * n = new_node(src.w.heap, 1, &kPlainNode);
  src.set(0, n);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  GRHEAP_RestoreEnv env = env_with();
  {
    ImgWorld dst(1);
    Node * held = new_node(dst.w.heap, 5, &kPlainNode);
    dst.set(0, held);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().live_objects, 1u);
    EXPECT_EQ(dst.box.words[0], addr(held));
  }
  {
    ImgWorld dst(1);
    uint64_t id;
    Node * held = new_node(dst.w.heap, 5, &kPlainNode);
    dst.set(0, held);
    ASSERT_EQ(grheap_id_of(dst.w.heap, held, &id), GRHEAP_OK);
    dst.box.words[0] = 0;
    ASSERT_EQ(grheap_collect(dst.w.heap), GRHEAP_OK);
    EXPECT_EQ(dst.w.stats().live_objects, 0u);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID)
        << "ids were issued: the numbering is not fresh";
  }
}

TEST_F(ImageTest, ATypeTheDestinationDoesNotKnowAndABadArgumentRefuseTheRestore) {
  ImgWorld src(1);
  Node * n = new_node(src.w.heap, 1, &kPlainNode);
  src.set(0, n);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(1);
  GRHEAP_RestoreEnv none = GRHEAP_RESTORE_ENV_INIT(resolve_nothing, nullptr);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &none), GRHEAP_ERR_INVALID);
  GRHEAP_RestoreEnv unset = GRHEAP_RESTORE_ENV_INIT(nullptr, nullptr);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &unset), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, nullptr), GRHEAP_ERR_INVALID);
  GRHEAP_RestoreEnv env = env_with();
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, nullptr, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_instantiate(nullptr, t.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
}

TEST_F(ImageTest, ADestinationTypeWithAWeakSpecIsRefusedOnlyWhenItsSlotsDoNotFit) {
  ImgWorld src(1);
  Node * n = new_node(src.w.heap, 1, &kPlainNode);
  src.set(0, n);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(1);
  static const GRHEAP_Type weak_plain = GRHEAP_TYPE_INIT("plain", sizeof(WCell), nullptr, nullptr,
      &kWCellSpec, nullptr, nullptr);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT([](void *, const char *) -> const GRHEAP_Type * {
                             return &weak_plain;
                           },
      nullptr);
  // A weak spec whose slot fits the payload is accepted: the object is
  // restored as a weak one, which a collection then judges.
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK);
  ASSERT_EQ(grheap_collect(dst.w.heap), GRHEAP_OK);
  // The spec's slot lies outside this payload: refused, nothing made.
  ImgWorld dst2(1);
  static const GRHEAP_WeakSpec outside = {GRHEAP_WEAK_CELL, 4096, 0, 0, false, nullptr};
  static const GRHEAP_Type weak_outside = GRHEAP_TYPE_INIT("plain", sizeof(Node), nullptr,
      nullptr, &outside, nullptr, nullptr);
  GRHEAP_RestoreEnv env2 = GRHEAP_RESTORE_ENV_INIT([](void *, const char *) -> const GRHEAP_Type * {
                              return &weak_outside;
                            },
      nullptr);
  EXPECT_EQ(grheap_image_instantiate(dst2.w.heap, t.image, &env2), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst2.w.stats().live_objects, 0u);
}

TEST_F(ImageTest, ADifferentValueCodecIsRefusedBeforeAnythingChanges) {
  ImgWorld src(1);
  Node * n = new_node(src.w.heap, 1, &kPlainNode);
  src.set(0, n);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  WorldConfig c;
  c.codec_set = true;
  c.codec = {0xF, 0, ~UINT64_C(0xF), 0, 0}; // a tagged codec
  ImgWorld dst(1, c);
  GRHEAP_RestoreEnv env = env_with();
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
}

TEST_F(ImageTest, ADifferentRootLayoutIsRefusedAndTheObjectsAlreadyMadeAreRemoved) {
  ImgWorld src(3);
  Model m;
  build(src, m, 11, 12, 3);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  GRHEAP_RestoreEnv env = env_with();
  {
    ImgWorld dst(src.box.words.size() + 1); // one slot too many
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().live_objects, 0u) << "APPLY made objects; ABANDON removed them";
    EXPECT_EQ(dst.w.stats().ids_live, 0u);
    EXPECT_EQ(compare(dst, Model{{}, {}, std::vector<int>(dst.box.words.size(), -1)}, true), "");
  }
  {
    ImgWorld dst(src.box.words.size());
    RangeBox range;
    ASSERT_EQ(grcore_context_add_root_source(dst.w.ctx, &kRangeSource, &range), GRCORE_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID)
        << "a range at the destination that the source did not have";
    EXPECT_EQ(dst.w.stats().live_objects, 0u);
  }
  {
    ImgWorld dst(src.box.words.size());
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK)
        << "the right layout takes it";
    EXPECT_EQ(compare(dst, m, false), "");
  }
}

TEST_F(ImageTest, AnImageNeedsTheTypesRestoreHookWhenItCarriedExtraBytes) {
  ImgWorld src(1);
  void * p = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kNamed, &p), GRHEAP_OK);
  src.set(0, p);
  static_cast<Named *>(p)->label = "red";
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ImgWorld dst(1);
  // A destination whose "named" has no restore hook cannot take the extra bytes.
  static const GRHEAP_Type deaf = GRHEAP_TYPE_INIT("named", sizeof(Named), named_trace, nullptr,
      nullptr, nullptr, nullptr);
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT([](void *, const char *) -> const GRHEAP_Type * {
                             return &deaf;
                           },
      nullptr);
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
}

/* ---- budgets and allocation failure ---------------------------------------------------------- */

TEST_F(ImageTest, ADestinationBudgetSmallerThanTheImageFailsWithLimitAndLeavesItEmpty) {
  ImgWorld src(1);
  Model m;
  build(src, m, 5, 4000, 3);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  ASSERT_GT(grheap_image_object_count(t.image), 1500u) << "more than a block's worth";
  WorldConfig c;
  c.memory = 66000; // one 64 KiB block and a little, then nothing
  c.reserve = 0;
  ImgWorld dst(src.box.words.size(), c);
  GRHEAP_RestoreEnv env = env_with();
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_ERR_LIMIT);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  EXPECT_EQ(dst.box.words[0], 0u);
}

TEST_F(ImageTest, EveryAllocationFailureDuringTakeIsACleanErrorWithNothingLeaked) {
  ImgWorld src(1);
  Model m;
  build(src, m, 9, 25, 3);
  long total = 0;
  {
    TrackingAllocator probe;
    GRHEAP_Image * image = nullptr;
    ASSERT_EQ(grheap_image_take(src.w.heap, probe.get(), &image), GRHEAP_OK);
    grheap_image_release(image);
    total = probe.calls;
  }
  ASSERT_GT(total, 10);
  for (long n = 1; n <= total; n++) {
    TrackingAllocator mem;
    mem.fail_at = n;
    GRHEAP_Image * image = nullptr;
    EXPECT_EQ(grheap_image_take(src.w.heap, mem.get(), &image), GRHEAP_ERR_OOM)
        << "failing allocation " << n;
    EXPECT_EQ(image, nullptr);
    EXPECT_EQ(mem.live, 0) << "leak at allocation " << n;
  }
}

TEST_F(ImageTest, EveryAllocationFailureDuringInstantiateLeavesTheHeapEmptyAndLeaksNothing) {
  ImgWorld src(1);
  Model m;
  build(src, m, 13, 30, 3);
  uint64_t first_id = 0;
  ASSERT_EQ(grheap_id_of(src.w.heap, reinterpret_cast<void *>(src.box.words[0]),
                &first_id),
      GRHEAP_OK);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  GRHEAP_RestoreEnv env = env_with();
  long total = 0;
  {
    ImgWorld probe(src.box.words.size());
    long before = probe.w.allocator.calls;
    ASSERT_EQ(grheap_image_instantiate(probe.w.heap, t.image, &env), GRHEAP_OK);
    total = probe.w.allocator.calls - before;
  }
  ASSERT_GT(total, 3);
  for (long k = 1; k <= total; k++) {
    ImgWorld dst(src.box.words.size());
    dst.w.allocator.fail_at = dst.w.allocator.calls + k;
    GRHEAP_Result r = grheap_image_instantiate(dst.w.heap, t.image, &env);
    dst.w.allocator.fail_at = 0;
    if (r == GRHEAP_OK) {
      // Only an instrument's allocation may fail without failing the restore:
      // barrier-verify's shadow table degrades (the heap stops trusting it)
      // rather than refuse. The restore is then complete and correct.
      const char * verify = std::getenv("GRHEAP_VERIFY");
      EXPECT_TRUE(verify != nullptr && *verify != '\0') << "allocation " << k;
      EXPECT_EQ(compare(dst, m, false), "");
      continue;
    }
    EXPECT_TRUE(r == GRHEAP_ERR_OOM || r == GRHEAP_ERR_LIMIT) << "allocation " << k << ": " << r;
    EXPECT_EQ(dst.w.stats().live_objects, 0u) << "allocation " << k;
    EXPECT_EQ(dst.w.stats().ids_live, 0u);
    // Still fresh: the same restore now succeeds.
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, t.image, &env), GRHEAP_OK) << "allocation " << k;
    EXPECT_EQ(compare(dst, m, false), "");
  }
}

/* ---- the image object ------------------------------------------------------------------------- */

TEST_F(ImageTest, AnImageIsReferenceCountedOutlivesItsHeapAndRestoresManyTimes) {
  GRHEAP_Image * image = nullptr;
  Model m;
  {
    ImgWorld src(1);
    build(src, m, 21, 20, 3);
    ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
  }
  EXPECT_EQ(grheap_image_retain(image), image);
  EXPECT_EQ(grheap_image_refcount(image), 2u);
  grheap_image_release(image);
  GRHEAP_RestoreEnv env = env_with();
  for (int i = 0; i < 3; i++) {
    ImgWorld dst(m.root_of.size());
    ASSERT_EQ(grheap_image_instantiate(dst.w.heap, image, &env), GRHEAP_OK);
    EXPECT_EQ(compare(dst, m, true), "");
  }
  grheap_image_release(image);
  EXPECT_EQ(grheap_image_retain(nullptr), nullptr);
  grheap_image_release(nullptr);
  EXPECT_EQ(grheap_image_size(nullptr), 0u);
  EXPECT_EQ(grheap_image_object_count(nullptr), 0u);
  EXPECT_EQ(grheap_image_root_count(nullptr), 0u);
  EXPECT_EQ(grheap_image_bytes(nullptr, nullptr), nullptr);
}

TEST_F(ImageTest, OneImageRestoredConcurrentlyIntoHeapsOnManyThreads) {
  ImgWorld src(1);
  Model m;
  build(src, m, 33, 60, 4);
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  std::atomic<int> good{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; i++) {
    threads.emplace_back([&] {
      for (int round = 0; round < 20; round++) {
        grheap_image_retain(t.image);
        {
          ImgWorld dst(m.root_of.size());
          GRHEAP_RestoreEnv env = env_with();
          if (grheap_image_instantiate(dst.w.heap, t.image, &env) == GRHEAP_OK &&
              compare(dst, m, true).empty()) {
            good++;
          }
        }
        grheap_image_release(t.image);
      }
    });
  }
  for (auto & th : threads) {
    th.join();
  }
  EXPECT_EQ(good.load(), 8 * 20);
  EXPECT_EQ(grheap_image_refcount(t.image), 1u);
}

/* ---- the heap's key hooks, inside a context snapshot --------------------------------------------- */

/* A second key, registered after the heap's, whose APPLY allocates in the heap:
 * design.md says a restore does that. The heap's APPLY has made its objects by
 * then and holds them only in the restore's pending list until COMMIT writes
 * the roots, so a collection in between must keep them. */
struct AllocatingKey {
  GRHEAP_Heap * heap = nullptr;
  int allocated = 0;
};
GRCORE_Result alloc_key_snapshot(GRCORE_Context *, void *, GRCORE_SnapshotWriter * w) {
  return grcore_snapshot_writer_u64(w, 3);
}
GRCORE_Result alloc_key_restore(GRCORE_Context *, void * value,
    GRCORE_SnapshotReader * r, void *, GRCORE_RestoreMode mode) {
  uint64_t n = 0;
  GRCORE_Result res = grcore_snapshot_reader_u64(r, &n);
  if (res != GRCORE_OK || mode == GRCORE_RESTORE_CHECK) {
    return res;
  }
  auto * k = static_cast<AllocatingKey *>(value);
  for (uint64_t i = 0; i < n; i++) {
    void * p = nullptr;
    if (grheap_alloc(k->heap, &kEmptyObject, &p) != GRHEAP_OK) {
      return GRCORE_ERR_OOM;
    }
    k->allocated++;
  }
  return GRCORE_OK;
}
GRCORE_Result alloc_key_settle(GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
  return GRCORE_OK;
}
const GRCORE_Key kAllocatingKey = GRCORE_KEY_INIT("allocating-after-heap",
    GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE, nullptr, nullptr, alloc_key_snapshot,
    alloc_key_restore, alloc_key_settle, "test 1");

/* `trace` runs on a copy of the payload while an image is taken, and a payload
 * is 16-aligned in the heap: the copy is too, whatever came before it. */
uintptr_t g_copy_alignment_seen = 0;
void alignment_trace(GRHEAP_Tracer *, void * payload) {
  g_copy_alignment_seen |= reinterpret_cast<uintptr_t>(payload) % 16u;
}
const GRHEAP_Type kOddSized = GRHEAP_TYPE_INIT("odd-sized", 24, alignment_trace, nullptr, nullptr, nullptr, nullptr);

TEST_F(ImageTest, TheCopyATraceRunsOnWhileAnImageIsTakenIsSixteenAligned) {
  ImgWorld src(3);
  for (size_t i = 0; i < 3; i++) {  // 24-byte payloads: each starts 8 past a 16 boundary in a packed copy
    void * p = nullptr;
    ASSERT_EQ(grheap_alloc(src.w.heap, &kOddSized, &p), GRHEAP_OK);
    src.set(i, p);
  }
  g_copy_alignment_seen = 0;
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(g_copy_alignment_seen, 0u);
}

/* A key whose PREPARE adds a root slot. Settle runs in the destination's
 * registration order, so this key, registered after the heap, prepares after it
 * has counted, and the heap's COMMIT meets one more slot than it counted. */
struct RootGrowingKey {
  RootBox * box = nullptr;
};
GRCORE_Result growing_key_restore(GRCORE_Context *, void *, GRCORE_SnapshotReader * r, void *,
    GRCORE_RestoreMode) {
  uint64_t n = 0;
  return grcore_snapshot_reader_u64(r, &n);
}
GRCORE_Result growing_key_settle(GRCORE_Context *, void * value, void *, GRCORE_SettleMode mode) {
  if (mode == GRCORE_SETTLE_PREPARE) {
    static_cast<RootGrowingKey *>(value)->box->words.push_back(0x5EED5EEDu);
  }
  return GRCORE_OK;
}
const GRCORE_Key kRootGrowingKey = GRCORE_KEY_INIT("root-growing-after-heap",
    GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE, nullptr, nullptr, alloc_key_snapshot,
    growing_key_restore, growing_key_settle, "test 1");

TEST_F(ImageTest, ACommitThatMeetsMoreRootSlotsThanPrepareCountedLeavesTheExtraOnesAlone) {
  ImgWorld src(2);
  Model m;
  build(src, m, 21, 30, 2);
  RootGrowingKey src_key{&src.box};
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kRootGrowingKey, &src_key), GRCORE_OK);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_OK);

  GRHEAP_RestoreEnv env = env_with();
  GRCORE_RestoreEnv renv = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  renv.user = &env;
  renv.lookup = [](void * u, const char * name) -> void * {
    return std::strcmp(name, GRHEAP_SNAPSHOT_KEY_NAME) == 0 ? u : nullptr;
  };
  const size_t slots = src.box.words.size();
  ImgWorld dst(slots);
  RootGrowingKey dst_key{&dst.box};
  ASSERT_EQ(grcore_context_register(dst.w.ctx, &kRootGrowingKey, &dst_key), GRCORE_OK);
  GRCORE_Result restored = grcore_context_restore(dst.w.ctx, snap, &renv);
  grcore_snapshot_release(snap);
  ASSERT_EQ(restored, GRCORE_OK);
  ASSERT_EQ(dst.box.words.size(), slots + 1u) << "the control: PREPARE added a slot";
  EXPECT_EQ(dst.box.words.back(), 0x5EED5EEDu) << "the slot the image has no record for was written";
}

TEST_F(ImageTest, ACollectionBetweenTheHeapsApplyAndItsCommitKeepsWhatApplyMade) {
  ImgWorld src(1);
  Model m;
  build(src, m, 17, 25, 3);
  AllocatingKey src_key{src.w.heap};
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kAllocatingKey, &src_key), GRCORE_OK);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_OK);
  ASSERT_EQ(grcore_snapshot_blob_count(snap), 2u);

  GRHEAP_RestoreEnv env = env_with();
  GRCORE_RestoreEnv renv = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  renv.user = &env;
  renv.lookup = [](void * u, const char * name) -> void * {
    return std::strcmp(name, GRHEAP_SNAPSHOT_KEY_NAME) == 0 ? u : nullptr;
  };
  WorldConfig config;
  config.torture = 1; // a collection at every allocation
  ImgWorld dst(src.box.words.size(), config);
  AllocatingKey dst_key{dst.w.heap};
  ASSERT_EQ(grcore_context_register(dst.w.ctx, &kAllocatingKey, &dst_key), GRCORE_OK);
  GRCORE_Result restored = grcore_context_restore(dst.w.ctx, snap, &renv);
  grcore_snapshot_release(snap);
  ASSERT_EQ(restored, GRCORE_OK);
  EXPECT_EQ(dst_key.allocated, 3) << "the control: the second key did allocate";
  EXPECT_GT(dst.w.stats().collections, 0u) << "the control: torture collected";
  EXPECT_EQ(compare(dst, m, true), "");
}

/* The loader's structural checks are the whole of what it knows about a blob: every
 * byte of a small image is flipped three ways and the result restored into a fresh
 * heap. Whatever the answer, it is an answer: no read or write outside the image or
 * the heap (the sanitizer arms are what see it), no crash, no hang. A hostile blob
 * can still mean something wrong to a type (image.h says a type's own `restore`
 * checks what its payload means), which is a different question from this one. */
TEST_F(ImageTest, EveryByteOfAnImageFlippedIsRefusedOrRestoredAndNeverMisread) {
  ImgWorld src(3);
  Model m;
  build(src, m, 77, 6, 3);
  for (size_t i = 0; i < 3; i++) {  // stable IDs, so the table is in the image
    uint64_t id;
    ASSERT_EQ(grheap_id_of(src.w.heap, reinterpret_cast<void *>(src.box.words[i]), &id), GRHEAP_OK);
  }
  Taken t;
  ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &t.image), GRHEAP_OK);
  const size_t size = grheap_image_size(t.image);
  auto * bytes = static_cast<unsigned char *>(const_cast<void *>(grheap_image_bytes(t.image, nullptr)));
  // UNSUPPORTED is the answer for a changed kind, version, producer or build
  // identity, or a changed byte-order flag or pointer width in the header,
  // and for nothing past those.
  const size_t unsupported_end = prefix_end(bytes) + 16u;
  size_t ok = 0, refused = 0;
  for (size_t at = 0; at < size; at++) {
    const unsigned char original = bytes[at];
    for (unsigned char changed : {static_cast<unsigned char>(original ^ 0xFF), static_cast<unsigned char>(0),
             static_cast<unsigned char>(original ^ 0x01)}) {
      if (changed == original) continue;
      bytes[at] = changed;
      ImgWorld dst(src.box.words.size());
      GRHEAP_RestoreEnv env = env_with();
      GRHEAP_Result r = grheap_image_instantiate(dst.w.heap, t.image, &env);
      (r == GRHEAP_OK ? ok : refused)++;
      EXPECT_TRUE(r == GRHEAP_OK || r == GRHEAP_ERR_CORRUPT || r == GRHEAP_ERR_INVALID ||
          r == GRHEAP_ERR_OOM || r == GRHEAP_ERR_LIMIT ||
          (r == GRHEAP_ERR_UNSUPPORTED && at < unsupported_end)) << "byte " << at << ": " << r;
      if (r != GRHEAP_OK) {
        EXPECT_EQ(dst.w.stats().live_objects, 0u) << "a refused image left objects behind: byte " << at;
      }
      bytes[at] = original;
    }
  }
  EXPECT_GT(refused, 0u) << "the control: flipping bytes must be able to make an image refused";
  EXPECT_GT(ok, 0u) << "the control: a flip in padding or a payload word is still a valid image";
}

TEST_F(ImageTest, TheHeapKeyCarriesTheImageInsideAContextSnapshot) {
  ImgWorld src(1);
  Model m;
  build(src, m, 17, 25, 3);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_OK);
  ASSERT_EQ(grcore_snapshot_blob_count(snap), 1u);
  EXPECT_STREQ(grcore_snapshot_blob_name(snap, 0), GRHEAP_SNAPSHOT_KEY_NAME);

  GRHEAP_RestoreEnv env = env_with();
  GRCORE_RestoreEnv renv = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  renv.user = &env;
  renv.lookup = [](void * u, const char * name) -> void * {
    return std::strcmp(name, GRHEAP_SNAPSHOT_KEY_NAME) == 0 ? u : nullptr;
  };
  {
    ImgWorld dst(src.box.words.size());
    ASSERT_EQ(grcore_context_restore(dst.w.ctx, snap, &renv), GRCORE_OK);
    EXPECT_EQ(compare(dst, m, true), "");
    // The snapshot restores again, into another heap, with ids and all.
    ImgWorld again(src.box.words.size());
    ASSERT_EQ(grcore_context_restore(again.w.ctx, snap, &renv), GRCORE_OK);
    EXPECT_EQ(compare(again, m, true), "");
  }
  {
    // A destination whose root layout differs fails at PREPARE and is fresh.
    ImgWorld dst(src.box.words.size() + 2);
    EXPECT_EQ(grcore_context_restore(dst.w.ctx, snap, &renv), GRCORE_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().live_objects, 0u);
  }
  {
    // A different codec is refused in CHECK, before any object is made.
    WorldConfig c;
    c.codec_set = true;
    c.codec = {0xF, 0, ~UINT64_C(0xF), 0, 0};
    ImgWorld dst(src.box.words.size(), c);
    EXPECT_EQ(grcore_context_restore(dst.w.ctx, snap, &renv), GRCORE_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().allocations, 0u);
  }
  {
    // No environment: nothing to resolve the types with.
    ImgWorld dst(src.box.words.size());
    EXPECT_EQ(grcore_context_restore(dst.w.ctx, snap, nullptr), GRCORE_ERR_INVALID);
    EXPECT_EQ(dst.w.stats().allocations, 0u);
  }
  grcore_snapshot_release(snap);
}

TEST_F(ImageTest, ATakeThroughTheKeyIsRefusedForWhatTheImageCannotCarry) {
  ImgWorld src(1);
  void * slot = nullptr;
  ASSERT_EQ(grheap_root_add(src.w.heap, &slot), GRHEAP_OK);
  GRCORE_Snapshot * snap = nullptr;
  EXPECT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_ERR_INVALID);
  EXPECT_EQ(snap, nullptr);
  ASSERT_EQ(grheap_root_remove(src.w.heap, &slot), GRHEAP_OK);
  EXPECT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_OK);
  grcore_snapshot_release(snap);
}

/* ---- the bytes (RH-8) ------------------------------------------------------ */

namespace {

/* Takes an image of `w`, which the test fails on refusal. */
std::vector<unsigned char> take_bytes(ImgWorld & w) {
  GRHEAP_Image * image = nullptr;
  EXPECT_EQ(grheap_image_take(w.w.heap, nullptr, &image), GRHEAP_OK);
  size_t size = 0;
  const auto * p = static_cast<const unsigned char *>(grheap_image_bytes(image, &size));
  std::vector<unsigned char> out(p, p + size);
  grheap_image_release(image);
  return out;
}

/* Reads bytes back from an odd address, so no alignment is assumed. */
GRHEAP_Result from_bytes(const std::vector<unsigned char> & bytes, GRHEAP_Image ** out,
    const char ** reason = nullptr) {
  std::vector<unsigned char> shifted(bytes.size() + 1);
  if (!bytes.empty()) {
    std::memcpy(shifted.data() + 1, bytes.data(), bytes.size());
  }
  return grheap_image_from_bytes(shifted.data() + 1, bytes.size(), nullptr, out, reason);
}

GRHEAP_ImageFailure failure_of(ImgWorld & w) {
  GRHEAP_ImageFailure f;
  EXPECT_EQ(grheap_image_failure(w.w.heap, &f), GRHEAP_OK);
  return f;
}

const GRHEAP_Type * g_resolve_as = nullptr; // what "laid-node" resolves to
const GRHEAP_Type * resolve_variant(void *, const char * name) {
  if (std::strcmp(name, "laid-node") == 0) {
    return g_resolve_as;
  }
  return resolve_known(nullptr, name);
}

} // namespace

TEST_F(ImageTest, ALayoutIsValidOnlyWhenItsFieldsCoverItsHeadAndElementExactlyOnce) {
  auto valid = [](const GRHEAP_Layout & l) {
    GRHEAP_Type t = GRHEAP_TYPE_INIT_ALL("t", 64, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, &l);
    return grheap_type_valid(&t);
  };
  EXPECT_TRUE(valid(kNodeLayout));
  EXPECT_TRUE(valid(kStrLayout));
  EXPECT_TRUE(valid(kCountedLayout));
  const GRHEAP_Layout empty = {0, nullptr, 0, 0, nullptr, 0};
  EXPECT_TRUE(valid(empty));
  const GRHEAP_LayoutField gap[] = {{0, 4, GRHEAP_FIELD_UINT}, {8, 4, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{12, gap, 2, 0, nullptr, 0})) << "a byte in no field";
  const GRHEAP_LayoutField twice[] = {{0, 4, GRHEAP_FIELD_UINT}, {0, 4, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{8, twice, 2, 0, nullptr, 0}))
      << "widths that add up to the size, over a byte twice and a byte never";
  const GRHEAP_LayoutField overlap[] = {{0, 8, GRHEAP_FIELD_UINT}, {4, 4, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{8, overlap, 2, 0, nullptr, 0})) << "a byte in two fields";
  const GRHEAP_LayoutField short_head[] = {{0, 4, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{8, short_head, 1, 0, nullptr, 0})) << "the head's tail";
  EXPECT_FALSE(valid(GRHEAP_Layout{2, short_head, 1, 0, nullptr, 0})) << "past the head";
  const GRHEAP_LayoutField odd_int[] = {{0, 3, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{3, odd_int, 1, 0, nullptr, 0})) << "a 3-byte integer";
  const GRHEAP_LayoutField three_bytes[] = {{0, 3, GRHEAP_FIELD_BYTES}};
  EXPECT_TRUE(valid(GRHEAP_Layout{3, three_bytes, 1, 0, nullptr, 0})) << "the control";
  const GRHEAP_LayoutField no_width[] = {{0, 0, GRHEAP_FIELD_PAD}, {0, 4, GRHEAP_FIELD_UINT}};
  EXPECT_FALSE(valid(GRHEAP_Layout{4, no_width, 2, 0, nullptr, 0})) << "a field of no width";
  const GRHEAP_LayoutField unknown[] = {{0, 4, 9}};
  EXPECT_FALSE(valid(GRHEAP_Layout{4, unknown, 1, 0, nullptr, 0})) << "an unknown kind";
  EXPECT_FALSE(valid(GRHEAP_Layout{4, nullptr, 1, 0, nullptr, 0})) << "a count with no fields";
  EXPECT_FALSE(valid(GRHEAP_Layout{0, nullptr, 0, 0, kStrUnit, 1})) << "fields of no element";
  EXPECT_FALSE(valid(GRHEAP_Layout{0, nullptr, 0, 4, kStrUnit, 1})) << "an element's tail";
  EXPECT_TRUE(valid(GRHEAP_Layout{0, nullptr, 0, 2, kStrUnit, 1})) << "the control";
}

TEST_F(ImageTest, ALaidOutAndAHostOrderGraphRoundTripThroughTheirBytesAndRetakeIdentically) {
  for (const GRHEAP_Type * type : {&kLaidNode, &kPlainNode}) {
    ImgWorld src(1);
    Model m;
    build(src, m, 31, 40, 4, type);
    std::vector<unsigned char> bytes = take_bytes(src);
    Taken read;
    ASSERT_EQ(from_bytes(bytes, &read.image), GRHEAP_OK) << type->name;
    ImgWorld dst(src.box.words.size());
    GRHEAP_RestoreEnv env = env_with();
    ASSERT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_OK) << type->name;
    EXPECT_EQ(compare(dst, m, true), "") << type->name;
    EXPECT_EQ(take_bytes(dst), bytes) << type->name << ": the retake differs";
    GRHEAP_ImageFailure f = failure_of(dst);
    EXPECT_EQ(f.result, GRHEAP_OK);
    EXPECT_EQ(f.type, nullptr);
  }
}

TEST_F(ImageTest, TheImageIsItsPrefixThenLittleEndianRecords) {
  ImgWorld src(1);
  Node * n = new_node(src.w.heap, 0x0102030405060708ull, &kLaidNode);
  src.set(0, n);
  std::vector<unsigned char> b = take_bytes(src);
  ASSERT_GT(b.size(), 14u);
  EXPECT_EQ(std::memcmp(b.data(), "GRHIMAG\1", 8), 0);
  EXPECT_EQ(le(&b[8], 2), 1u) << "kind";
  EXPECT_EQ(le(&b[10], 2), 1u) << "version";
  const std::string producer = std::string("ghoti.io runtime-heap ") + GRHEAP_VERSION_STRING;
  ASSERT_EQ(b[12], producer.size());
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(&b[13]), producer.size()), producer);
  EXPECT_GT(b[13 + producer.size()], 0u) << "a build identity";
  const unsigned char probe[2] = {1, 0};
  uint16_t host;
  std::memcpy(&host, probe, 2);
  EXPECT_EQ(header(b.data(), kFlags), host == 1 ? 0u : 1u) << "the host-order flag";
  EXPECT_EQ(header(b.data(), kPointerBytes), sizeof(void *));
  EXPECT_EQ(header(b.data(), kObjects), 1u);
  EXPECT_EQ(header(b.data(), kTypes), 1u);
  EXPECT_EQ(header(b.data(), kRoots), 1u);
  EXPECT_EQ(header(b.data(), kSlots), 0u);
  EXPECT_EQ(header(b.data(), kCodecs), 0u);
  EXPECT_EQ(header(b.data(), kTypesOff), prefix_end(b.data()) + 160u);
  EXPECT_EQ(header(b.data(), kTotal), b.size());
  // The type: its name, laid out, and its layout recorded field by field.
  const unsigned char * type = b.data() + header(b.data(), kTypesOff);
  ASSERT_EQ(le(type + 8, 8), 9u);
  EXPECT_EQ(std::memcmp(b.data() + le(type, 8), "laid-node", 10), 0);
  EXPECT_EQ(le(type + 56, 8), 1u) << "laid out";
  ASSERT_EQ(le(type + 72, 8), 24u + 3u * 8u);
  const unsigned char * layout = b.data() + le(type + 64, 8);
  EXPECT_EQ(le(layout, 8), sizeof(Node));
  EXPECT_EQ(le(layout + 8, 8), 0u);
  EXPECT_EQ(le(layout + 16, 4), 3u);
  EXPECT_EQ(le(layout + 20, 4), 0u);
  EXPECT_EQ(le(layout + 24 + 16, 4), offsetof(Node, id));
  EXPECT_EQ(le(layout + 24 + 20, 2), 8u);
  EXPECT_EQ(le(layout + 24 + 22, 2), static_cast<uint64_t>(GRHEAP_FIELD_UINT));
  // The payload: the id little-endian whatever the host, the slots cleared.
  const unsigned char * payload = image_payload(b.data(), 0);
  const unsigned char want[8] = {8, 7, 6, 5, 4, 3, 2, 1};
  EXPECT_EQ(std::memcmp(payload + offsetof(Node, id), want, 8), 0);
  for (size_t i = 0; i < offsetof(Node, id); i++) {
    EXPECT_EQ(payload[i], 0u) << "slot byte " << i;
  }
  // The root: object 0, plus one.
  EXPECT_EQ(le(b.data() + header(b.data(), kRootsOff) + 8, 8), 1u);
}

TEST_F(ImageTest, EveryTruncationIsRefusedAndEveryFlipIsReadOrRefusedWithItsKind) {
  ImgWorld src(4);
  Model m;
  build(src, m, 5, 5, 2, &kLaidNode); // five root words: one per node built
  Str * str = nullptr;
  ASSERT_EQ(grheap_alloc_sized(src.w.heap, &kStr, sizeof(Str) + 6, reinterpret_cast<void **>(&str)),
      GRHEAP_OK);
  str->count = 3;
  src.box.words[2] = addr(str);
  Node * plain = new_node(src.w.heap, 9, &kPlainNode);
  src.box.words[3] = addr(plain);
  const size_t roots = src.box.words.size();
  std::vector<unsigned char> b = take_bytes(src);
  // UNSUPPORTED is the answer for the prefix and the header's byte-order and
  // pointer-width fields, and for a recorded layout changed into another
  // well-formed one (the image then claims a type the destination lays out
  // differently); a change anywhere else is broken bytes.
  const size_t unsupported_end = prefix_end(b.data()) + 16u;
  const size_t layouts = header(b.data(), kLayoutsOff), data = header(b.data(), kDataOff);
  for (size_t n = 0; n < b.size(); n++) {
    std::vector<unsigned char> cut(b.begin(), b.begin() + static_cast<long>(n));
    GRHEAP_Image * image = nullptr;
    GRHEAP_Result r = from_bytes(cut, &image);
    EXPECT_NE(r, GRHEAP_OK) << "a truncation to " << n << " bytes was read";
    EXPECT_TRUE(r == GRHEAP_ERR_CORRUPT || r == GRHEAP_ERR_UNSUPPORTED) << n << ": " << r;
    grheap_image_release(image);
  }
  size_t ok = 0, refused = 0;
  for (size_t at = 0; at < b.size(); at++) {
    const unsigned char original = b[at];
    for (unsigned char changed : {static_cast<unsigned char>(original ^ 0xFF),
             static_cast<unsigned char>(0), static_cast<unsigned char>(original ^ 0x01)}) {
      if (changed == original) continue;
      b[at] = changed;
      GRHEAP_Image * image = nullptr;
      const char * reason = nullptr;
      GRHEAP_Result r = from_bytes(b, &image, &reason);
      if (r == GRHEAP_OK) {
        ImgWorld dst(roots);
        GRHEAP_RestoreEnv env = env_with();
        r = grheap_image_instantiate(dst.w.heap, image, &env);
        if (r != GRHEAP_OK) {
          EXPECT_EQ(dst.w.stats().live_objects, 0u) << "byte " << at;
        }
        grheap_image_release(image);
      } else {
        EXPECT_EQ(image, nullptr);
        EXPECT_NE(reason, nullptr) << "a refusal without a reason: byte " << at;
      }
      (r == GRHEAP_OK ? ok : refused)++;
      EXPECT_TRUE(r == GRHEAP_OK || r == GRHEAP_ERR_CORRUPT || r == GRHEAP_ERR_INVALID ||
          r == GRHEAP_ERR_LIMIT ||
          (r == GRHEAP_ERR_UNSUPPORTED && (at < unsupported_end || (at >= layouts && at < data))))
          << "byte " << at << ": " << r;
      b[at] = original;
    }
  }
  EXPECT_GT(refused, 0u);
  EXPECT_GT(ok, 0u);
}

TEST_F(ImageTest, AnotherKindVersionProducerOrBuildIsUnsupportedAndBrokenBytesAreCorrupt) {
  ImgWorld src(1);
  src.set(0, new_node(src.w.heap, 1, &kLaidNode));
  const std::vector<unsigned char> good = take_bytes(src);
  const size_t producer = good[12];
  struct Case {
    size_t at;
    GRHEAP_Result want;
    const char * says;
  } cases[] = {
      {8, GRHEAP_ERR_UNSUPPORTED, "another kind"},
      {10, GRHEAP_ERR_UNSUPPORTED, "version"},
      {13, GRHEAP_ERR_UNSUPPORTED, "another producer"},
      {14 + producer, GRHEAP_ERR_UNSUPPORTED, "another build"},
      {0, GRHEAP_ERR_CORRUPT, "not a heap image"},
  };
  for (const Case & c : cases) {
    std::vector<unsigned char> b = good;
    b[c.at] ^= 0x01;
    GRHEAP_Image * image = nullptr;
    const char * reason = nullptr;
    EXPECT_EQ(from_bytes(b, &image, &reason), c.want) << c.says;
    ASSERT_NE(reason, nullptr) << c.says;
    EXPECT_NE(std::strstr(reason, c.says), nullptr) << reason;
    EXPECT_EQ(image, nullptr);
  }
  // Trailing bytes, an unknown flag and a hostile object count.
  std::vector<unsigned char> b = good;
  b.push_back(0);
  GRHEAP_Image * image = nullptr;
  EXPECT_EQ(from_bytes(b, &image), GRHEAP_ERR_CORRUPT) << "a byte past the total";
  b = good;
  set_header(b.data(), kFlags, 4);
  EXPECT_EQ(from_bytes(b, &image), GRHEAP_ERR_CORRUPT) << "an unknown header flag";
  b = good;
  set_header(b.data(), kObjects, GRHEAP_IMAGE_MAX_OBJECTS + 1u);
  EXPECT_EQ(from_bytes(b, &image), GRHEAP_ERR_LIMIT);
  b = good;
  set_header(b.data(), kObjects, GRHEAP_IMAGE_MAX_OBJECTS);
  EXPECT_EQ(from_bytes(b, &image), GRHEAP_ERR_CORRUPT) << "the cap itself is a count, not a limit";
  // Arguments and allocation.
  EXPECT_EQ(grheap_image_from_bytes(nullptr, 1, nullptr, &image, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_from_bytes(good.data(), good.size(), nullptr, nullptr, nullptr),
      GRHEAP_ERR_INVALID);
  TrackingAllocator mem;
  mem.fail_at = 1;
  EXPECT_EQ(grheap_image_from_bytes(good.data(), good.size(), mem.get(), &image, nullptr),
      GRHEAP_ERR_OOM);
  EXPECT_EQ(mem.live, 0);
  EXPECT_EQ(grheap_image_failure(nullptr, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_failure(src.w.heap, nullptr), GRHEAP_ERR_INVALID);
}

TEST_F(ImageTest, AHostOrderTypeFromAnotherByteOrderIsRefusedNamingItAndALaidOutOneIsNot) {
  for (const GRHEAP_Type * type : {&kLaidNode, &kPlainNode}) {
    for (HeaderField field : {kFlags, kPointerBytes}) {
      ImgWorld src(1);
      Model m;
      build(src, m, 3, 6, 2, type);
      std::vector<unsigned char> b = take_bytes(src);
      if (field == kFlags) {
        set_header(b.data(), kFlags, header(b.data(), kFlags) ^ 1u);
      } else {
        set_header(b.data(), kPointerBytes, sizeof(void *) == 8 ? 4 : 8);
      }
      Taken read;
      ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
      ImgWorld dst(src.box.words.size());
      GRHEAP_RestoreEnv env = env_with();
      GRHEAP_Result r = grheap_image_instantiate(dst.w.heap, read.image, &env);
      if (type == &kLaidNode) {
        EXPECT_EQ(r, GRHEAP_OK) << "a laid-out type does not depend on the taker's order";
        EXPECT_EQ(compare(dst, m, true), "");
      } else {
        EXPECT_EQ(r, GRHEAP_ERR_UNSUPPORTED);
        GRHEAP_ImageFailure f = failure_of(dst);
        EXPECT_EQ(f.result, GRHEAP_ERR_UNSUPPORTED);
        ASSERT_NE(f.type, nullptr);
        EXPECT_STREQ(f.type, "plain");
        ASSERT_NE(f.reason, nullptr);
        EXPECT_NE(std::strstr(f.reason, "byte order"), nullptr);
        EXPECT_EQ(dst.w.stats().live_objects, 0u);
      }
    }
  }
}

TEST_F(ImageTest, ADestinationThatLaysATypeOutDifferentlyIsUnsupportedNamingIt) {
  ImgWorld src(1);
  Model m;
  build(src, m, 8, 6, 2, &kLaidNode);
  std::vector<unsigned char> b = take_bytes(src);
  Taken read;
  ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
  for (const GRHEAP_Type * as : {&kLaidNodeSplit, &kLaidNodeBytes, &kLaidNodeBare, &kLaidNode}) {
    g_resolve_as = as;
    ImgWorld dst(src.box.words.size());
    GRHEAP_RestoreEnv env = env_with();
    env.resolve = resolve_variant;
    GRHEAP_Result r = grheap_image_instantiate(dst.w.heap, read.image, &env);
    if (as == &kLaidNode) {
      EXPECT_EQ(r, GRHEAP_OK) << "the control: the same layout";
      continue;
    }
    EXPECT_EQ(r, GRHEAP_ERR_UNSUPPORTED);
    GRHEAP_ImageFailure f = failure_of(dst);
    ASSERT_NE(f.type, nullptr);
    EXPECT_STREQ(f.type, "laid-node");
    EXPECT_NE(std::strstr(f.reason, "laid out differently"), nullptr);
    EXPECT_EQ(dst.w.stats().live_objects, 0u);
  }
  // A name the destination does not resolve is named by a copy, which
  // outlives the image it was read from.
  {
    g_resolve_as = nullptr;
    ImgWorld dst(src.box.words.size());
    GRHEAP_RestoreEnv env = env_with();
    env.resolve = resolve_variant;
    Taken copy;
    ASSERT_EQ(from_bytes(b, &copy.image), GRHEAP_OK);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, copy.image, &env), GRHEAP_ERR_INVALID);
    grheap_image_release(copy.image);
    copy.image = nullptr;
    GRHEAP_ImageFailure f = failure_of(dst);
    ASSERT_NE(f.type, nullptr);
    EXPECT_STREQ(f.type, "laid-node");
    EXPECT_NE(std::strstr(f.reason, "does not resolve"), nullptr);
    // The next take clears it, and the heap's teardown frees a copy still
    // held (the world's allocator holds no block at the end).
    Taken retaken;
    ASSERT_EQ(grheap_image_take(dst.w.heap, nullptr, &retaken.image), GRHEAP_OK);
    EXPECT_EQ(failure_of(dst).type, nullptr);
    EXPECT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_ERR_INVALID);
    EXPECT_STREQ(failure_of(dst).type, "laid-node");
  }
  // A host-order type in the image, laid out at the destination.
  ImgWorld bare(1);
  bare.set(0, new_node(bare.w.heap, 4, &kLaidNodeBare));
  Taken host_order;
  ASSERT_EQ(grheap_image_take(bare.w.heap, nullptr, &host_order.image), GRHEAP_OK);
  g_resolve_as = &kLaidNode;
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with();
  env.resolve = resolve_variant;
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, host_order.image, &env), GRHEAP_ERR_UNSUPPORTED);
  g_resolve_as = nullptr;
}

TEST_F(ImageTest, ATakeIsRefusedNamingATypeWhoseLayoutDoesNotDescribeItsObjectOrItsSlots) {
  struct Case {
    const GRHEAP_Type * type;
    const char * says;
  } cases[] = {{&kSlotAsBytes, "traced slot"}, {&kWeakAsBytes, "weak slot"},
      {&kTooBig, "size"}};
  for (const Case & c : cases) {
    ImgWorld src(2);
    void * target = new_node(src.w.heap, 1, &kPlainNode);
    src.set(1, target);
    void * object = nullptr;
    ASSERT_EQ(grheap_alloc(src.w.heap, c.type, &object), GRHEAP_OK) << c.says;
    src.set(0, object);
    // A real reference in the slot, so the traced one is a record.
    if (c.type == &kWeakAsBytes) {
      ASSERT_EQ(grheap_store(src.w.heap, object, &static_cast<WCell *>(object)->target, target),
          GRHEAP_OK);
    } else {
      ASSERT_EQ(grheap_store(src.w.heap, object, &static_cast<Node *>(object)->a, target),
          GRHEAP_OK);
    }
    TrackingAllocator mem;
    GRHEAP_Image * image = nullptr;
    EXPECT_EQ(grheap_image_take(src.w.heap, mem.get(), &image), GRHEAP_ERR_INVALID) << c.says;
    EXPECT_EQ(image, nullptr);
    EXPECT_EQ(mem.live, 0);
    GRHEAP_ImageFailure f = failure_of(src);
    EXPECT_EQ(f.result, GRHEAP_ERR_INVALID);
    ASSERT_NE(f.type, nullptr) << c.says;
    EXPECT_STREQ(f.type, c.type->name);
    ASSERT_NE(f.reason, nullptr);
    EXPECT_NE(std::strstr(f.reason, c.says), nullptr) << f.reason;
    // The record is cleared by the next take that succeeds.
    src.set(0, nullptr);
    ASSERT_EQ(grheap_image_take(src.w.heap, nullptr, &image), GRHEAP_OK);
    grheap_image_release(image);
    EXPECT_EQ(failure_of(src).result, GRHEAP_OK);
    EXPECT_EQ(failure_of(src).type, nullptr);
  }
}

TEST_F(ImageTest, PaddingIsWrittenAsZeroAndAVariableSizedObjectRoundTripsByItsElement) {
  ImgWorld src(2);
  Counted * c = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kCounted, reinterpret_cast<void **>(&c)), GRHEAP_OK);
  c->length = 5;
  c->pad = 0xDEADBEEFu;
  std::memcpy(c->bytes, "hello", 5);
  src.set(0, c);
  Str * str = nullptr;
  ASSERT_EQ(grheap_alloc_sized(src.w.heap, &kStr, sizeof(Str) + 3 * 2,
                reinterpret_cast<void **>(&str)), GRHEAP_OK);
  str->count = 3;
  str->flags = 0x0102;
  str->pad = 0xFFFF;
  const uint16_t units[3] = {0x0041, 0x00E9, 0x4E2D};
  std::memcpy(str + 1, units, sizeof units);
  src.set(1, str);
  std::vector<unsigned char> b = take_bytes(src);
  const unsigned char * cp = image_payload(b.data(), 0);
  EXPECT_EQ(le(cp, 4), 5u);
  EXPECT_EQ(le(cp + 4, 4), 0u) << "padding is zero in the image";
  EXPECT_EQ(std::memcmp(cp + 8, "hello", 5), 0) << "bytes as they are";
  const unsigned char * sp = image_payload(b.data(), 1);
  EXPECT_EQ(le(sp, 4), 3u);
  EXPECT_EQ(le(sp + 4, 2), 0x0102u);
  EXPECT_EQ(le(sp + 6, 2), 0u);
  EXPECT_EQ(le(sp + 8, 2), 0x0041u);
  EXPECT_EQ(le(sp + 10, 2), 0x00E9u);
  EXPECT_EQ(le(sp + 12, 2), 0x4E2Du);

  Taken read;
  ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
  ImgWorld dst(2);
  GRHEAP_RestoreEnv env = env_with();
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_OK);
  auto * rc = reinterpret_cast<Counted *>(dst.box.words[0]);
  EXPECT_EQ(rc->length, 5u);
  EXPECT_EQ(rc->pad, 0u);
  EXPECT_EQ(std::memcmp(rc->bytes, "hello", 5), 0);
  auto * rs = reinterpret_cast<Str *>(dst.box.words[1]);
  EXPECT_EQ(rs->count, 3u);
  EXPECT_EQ(rs->flags, 0x0102u);
  EXPECT_EQ(std::memcmp(rs + 1, units, sizeof units), 0);
  EXPECT_EQ(take_bytes(dst), b) << "the retake differs";

  // A size the element does not divide is refused at take, naming the type.
  ImgWorld odd(1);
  void * bad = nullptr;
  ASSERT_EQ(grheap_alloc_sized(odd.w.heap, &kStr, sizeof(Str) + 3, &bad), GRHEAP_OK);
  odd.set(0, bad);
  GRHEAP_Image * image = nullptr;
  EXPECT_EQ(grheap_image_take(odd.w.heap, nullptr, &image), GRHEAP_ERR_INVALID);
  EXPECT_STREQ(failure_of(odd).type, "str");
}

TEST_F(ImageTest, APlantedLengthIsRefusedByItsTypesRestoreAndTheHeapIsLeftAsItWas) {
  ImgWorld src(1);
  Counted * c = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kCounted, reinterpret_cast<void **>(&c)), GRHEAP_OK);
  c->length = 5;
  src.set(0, c);
  std::vector<unsigned char> b = take_bytes(src);
  {
    Taken read;
    ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
    ImgWorld dst(1);
    GRHEAP_RestoreEnv env = env_with();
    ASSERT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_OK) << "the control";
  }
  // The length planted past the bytes: structurally a fine image, and the
  // heap cannot know it is wrong. The type's restore must.
  put_le(const_cast<unsigned char *>(image_payload(b.data(), 0)), 200, 4);
  Taken read;
  ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with();
  EXPECT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  EXPECT_EQ(dst.box.words[0], 0u);
  GRHEAP_ImageFailure f = failure_of(dst);
  EXPECT_STREQ(f.type, "counted");
  EXPECT_NE(std::strstr(f.reason, "restore hook"), nullptr);
}

namespace {
uint32_t g_fixed_u32 = 0;
uint64_t g_fixed_u64 = 0;
GRHEAP_Result g_fixed_reads[4];
GRHEAP_Result fixed_snapshot(GRCORE_Context *, void *, GRHEAP_ImageWriter * w) {
  GRHEAP_Result r = grheap_image_writer_u32(w, 0x01020304u);
  if (r == GRHEAP_OK) r = grheap_image_writer_u64(w, 0x1112131415161718ull);
  if (r == GRHEAP_OK) r = grheap_image_writer_string(w, "xy");
  return r;
}
GRHEAP_Result fixed_restore(GRCORE_Context *, void *, GRHEAP_ImageReader * r, void *) {
  g_fixed_reads[0] = grheap_image_reader_u32(r, &g_fixed_u32);
  g_fixed_reads[1] = grheap_image_reader_u64(r, &g_fixed_u64);
  const char * text = nullptr;
  size_t length = 0;
  g_fixed_reads[2] = grheap_image_reader_string(r, &text, &length);
  uint32_t past;
  g_fixed_reads[3] = grheap_image_reader_u32(r, &past);
  EXPECT_EQ(grheap_image_reader_u32(r, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_reader_u64(r, nullptr), GRHEAP_ERR_INVALID);
  return g_fixed_reads[2];
}
const GRHEAP_Type kFixed = GRHEAP_TYPE_INIT("fixed", 8, nullptr, nullptr, nullptr, fixed_snapshot,
    fixed_restore);
const GRHEAP_Type * resolve_fixed(void *, const char * name) {
  return std::strcmp(name, "fixed") == 0 ? &kFixed : nullptr;
}
} // namespace

TEST_F(ImageTest, TheFixedWidthWriterAndReaderAreLittleEndianWhateverTheHost) {
  ImgWorld src(1);
  void * object = nullptr;
  ASSERT_EQ(grheap_alloc(src.w.heap, &kFixed, &object), GRHEAP_OK);
  src.set(0, object);
  std::vector<unsigned char> b = take_bytes(src);
  const unsigned char * extra = b.data() + header(b.data(), kExtraOff);
  const unsigned char want[] = {4, 3, 2, 1, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11,
      2, 0, 0, 0, 0, 0, 0, 0, 'x', 'y', 0};
  ASSERT_EQ(header(b.data(), kTotal) - header(b.data(), kExtraOff), sizeof want);
  EXPECT_EQ(std::memcmp(extra, want, sizeof want), 0);
  Taken read;
  ASSERT_EQ(from_bytes(b, &read.image), GRHEAP_OK);
  ImgWorld dst(1);
  GRHEAP_RestoreEnv env = env_with();
  env.resolve = resolve_fixed;
  ASSERT_EQ(grheap_image_instantiate(dst.w.heap, read.image, &env), GRHEAP_OK);
  EXPECT_EQ(g_fixed_reads[0], GRHEAP_OK);
  EXPECT_EQ(g_fixed_u32, 0x01020304u);
  EXPECT_EQ(g_fixed_reads[1], GRHEAP_OK);
  EXPECT_EQ(g_fixed_u64, 0x1112131415161718ull);
  EXPECT_EQ(g_fixed_reads[2], GRHEAP_OK);
  EXPECT_EQ(g_fixed_reads[3], GRHEAP_ERR_CORRUPT) << "past the end";
}

TEST_F(ImageTest, ALaidOutImageHoldsNoAddressAndTheControlThatKeepsOneInBytesDoes) {
  ImgWorld src(1);
  Model m;
  build(src, m, 12, 30, 3, &kLaidNode);
  std::vector<uint64_t> addresses;
  for (size_t i = 0; i < src.box.words.size(); i++) {
    if (src.box.words[i] != 0) addresses.push_back(src.box.words[i]);
  }
  ASSERT_FALSE(addresses.empty());
  std::vector<unsigned char> b = take_bytes(src);
  for (uint64_t a : addresses) {
    EXPECT_FALSE(holds_word(b.data(), b.size(), a)) << std::hex << a;
  }
  ImgWorld leak(1);
  void * object = nullptr;
  ASSERT_EQ(grheap_alloc(leak.w.heap, &kLeaky, &object), GRHEAP_OK);
  const uint64_t self = addr(object);
  std::memcpy(object, &self, 8);
  leak.set(0, object);
  std::vector<unsigned char> lb = take_bytes(leak);
  EXPECT_TRUE(holds_word(lb.data(), lb.size(), self)) << "the scan must see a planted address";
}

TEST_F(ImageTest, TheHeapKeyRefusesAnotherByteOrdersHostOrderTypeNamingItInBothRecords) {
  ImgWorld src(1);
  Model m;
  build(src, m, 2, 5, 1, &kPlainNode);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap), GRCORE_OK);
  size_t size = 0;
  const void * bytes = grcore_snapshot_bytes(snap, &size);
  ASSERT_NE(bytes, nullptr);
  std::vector<unsigned char> raw(static_cast<const unsigned char *>(bytes),
      static_cast<const unsigned char *>(bytes) + size);
  grcore_snapshot_release(snap);
  // The heap's blob is the image: find its header by its magic and flip the
  // byte-order flag.
  const unsigned char magic[] = {'G', 'R', 'H', 'I', 'M', 'A', 'G', 1};
  auto it = std::search(raw.begin(), raw.end(), magic, magic + 8);
  ASSERT_NE(it, raw.end());
  unsigned char * image = &*it;
  set_header(image, kFlags, header(image, kFlags) ^ 1u);
  GRCORE_Snapshot * changed = nullptr;
  ASSERT_EQ(grcore_snapshot_from_bytes(raw.data(), raw.size(), nullptr, &changed, nullptr),
      GRCORE_OK);
  GRHEAP_RestoreEnv env = env_with();
  GRCORE_RestoreEnv renv = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  renv.user = &env;
  renv.lookup = [](void * u, const char * name) -> void * {
    return std::strcmp(name, GRHEAP_SNAPSHOT_KEY_NAME) == 0 ? u : nullptr;
  };
  ImgWorld dst(src.box.words.size());
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, changed, &renv), GRCORE_ERR_UNSUPPORTED);
  GRCORE_SnapshotFailure cf;
  ASSERT_EQ(grcore_context_snapshot_failure(dst.w.ctx, &cf), GRCORE_OK);
  EXPECT_NE(std::strstr(cf.reason, "byte order"), nullptr) << cf.reason;
  GRHEAP_ImageFailure f = failure_of(dst);
  EXPECT_STREQ(f.type, "plain");
  EXPECT_EQ(dst.w.stats().live_objects, 0u);
  grcore_snapshot_release(changed);
}

TEST_F(ImageTest, TwoObjectsWithOneStableIdAreCorrupt) {
  ImgWorld src(2);
  void * first = new_node(src.w.heap, 1, &kLaidNode);
  src.set(0, first);
  void * second = new_node(src.w.heap, 2, &kLaidNode);
  src.set(1, second);
  uint64_t id0 = 0, id1 = 0;
  ASSERT_EQ(grheap_id_of(src.w.heap, first, &id0), GRHEAP_OK);
  ASSERT_EQ(grheap_id_of(src.w.heap, second, &id1), GRHEAP_OK);
  ASSERT_NE(id0, id1);
  std::vector<unsigned char> b = take_bytes(src);
  Taken control;
  ASSERT_EQ(from_bytes(b, &control.image), GRHEAP_OK) << "the control";
  // Object 1's stable ID (its record's fifth field) made object 0's.
  unsigned char * objects = b.data() + header(b.data(), kObjectsOff);
  ASSERT_EQ(le(objects + 24, 8) + le(objects + 64 + 24, 8), id0 + id1);
  std::memcpy(objects + 64 + 24, objects + 24, 8);
  GRHEAP_Image * image = nullptr;
  const char * reason = nullptr;
  EXPECT_EQ(from_bytes(b, &image, &reason), GRHEAP_ERR_CORRUPT);
  ASSERT_NE(reason, nullptr);
  EXPECT_NE(std::strstr(reason, "one stable ID"), nullptr) << reason;
  EXPECT_EQ(image, nullptr);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
