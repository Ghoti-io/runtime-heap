/**
 * @file
 *
 * Subgraph images (RH-16): the objects reachable from stated roots, taken with
 * named external references and merged into a heap that already holds objects.
 *
 * The source and the destination each hold their own "atoms", leaves the test
 * names: a subgraph references them by name and the destination's resolver
 * answers with its own. Every refusal is shown to leave the destination as it
 * was in what the call promises: its live objects and bytes, its IDs and their
 * numbering, its weak registrations, and its own objects' contents. (Its
 * allocation counters and free lists may differ: a refusal after the cells
 * were taken frees them.)
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

/* An atom: a leaf the engine calls external, with its name in the payload. */
struct Atom {
  char name[16];
};
const GRHEAP_Type kAtom = GRHEAP_TYPE_INIT("atom", sizeof(Atom), nullptr, nullptr, nullptr,
    nullptr, nullptr);

struct WCell {
  void * target;
};
const GRHEAP_WeakSpec kWCellSpec = {
    GRHEAP_WEAK_CELL, offsetof(WCell, target), 0, 0, false, nullptr};
const GRHEAP_Type kWCell = GRHEAP_TYPE_INIT("wcell", sizeof(WCell), nullptr, nullptr, &kWCellSpec,
    nullptr, nullptr);

struct Eph {
  void * key;
  void * value;
  uint64_t id;
};
const GRHEAP_WeakSpec kEphSpec = {
    GRHEAP_EPHEMERON, 0, offsetof(Eph, key), offsetof(Eph, value), false, nullptr};
const GRHEAP_Type kEph = GRHEAP_TYPE_INIT("eph", sizeof(Eph), nullptr, nullptr, &kEphSpec,
    nullptr, nullptr);

/* A node whose restore refuses id 13: a failure after the cells exist. */
GRHEAP_Result picky_restore(GRCORE_Context *, void * payload, GRHEAP_ImageReader *, void *) {
  return static_cast<Node *>(payload)->id == 13 ? GRHEAP_ERR_INVALID : GRHEAP_OK;
}
const GRHEAP_Type kPicky = GRHEAP_TYPE_INIT("picky", sizeof(Node), node_trace, nullptr, nullptr,
    nullptr, picky_restore);

const GRHEAP_Type * const kTypes[] = {&kNode, &kAtom, &kWCell, &kEph, &kPicky, &kLeaf};

const GRHEAP_Type * resolve_type(void *, const char * name) {
  for (const GRHEAP_Type * t : kTypes) {
    if (std::strcmp(t->name, name) == 0) {
      return t;
    }
  }
  return nullptr;
}

/* The heap's atoms by name, for the external test and the resolver. */
struct Atoms {
  GRHEAP_Heap * heap = nullptr;
  std::map<std::string, void *> by_name;
  std::vector<void *> slots; // rooted
  void * bogus = nullptr;    // what the resolver answers for "bogus"
  int asked = 0;

  void * make(const char * name) {
    void * p = nullptr;
    EXPECT_EQ(grheap_alloc(heap, &kAtom, &p), GRHEAP_OK);
    std::strncpy(static_cast<Atom *>(p)->name, name, sizeof(Atom::name) - 1u);
    by_name[name] = p;
    return p;
  }
};

bool is_external(void * user, void * object, const void ** out_name, size_t * out_length) {
  auto * a = static_cast<Atoms *>(user);
  a->asked++;
  if (grheap_type_of(a->heap, object) != &kAtom) {
    return false;
  }
  const char * name = static_cast<Atom *>(object)->name;
  *out_name = name;
  *out_length = std::strlen(name);
  return true;
}

void * resolve_atom(void * user, const void * name, size_t length) {
  auto * a = static_cast<Atoms *>(user);
  std::string key(static_cast<const char *>(name), length);
  if (key == "bogus") {
    return a->bogus;
  }
  auto it = a->by_name.find(key);
  return it == a->by_name.end() ? nullptr : it->second;
}

GRHEAP_RestoreEnv merge_env(Atoms * atoms) {
  GRHEAP_RestoreEnv e = GRHEAP_RESTORE_ENV_INIT(resolve_type, atoms);
  return e;
}

/* A root source of words, for the heaps imaged whole. */
struct WordBox {
  std::vector<uint64_t> words;
};
void box_enumerate(GRCORE_Context *, void * value, const GRCORE_RootVisitor * v) {
  if (v->slot != nullptr) {
    for (uint64_t & w : static_cast<WordBox *>(value)->words) {
      v->slot(v->user, &w);
    }
  }
}
const GRCORE_RootSource kWordSource = GRCORE_ROOT_SOURCE_INIT("words", box_enumerate);

struct Taken {
  GRHEAP_Image * image = nullptr;
  ~Taken() { grheap_image_release(image); }
};

/* A heap whose objects live in rooted C slots, so torture cannot take them. */
struct World {
  HeapWorld w;
  Atoms atoms;
  std::vector<void *> slots;
  World() : w(unmoved()) {
    atoms.heap = w.heap;
    slots.reserve(64);
  }
  ~World() {
    for (void *& s : slots) {
      grheap_root_remove(w.heap, &s);
    }
  }
  void *& hold(void * p) {
    EXPECT_LT(slots.size(), slots.capacity()) << "a slot must not move";
    slots.push_back(p);
    EXPECT_EQ(grheap_root_add(w.heap, &slots.back()), GRHEAP_OK);
    return slots.back();
  }
  Node * node(uint64_t id, const GRHEAP_Type * type = &kNode) {
    return static_cast<Node *>(hold(new_node(w.heap, id, type)));
  }
  void * atom(const char * name) { return hold(atoms.make(name)); }
  void link(void * holder, void ** slot, void * value) {
    EXPECT_EQ(grheap_store(w.heap, holder, slot, value), GRHEAP_OK);
  }
  uint64_t hash(void * object) {
    uint64_t h = 0;
    EXPECT_EQ(grheap_identity_hash(w.heap, object, &h), GRHEAP_OK);
    return h;
  }
  /* What a refused merge must leave as it was. */
  std::vector<uint64_t> promise() {
    GRHEAP_Stats st;
    EXPECT_EQ(grheap_stats(w.heap, &st), GRHEAP_OK);
    return {st.live_objects, st.live_bytes, st.ids_live, st.ids_issued, st.weak_objects};
  }
};

/* The source: two nodes in a cycle, each also naming an atom; a weak cell to
 * an atom and one to an object outside the subgraph; an ephemeron keyed by an
 * atom whose value is a node; and a node no root reaches. */
struct Source {
  World s;
  Node * r1 = nullptr;
  Node * n2 = nullptr;
  WCell * weak_atom = nullptr;
  WCell * weak_out = nullptr;
  Eph * eph = nullptr;
  Node * outside = nullptr;
  uint64_t h1 = 0, h2 = 0;

  Source() {
    void * x = s.atom("x");
    void * y = s.atom("y");
    r1 = s.node(1);
    n2 = s.node(2);
    s.link(r1, &r1->a, n2);
    s.link(r1, &r1->b, x);
    s.link(n2, &n2->a, r1);
    s.link(n2, &n2->b, y);
    outside = s.node(9);
    void * p = nullptr;
    EXPECT_EQ(grheap_alloc(s.w.heap, &kWCell, &p), GRHEAP_OK);
    weak_atom = static_cast<WCell *>(s.hold(p));
    s.link(weak_atom, &weak_atom->target, x);
    EXPECT_EQ(grheap_alloc(s.w.heap, &kWCell, &p), GRHEAP_OK);
    weak_out = static_cast<WCell *>(s.hold(p));
    s.link(weak_out, &weak_out->target, outside);
    Node * val = s.node(3);
    EXPECT_EQ(grheap_alloc(s.w.heap, &kEph, &p), GRHEAP_OK);
    eph = static_cast<Eph *>(s.hold(p));
    s.link(eph, &eph->key, y);
    s.link(eph, &eph->value, val);
    eph->id = 4;
    // Hashes asked of both nodes, after the outside node was given an ID, so
    // the source's numbering is not the destination's.
    (void)s.hash(outside);
    h1 = s.hash(r1);
    h2 = s.hash(n2);
  }

  GRHEAP_Result take(GRHEAP_Image ** out) {
    void * roots[] = {r1, weak_atom, weak_out, eph, r1};
    GRHEAP_SubgraphEnv env = GRHEAP_SUBGRAPH_ENV_INIT(is_external, &s.atoms);
    return grheap_image_take_subgraph(s.w.heap, roots, 5, &env, nullptr, out);
  }
};

/* The destination: its own objects with IDs, and its own atoms. */
struct Dest {
  World d;
  std::vector<Node *> own;
  Dest() {
    (void)d.atom("y"); // made first: not at the source's position
    (void)d.atom("x");
    for (uint64_t i = 0; i < 5; i++) {
      own.push_back(d.node(100 + i));
      (void)d.hash(own.back());
    }
    d.link(own[0], &own[0]->a, own[1]);
  }
  bool own_intact() {
    for (size_t i = 0; i < own.size(); i++) {
      if (own[i]->id != 100 + i) {
        return false;
      }
      uint64_t id = 0;
      void * back = nullptr;
      if (grheap_id_of(d.w.heap, own[i], &id) != GRHEAP_OK ||
          grheap_object_of_id(d.w.heap, id, &back) != GRHEAP_OK || back != own[i] ||
          id != i + 1u) {
        return false;
      }
    }
    return own[0]->a == own[1];
  }
};

std::vector<unsigned char> bytes_of(const GRHEAP_Image * image) {
  size_t n = 0;
  const auto * b = static_cast<const unsigned char *>(grheap_image_bytes(image, &n));
  return std::vector<unsigned char>(b, b + n);
}

} // namespace

TEST(Subgraph, MergesIntoALiveHeapLinkedToTheDestinationsExternals) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  // r1, n2, both weak cells, the ephemeron and its value: not the outside
  // node, not the atoms.
  EXPECT_EQ(grheap_image_object_count(t.image), 6u);
  EXPECT_EQ(grheap_image_root_count(t.image), 5u);

  Dest dst;
  GRHEAP_RestoreEnv env = merge_env(&dst.d.atoms);
  void * roots[5] = {};
  ASSERT_EQ(grheap_image_instantiate_subgraph(dst.d.w.heap, t.image, &env, resolve_atom, roots, 5), GRHEAP_OK);
  for (void * r : roots) {
    dst.d.hold(r);
  }
  auto * r1 = static_cast<Node *>(roots[0]);
  EXPECT_EQ(roots[4], roots[0]) << "a root stated twice is one object";
  ASSERT_EQ(r1->id, 1u);
  auto * n2 = static_cast<Node *>(r1->a);
  ASSERT_NE(n2, nullptr);
  EXPECT_EQ(n2->id, 2u);
  EXPECT_EQ(n2->a, r1);
  EXPECT_EQ(r1->b, dst.d.atoms.by_name["x"]) << "the destination's atom, by name";
  EXPECT_EQ(n2->b, dst.d.atoms.by_name["y"]);
  EXPECT_EQ(static_cast<WCell *>(roots[1])->target, dst.d.atoms.by_name["x"])
      << "a weak slot to an external is kept, by name";
  EXPECT_EQ(static_cast<WCell *>(roots[2])->target, nullptr)
      << "a weak slot to an object outside the subgraph is cleared";
  auto * eph = static_cast<Eph *>(roots[3]);
  EXPECT_EQ(eph->key, dst.d.atoms.by_name["y"]);
  ASSERT_NE(eph->value, nullptr) << "an external key holds its value";
  EXPECT_EQ(static_cast<Node *>(eph->value)->id, 3u);

  // Fresh IDs after the heap's own, the hashes the source answered with.
  uint64_t id1 = 0, id2 = 0;
  ASSERT_EQ(grheap_id_of(dst.d.w.heap, r1, &id1), GRHEAP_OK);
  ASSERT_EQ(grheap_id_of(dst.d.w.heap, n2, &id2), GRHEAP_OK);
  EXPECT_GT(id1, dst.own.size());
  EXPECT_GT(id2, dst.own.size());
  EXPECT_NE(id1, id2);
  void * back = nullptr;
  ASSERT_EQ(grheap_object_of_id(dst.d.w.heap, id2, &back), GRHEAP_OK);
  EXPECT_EQ(back, n2);
  EXPECT_EQ(dst.d.hash(r1), src.h1);
  EXPECT_EQ(dst.d.hash(n2), src.h2);
  ASSERT_NE(src.h1, src.h2);

  // The heap's own objects are untouched, and a collection keeps everything.
  EXPECT_TRUE(dst.own_intact());
  ASSERT_EQ(grheap_collect(dst.d.w.heap), GRHEAP_OK);
  EXPECT_TRUE(dst.own_intact());
  EXPECT_EQ(r1->a, n2);
  EXPECT_EQ(dst.d.hash(r1), src.h1) << "the hash survives a collection";

  // A retake from the destination is the same image, byte for byte.
  void * again_roots[] = {r1, roots[1], roots[2], eph, r1};
  GRHEAP_SubgraphEnv senv = GRHEAP_SUBGRAPH_ENV_INIT(is_external, &dst.d.atoms);
  Taken again;
  ASSERT_EQ(grheap_image_take_subgraph(dst.d.w.heap, again_roots, 5, &senv, nullptr,
                &again.image),
      GRHEAP_OK);
  EXPECT_EQ(bytes_of(again.image), bytes_of(t.image));

  // An object asked for its first ID after the merge numbers on from it.
  uint64_t later = 0;
  ASSERT_EQ(grheap_id_of(dst.d.w.heap, eph, &later), GRHEAP_OK);
  EXPECT_GT(later, std::max(id1, id2));
}

TEST(Subgraph, AMergedObjectKeepsItsHashThroughAWholeHeapImage) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  // A destination with nothing of its own but root slots in a box, so that it
  // can be imaged whole.
  WordBox box;
  WorldConfig cfg = unmoved();
  cfg.torture = 0;
  HeapWorld one(cfg);
  ASSERT_EQ(grcore_context_add_root_source(one.ctx, &kWordSource, &box), GRCORE_OK);
  Atoms atoms;
  atoms.heap = one.heap;
  box.words.assign(3, 0);
  box.words[1] = addr(atoms.make("x"));
  box.words[2] = addr(atoms.make("y"));
  void * pad = new_node(one.heap, 50);
  uint64_t pad_id = 0;
  ASSERT_EQ(grheap_id_of(one.heap, pad, &pad_id), GRHEAP_OK); // shifts the numbering
  GRHEAP_RestoreEnv env = merge_env(&atoms);
  void * roots[5] = {};
  ASSERT_EQ(grheap_image_instantiate_subgraph(one.heap, t.image, &env, resolve_atom, roots, 5), GRHEAP_OK);
  box.words[0] = addr(roots[0]);
  uint64_t h = 0;
  ASSERT_EQ(grheap_identity_hash(one.heap, roots[0], &h), GRHEAP_OK);
  ASSERT_EQ(h, src.h1);
  Taken whole;
  ASSERT_EQ(grheap_image_take(one.heap, nullptr, &whole.image), GRHEAP_OK);

  // Into a fresh heap, whole: the merged object's hash goes with it.
  WordBox box2;
  box2.words.assign(3, 0);
  HeapWorld two(cfg);
  ASSERT_EQ(grcore_context_add_root_source(two.ctx, &kWordSource, &box2), GRCORE_OK);
  GRHEAP_RestoreEnv wenv = GRHEAP_RESTORE_ENV_INIT(resolve_type, nullptr);
  ASSERT_EQ(grheap_image_instantiate(two.heap, whole.image, &wenv), GRHEAP_OK);
  void * r1 = reinterpret_cast<void *>(static_cast<uintptr_t>(box2.words[0]));
  ASSERT_EQ(grheap_identity_hash(two.heap, r1, &h), GRHEAP_OK);
  EXPECT_EQ(h, src.h1);
}

TEST(Subgraph, EveryRefusalLeavesTheHeapAsItWas) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  Dest dst;
  GRHEAP_Heap * heap = dst.d.w.heap;
  const std::vector<uint64_t> before = dst.d.promise();
  void * const real_y = dst.d.atoms.by_name["y"];
  void * roots[5] = {};
  auto unchanged = [&](const char * what) {
    EXPECT_EQ(dst.d.promise(), before) << what;
    EXPECT_TRUE(dst.own_intact()) << what;
    EXPECT_EQ(roots[0], nullptr) << what << ": out_roots written on failure";
  };

  // A name the destination does not have, named in the failure record.
  dst.d.atoms.by_name.erase("y");
  GRHEAP_RestoreEnv env = merge_env(&dst.d.atoms);
  EXPECT_EQ(grheap_image_instantiate_subgraph(heap, t.image, &env, resolve_atom, roots, 5), GRHEAP_ERR_INVALID);
  GRHEAP_ImageFailure f;
  ASSERT_EQ(grheap_image_failure(heap, &f), GRHEAP_OK);
  ASSERT_NE(f.external, nullptr);
  EXPECT_EQ(std::string(f.external, f.external_length), "y");
  unchanged("an unresolved name");

  // A resolver answering with something that is not a live object of the heap.
  int stack_thing = 0;
  dst.d.atoms.by_name["y"] = &stack_thing;
  EXPECT_EQ(grheap_image_instantiate_subgraph(heap, t.image, &env, resolve_atom, roots, 5), GRHEAP_ERR_INVALID);
  unchanged("a resolved address outside the heap");

  // No resolver for an image that has externals.
  dst.d.atoms.by_name["y"] = real_y;
  EXPECT_EQ(grheap_image_instantiate_subgraph(heap, t.image, &env, nullptr, roots, 5),
      GRHEAP_ERR_INVALID);
  unchanged("no resolve_external");

  // The wrong root count, with every name resolving.
  dst.d.atoms.by_name["y"] = real_y;
  EXPECT_EQ(grheap_image_instantiate_subgraph(heap, t.image, &env, resolve_atom, roots, 4), GRHEAP_ERR_INVALID);
  unchanged("a root count other than the image's");

  // Each kind of image goes only through its own call.
  EXPECT_EQ(grheap_image_instantiate(heap, t.image, &env), GRHEAP_ERR_INVALID);
  unchanged("a subgraph through the whole-heap call");
  {
    WordBox box;
    HeapWorld whole_src(unmoved());
    ASSERT_EQ(grcore_context_add_root_source(whole_src.ctx, &kWordSource, &box), GRCORE_OK);
    Taken whole;
    ASSERT_EQ(grheap_image_take(whole_src.heap, nullptr, &whole.image), GRHEAP_OK);
    EXPECT_EQ(grheap_image_instantiate_subgraph(heap, whole.image, &env, resolve_atom, roots, 0),
        GRHEAP_ERR_INVALID);
    unchanged("a whole heap through the merge");
  }
}

TEST(Subgraph, AHookThatRefusesAfterTheCellsExistRemovesOnlyWhatTheMergeMade) {
  World s;
  Node * a = s.node(12, &kPicky);
  Node * b = s.node(13, &kPicky);
  s.link(a, &a->a, b);
  (void)s.hash(a);
  (void)s.hash(b);
  void * roots[] = {a};
  Taken t;
  ASSERT_EQ(grheap_image_take_subgraph(s.w.heap, roots, 1, nullptr, nullptr, &t.image), GRHEAP_OK);

  Dest dst;
  const std::vector<uint64_t> before = dst.d.promise();
  destroyed_log().clear();
  GRHEAP_RestoreEnv env = merge_env(&dst.d.atoms);
  void * out[1] = {};
  EXPECT_EQ(grheap_image_instantiate_subgraph(dst.d.w.heap, t.image, &env, resolve_atom, out, 1),
      GRHEAP_ERR_INVALID);
  EXPECT_EQ(dst.d.promise(), before);
  EXPECT_TRUE(dst.own_intact());
  for (uint64_t id = 100; id < 105; id++) {
    EXPECT_FALSE(destroyed(id)) << id;
  }
  // The same image into the same heap, with the hook content, succeeds: the
  // failure left nothing behind to collide with.
  World ok;
  Node * c = ok.node(12, &kPicky);
  void * r2[] = {c};
  Taken t2;
  ASSERT_EQ(grheap_image_take_subgraph(ok.w.heap, r2, 1, nullptr, nullptr, &t2.image), GRHEAP_OK);
  ASSERT_EQ(grheap_image_instantiate_subgraph(dst.d.w.heap, t2.image, &env, resolve_atom, out, 1), GRHEAP_OK);
  dst.d.hold(out[0]);
  EXPECT_EQ(static_cast<Node *>(out[0])->id, 12u);
}

TEST(Subgraph, TheTakeRefusesWhatCannotMerge) {
  Source src;
  GRHEAP_Heap * heap = src.s.w.heap;
  GRHEAP_SubgraphEnv env = GRHEAP_SUBGRAPH_ENV_INIT(is_external, &src.s.atoms);
  Taken t;
  void * atom_root[] = {src.s.atoms.by_name["x"]};
  EXPECT_EQ(grheap_image_take_subgraph(heap, atom_root, 1, &env, nullptr, &t.image),
      GRHEAP_ERR_INVALID)
      << "an external root";
  int not_heap = 0;
  void * bad_root[] = {&not_heap};
  EXPECT_EQ(grheap_image_take_subgraph(heap, bad_root, 1, &env, nullptr, &t.image),
      GRHEAP_ERR_INVALID);
  void * r[] = {src.r1};
  EXPECT_EQ(grheap_image_take_subgraph(heap, r, 0, &env, nullptr, &t.image), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_image_take_subgraph(heap, nullptr, 1, &env, nullptr, &t.image),
      GRHEAP_ERR_INVALID);
  GRHEAP_SubgraphEnv short_env = env;
  short_env.size = sizeof(size_t);
  EXPECT_EQ(grheap_image_take_subgraph(heap, r, 1, &short_env, nullptr, &t.image),
      GRHEAP_ERR_INVALID);
  EXPECT_EQ(t.image, nullptr);

  // Two atoms with one name would become one object.
  std::strcpy(static_cast<Atom *>(src.s.atoms.by_name["y"])->name, "x");
  EXPECT_EQ(grheap_image_take_subgraph(heap, r, 1, &env, nullptr, &t.image), GRHEAP_ERR_INVALID);
  GRHEAP_ImageFailure f;
  ASSERT_EQ(grheap_image_failure(heap, &f), GRHEAP_OK);
  ASSERT_NE(f.reason, nullptr);
  EXPECT_NE(std::strstr(f.reason, "one name"), nullptr) << f.reason;
  // An empty name.
  static_cast<Atom *>(src.s.atoms.by_name["y"])->name[0] = '\0';
  EXPECT_EQ(grheap_image_take_subgraph(heap, r, 1, &env, nullptr, &t.image), GRHEAP_ERR_INVALID);
  EXPECT_EQ(t.image, nullptr);
  // The control: with distinct names it is taken.
  std::strcpy(static_cast<Atom *>(src.s.atoms.by_name["y"])->name, "y");
  ASSERT_EQ(grheap_image_take_subgraph(heap, r, 1, &env, nullptr, &t.image), GRHEAP_OK);
}

TEST(Subgraph, WithNoExternalTestTheAtomsAreCopied) {
  Source src;
  void * r[] = {src.r1};
  Taken t;
  ASSERT_EQ(grheap_image_take_subgraph(src.s.w.heap, r, 1, nullptr, nullptr, &t.image), GRHEAP_OK);
  EXPECT_EQ(grheap_image_object_count(t.image), 4u) << "r1, n2 and both atoms";
  Dest dst;
  GRHEAP_RestoreEnv env = GRHEAP_RESTORE_ENV_INIT(resolve_type, nullptr);
  void * out[1] = {};
  // No externals, so no resolver is needed.
  ASSERT_EQ(grheap_image_instantiate_subgraph(dst.d.w.heap, t.image, &env, nullptr, out, 1),
      GRHEAP_OK);
  dst.d.hold(out[0]);
  auto * r1 = static_cast<Node *>(out[0]);
  EXPECT_NE(r1->b, dst.d.atoms.by_name["x"]) << "a copy, not the destination's";
  EXPECT_STREQ(static_cast<Atom *>(r1->b)->name, "x");
}

TEST(Subgraph, TheImageHoldsNoAddressOfTheSource) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  std::vector<unsigned char> b = bytes_of(t.image);
  std::vector<uint64_t> addrs;
  for (void * p : src.s.slots) {
    addrs.push_back(addr(p));
  }
  for (size_t i = 0; i + sizeof(void *) <= b.size(); i++) {
    uint64_t w = 0;
    std::memcpy(&w, &b[i], sizeof(void *));
    for (uint64_t a : addrs) {
      ASSERT_NE(w, a) << "an address at byte " << i;
    }
  }
}

TEST(Subgraph, HostileBytesAreRefusedAndNeverMerge) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  const std::vector<unsigned char> good = bytes_of(t.image);
  Dest dst;
  GRHEAP_RestoreEnv env = merge_env(&dst.d.atoms);
  // Every truncation, and every byte flipped: refused, or read and merged
  // into a heap that collects cleanly, never a crash.
  int merged = 0;
  for (size_t n = 0; n < good.size(); n++) {
    GRHEAP_Image * img = nullptr;
    EXPECT_NE(grheap_image_from_bytes(good.data(), n, nullptr, &img, nullptr), GRHEAP_OK) << n;
  }
  for (size_t i = 0; i < good.size(); i++) {
    std::vector<unsigned char> bad = good;
    bad[i] ^= 0x5A;
    GRHEAP_Image * img = nullptr;
    if (grheap_image_from_bytes(bad.data(), bad.size(), nullptr, &img, nullptr) != GRHEAP_OK) {
      continue;
    }
    void * roots[5] = {};
    const std::vector<uint64_t> pre = dst.d.promise();
    GRHEAP_Result r = grheap_image_instantiate_subgraph(dst.d.w.heap, img, &env, resolve_atom, roots, 5);
    if (r == GRHEAP_OK) {
      merged++;
    } else {
      EXPECT_EQ(dst.d.promise(), pre) << "a refused merge at byte " << i;
    }
    grheap_image_release(img);
    ASSERT_EQ(grheap_collect(dst.d.w.heap), GRHEAP_OK);
    EXPECT_TRUE(dst.own_intact()) << i;
  }
  EXPECT_GT(merged, 0) << "the control: payload bytes are free to change";
}

TEST(Subgraph, AnExternalIndexPastTheTableIsCorrupt) {
  Source src;
  Taken t;
  ASSERT_EQ(src.take(&t.image), GRHEAP_OK);
  std::vector<unsigned char> b = bytes_of(t.image);
  // The header's externals count is its field 19 (index 18), after the
  // prefix; reading the count back is the control that this is the field.
  size_t prefix = 8 + 2 + 2 + 1 + b[12] + 1;
  prefix += b[prefix - 1];
  uint64_t nexternals = 0;
  std::memcpy(&nexternals, &b[prefix + 18 * 8], 8);
  ASSERT_EQ(nexternals, 2u);
  // Every slot record naming an external gets index 2.
  uint64_t slots_off = 0, nslots = 0;
  std::memcpy(&slots_off, &b[prefix + 10 * 8], 8);
  std::memcpy(&nslots, &b[prefix + 6 * 8], 8);
  size_t rewritten = 0;
  for (uint64_t k = 0; k < nslots; k++) {
    unsigned char * rec = &b[slots_off + k * 16];
    uint32_t kind = 0;
    std::memcpy(&kind, rec + 8, 4);
    if ((kind & 4u) != 0) {
      uint32_t past = 2;
      std::memcpy(rec + 4, &past, 4);
      rewritten++;
    }
  }
  ASSERT_GT(rewritten, 0u);
  GRHEAP_Image * img = nullptr;
  EXPECT_EQ(grheap_image_from_bytes(b.data(), b.size(), nullptr, &img, nullptr),
      GRHEAP_ERR_CORRUPT);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
