/**
 * @file
 *
 * Collection reports and the clock (RH-10): a report at each edge of every
 * collection, its reason and kind, its counts against the statistics, the
 * duration by the host's clock, and what a report function may do.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <cstring>
#include <vector>

namespace {

/* Every report a heap gave, and what the report function could do. */
struct Log {
  std::vector<GRHEAP_CollectionReport> reports;
  GRHEAP_Heap * heap = nullptr; // set once made: the function tries it
  std::vector<GRHEAP_Result> alloc_inside;
  std::vector<uint64_t> collections_seen;
  std::vector<GRHEAP_CollectionReport> ends() const {
    std::vector<GRHEAP_CollectionReport> e;
    for (const auto & r : reports) {
      if (r.phase == GRHEAP_COLLECTION_END) {
        e.push_back(r);
      }
    }
    return e;
  }
};

void record(const GRHEAP_CollectionReport * report, void * user) {
  auto * log = static_cast<Log *>(user);
  EXPECT_EQ(report->size, sizeof(GRHEAP_CollectionReport));
  log->reports.push_back(*report);
  if (log->heap != nullptr) {
    void * p = nullptr;
    log->alloc_inside.push_back(grheap_alloc(log->heap, &kLeaf, &p));
    GRHEAP_Stats st;
    EXPECT_EQ(grheap_stats(log->heap, &st), GRHEAP_OK);
    log->collections_seen.push_back(st.collections);
  }
}

/* A clock that advances 1000 at each read. */
uint64_t ticking(void * user) {
  auto * now = static_cast<uint64_t *>(user);
  *now += 1000;
  return *now;
}

WorldConfig reported(Log & log, WorldConfig config = steady()) {
  config.report = record;
  config.report_user = &log;
  return config;
}

/* Allocates `n` leaves no root holds. */
void garbage(HeapWorld & w, int n) {
  for (int i = 0; i < n; i++) {
    void * p;
    ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &p), GRHEAP_OK);
  }
}

/* The two reports of the collection that ended last, checked as a pair. */
void check_pair(const Log & log, GRHEAP_CollectionReason reason) {
  ASSERT_GE(log.reports.size(), 2u);
  const auto & start = log.reports[log.reports.size() - 2];
  const auto & end = log.reports.back();
  EXPECT_EQ(start.phase, GRHEAP_COLLECTION_START);
  EXPECT_EQ(end.phase, GRHEAP_COLLECTION_END);
  EXPECT_EQ(start.reason, reason);
  EXPECT_EQ(end.reason, reason);
  EXPECT_EQ(start.sequence, end.sequence);
  EXPECT_EQ(start.live_objects_after, 0u);
  EXPECT_EQ(start.objects_freed, 0u);
  EXPECT_EQ(start.duration_ns, 0u);
  EXPECT_EQ(end.live_objects_before, start.live_objects_before);
  EXPECT_EQ(end.live_bytes_before, start.live_bytes_before);
}

/* A weak cell whose only slot is weak. */
const GRHEAP_WeakSpec kWeakSpec = {GRHEAP_WEAK_CELL, 0, 0, 0, false, nullptr};
const GRHEAP_Type kWeakLeaf = GRHEAP_TYPE_INIT("weak", sizeof(void *), nullptr, nullptr, &kWeakSpec,
    nullptr, nullptr);

/* An ephemeron: a weak key and the value it keeps. */
struct Eph {
  void * key;
  void * value;
};
const GRHEAP_WeakSpec kEphSpec = {GRHEAP_EPHEMERON, 0, offsetof(Eph, key), offsetof(Eph, value), false, nullptr};
const GRHEAP_Type kEph = GRHEAP_TYPE_INIT("eph", sizeof(Eph), nullptr, nullptr, &kEphSpec, nullptr, nullptr);

/* A report function that reads the clock itself, as a host timing its own
 * handling would. */
struct Timed {
  Log log;
  uint64_t now = 0;
};
void record_and_tick(const GRHEAP_CollectionReport * report, void * user) {
  auto * t = static_cast<Timed *>(user);
  t->log.reports.push_back(*report);
  (void)ticking(&t->now);
  (void)ticking(&t->now);
  (void)ticking(&t->now);
}

} // namespace

TEST(Report, TheDurationLeavesOutTheReportFunctions) {
  Timed t;
  WorldConfig config = steady();
  config.report = record_and_tick;
  config.report_user = &t;
  config.clock = ticking;
  config.clock_user = &t.now;
  HeapWorld w(config);
  garbage(w, 2);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  ASSERT_EQ(t.log.ends().size(), 1u);
  // The functions read the clock three times each; the heap twice, between them.
  EXPECT_EQ(t.now, 8000u);
  EXPECT_EQ(t.log.ends()[0].duration_ns, 1000u);
}

TEST(Report, TheOptionsHoldTheFunctionsAndRefuseNull) {
  GRHEAP_Options * o = nullptr;
  ASSERT_EQ(grheap_options_create(nullptr, &o), GRHEAP_OK);
  GRHEAP_CollectionReportFn fn = record;
  void * user = &fn;
  GRHEAP_ClockFn clock = ticking;
  ASSERT_EQ(grheap_options_get_collection_report(o, &fn, &user), GRHEAP_OK);
  EXPECT_EQ(fn, nullptr) << "none by default";
  EXPECT_EQ(user, nullptr);
  ASSERT_EQ(grheap_options_get_clock(o, &clock, &user), GRHEAP_OK);
  EXPECT_EQ(clock, nullptr);
  int a = 0;
  int b = 0;
  ASSERT_EQ(grheap_options_set_collection_report(o, record, &a), GRHEAP_OK);
  ASSERT_EQ(grheap_options_set_clock(o, ticking, &b), GRHEAP_OK);
  ASSERT_EQ(grheap_options_get_collection_report(o, &fn, &user), GRHEAP_OK);
  EXPECT_EQ(fn, record);
  EXPECT_EQ(user, &a);
  ASSERT_EQ(grheap_options_get_clock(o, &clock, &user), GRHEAP_OK);
  EXPECT_EQ(clock, ticking);
  EXPECT_EQ(user, &b);
  EXPECT_EQ(grheap_options_get_collection_report(o, nullptr, nullptr), GRHEAP_OK);
  EXPECT_EQ(grheap_options_get_clock(o, nullptr, nullptr), GRHEAP_OK);
  EXPECT_EQ(grheap_options_set_collection_report(nullptr, record, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_options_set_clock(nullptr, ticking, nullptr), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_options_get_collection_report(nullptr, &fn, &user), GRHEAP_ERR_INVALID);
  EXPECT_EQ(grheap_options_get_clock(nullptr, &clock, &user), GRHEAP_ERR_INVALID);
  grheap_options_destroy(o);
}

TEST(Report, AnExplicitCollectionReportsBothEdgesAndItsCountsMatchTheStatistics) {
  Log log;
  uint64_t now = 0;
  WorldConfig config = reported(log, steady());
  config.auto_collect = false;
  config.clock = ticking;
  config.clock_user = &now;
  HeapWorld w(config);
  void * kept = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &kept), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &kept), GRHEAP_OK);
  garbage(w, 37);
  GRHEAP_Stats before = w.stats();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  GRHEAP_Stats after = w.stats();
  ASSERT_EQ(log.reports.size(), 2u);
  check_pair(log, GRHEAP_COLLECTION_EXPLICIT);
  const auto & start = log.reports[0];
  const auto & end = log.reports[1];
  EXPECT_EQ(start.kind, GRHEAP_COLLECTION_FULL);
  EXPECT_EQ(end.kind, GRHEAP_COLLECTION_FULL);
  EXPECT_EQ(end.sequence, after.collections);
  EXPECT_EQ(end.sequence, 1u);
  EXPECT_EQ(start.live_objects_before, before.live_objects);
  EXPECT_EQ(start.live_bytes_before, before.live_bytes);
  EXPECT_EQ(start.mapped_bytes_before, before.mapped_bytes);
  EXPECT_EQ(end.live_objects_after, after.live_objects);
  EXPECT_EQ(end.live_bytes_after, after.live_bytes);
  EXPECT_EQ(end.mapped_bytes_after, after.mapped_bytes);
  EXPECT_EQ(end.objects_freed, after.frees - before.frees);
  EXPECT_EQ(end.objects_freed, 37u);
  EXPECT_EQ(end.live_objects_after, 1u);
  EXPECT_EQ(end.weak_cleared, 0u);
  // Two reads, one after the start report and one before the end report.
  EXPECT_EQ(end.duration_ns, 1000u);
  EXPECT_EQ(now, 2000u);
  ASSERT_EQ(grheap_root_remove(w.heap, &kept), GRHEAP_OK);
}

TEST(Report, WithNoClockTheDurationIsZeroAndWithNoFunctionNothingIsRead) {
  {
    Log log;
    WorldConfig config = reported(log, steady());
    HeapWorld w(config);
    garbage(w, 3);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    ASSERT_EQ(log.ends().size(), 1u);
    EXPECT_EQ(log.ends()[0].duration_ns, 0u);
  }
  {
    uint64_t now = 0;
    WorldConfig config = steady();
    config.clock = ticking;
    config.clock_user = &now;
    HeapWorld w(config);
    garbage(w, 3);
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    EXPECT_EQ(now, 0u) << "a clock with no report function is never read";
  }
}

TEST(Report, EveryReasonIsReported) {
  // Threshold.
  {
    Log log;
    WorldConfig config = reported(log, steady());
    config.threshold = 1024;
    HeapWorld w(config);
    for (int i = 0; i < 500 && log.reports.empty(); i++) {
      garbage(w, 1);
    }
    ASSERT_EQ(log.reports.size(), 2u);
    check_pair(log, GRHEAP_COLLECTION_THRESHOLD);
  }
  // Torture, at an allocation and at a declared point.
  {
    Log log;
    WorldConfig config = reported(log, steady());
    config.torture = 1;
    HeapWorld w(config);
    garbage(w, 1);
    ASSERT_EQ(log.reports.size(), 2u);
    check_pair(log, GRHEAP_COLLECTION_TORTURE);
    ASSERT_EQ(grheap_gc_point(w.heap, GRHEAP_GC_POINT_CALL_OUT), GRHEAP_OK);
    ASSERT_EQ(log.reports.size(), 4u);
    check_pair(log, GRHEAP_COLLECTION_TORTURE);
  }
  // Retry: a block that cannot be mapped once.
  {
    Log log;
    WorldConfig config = reported(log, steady());
    config.auto_collect = false;
    HeapWorld w(config);
    w.pages.fail_next = 1;
    garbage(w, 1);
    ASSERT_EQ(log.reports.size(), 2u);
    check_pair(log, GRHEAP_COLLECTION_RETRY);
  }
  // Reclaim: a poll over the memory budget.
  {
    Log log;
    WorldConfig config = reported(log, steady());
    config.memory = 100000;
    config.reserve = 400000;
    config.auto_collect = false;
    HeapWorld w(config);
    while (grcore_context_memory_in_use(w.ctx) <= 100000) {
      garbage(w, 1);
    }
    ASSERT_TRUE(log.reports.empty());
    GRCORE_Outcome outcome;
    Fn fn{[&](GRCORE_Context * c) {
      (void)GRCORE_POLL(c);
      return GRCORE_STEP_FINISHED;
    }};
    ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
    ASSERT_EQ(log.reports.size(), 2u);
    check_pair(log, GRHEAP_COLLECTION_RECLAIM);
    EXPECT_GT(log.reports.back().objects_freed, 0u);
  }
  // Mark torture: the collection that ends a cycle.
  {
    Log log;
    WorldConfig config = reported(log, steady());
    config.mark_torture = GRHEAP_MARK_TORTURE_COUNT;
    config.verify = 0;
    HeapWorld w(config);
    // Allocations are GC points too: a short heap finishes a cycle in a few.
    garbage(w, 4);
    for (int i = 0; i < 10000 && log.reports.empty(); i++) {
      ASSERT_EQ(grheap_gc_point(w.heap, GRHEAP_GC_POINT_CALL_OUT), GRHEAP_OK);
    }
    ASSERT_GE(log.reports.size(), 2u);
    EXPECT_EQ(log.reports.size(), 2 * w.stats().mark_cycles) << "one collection per cycle";
    for (const auto & r : log.reports) {
      EXPECT_EQ(r.reason, GRHEAP_COLLECTION_MARK_TORTURE);
    }
    check_pair(log, GRHEAP_COLLECTION_MARK_TORTURE);
  }
}

TEST(Report, ATorturingPollAskedToReclaimReportsTheReclaim) {
  GRCORE_Outcome outcome;
  Fn fn{[&](GRCORE_Context * c) {
    (void)GRCORE_POLL(c);
    return GRCORE_STEP_FINISHED;
  }};
  Log tlog;
  WorldConfig tconfig = reported(tlog, steady());
  tconfig.memory = 100000;
  tconfig.reserve = 400000;
  tconfig.auto_collect = false;
  tconfig.torture = 1;
  HeapWorld t(tconfig);
  // Under torture every allocation collects; keep what is allocated rooted so
  // the overage survives.
  std::vector<void *> held;
  held.reserve(20000);
  void * head = nullptr;
  ASSERT_EQ(grheap_root_add(t.heap, &head), GRHEAP_OK);
  while (grcore_context_memory_in_use(t.ctx) <= 100000) {
    void * p;
    ASSERT_EQ(grheap_alloc(t.heap, &kPlainNode, &p), GRHEAP_OK);
    ASSERT_EQ(grheap_store(t.heap, p, &static_cast<Node *>(p)->a, head), GRHEAP_OK);
    head = p;
  }
  ASSERT_TRUE(grcore_context_request_pending(t.ctx, GRCORE_REQUEST_MEMORY));
  size_t before = tlog.reports.size();
  ASSERT_EQ(grcore_run(t.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  ASSERT_GE(tlog.reports.size(), before + 2);
  EXPECT_EQ(tlog.reports[before].reason, GRHEAP_COLLECTION_RECLAIM)
      << "a poll that tortures and reclaims reports the reclaim";
  ASSERT_EQ(grheap_root_remove(t.heap, &head), GRHEAP_OK);
}

TEST(Report, ADeterministicHeapReportsWhetherItDecided) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.trigger = GRHEAP_TRIGGER_ALLOCATED;
  config.threshold = 1024;
  config.memory = 100000;
  config.reserve = 400000;
  HeapWorld w(config);
  // An explicit collection is a deciding point.
  garbage(w, 3);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  check_pair(log, GRHEAP_COLLECTION_EXPLICIT);
  EXPECT_EQ(log.reports[0].kind, GRHEAP_COLLECTION_DECIDING);
  EXPECT_EQ(log.reports[1].kind, GRHEAP_COLLECTION_DECIDING);
  EXPECT_EQ(w.stats().deciding_collections, 1u);
  // The allocation trigger is one too.
  for (int i = 0; i < 500 && log.reports.size() == 2; i++) {
    garbage(w, 1);
  }
  ASSERT_EQ(log.reports.size(), 4u);
  check_pair(log, GRHEAP_COLLECTION_THRESHOLD);
  EXPECT_EQ(log.reports.back().kind, GRHEAP_COLLECTION_DECIDING);
}

TEST(Report, ADeterministicPollThatReclaimsDoesNotDecide) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.trigger = GRHEAP_TRIGGER_ALLOCATED;
  config.auto_collect = false;
  config.memory = 100000;
  config.reserve = 400000;
  HeapWorld w(config);
  while (grcore_context_memory_in_use(w.ctx) <= 100000) {
    garbage(w, 1);
  }
  ASSERT_TRUE(log.reports.empty());
  GRCORE_Outcome outcome;
  Fn fn{[&](GRCORE_Context * c) {
    (void)GRCORE_POLL(c);
    return GRCORE_STEP_FINISHED;
  }};
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  ASSERT_EQ(log.reports.size(), 2u);
  check_pair(log, GRHEAP_COLLECTION_RECLAIM);
  EXPECT_EQ(log.reports[0].kind, GRHEAP_COLLECTION_HOLDING);
  EXPECT_EQ(log.reports[1].kind, GRHEAP_COLLECTION_HOLDING);
  EXPECT_EQ(w.stats().deciding_collections, 0u);
}

TEST(Report, AReclaimIsReportedAsOneAndSaysWhetherItDecided) {
  for (bool deterministic : {false, true}) {
    Log log;
    WorldConfig config = reported(log, steady());
    config.auto_collect = false;
    if (deterministic) {
      config.trigger = GRHEAP_TRIGGER_ALLOCATED;
    }
    HeapWorld w(config);
    garbage(w, 5);
    ASSERT_EQ(grheap_reclaim(w.heap), GRHEAP_OK);
    ASSERT_EQ(log.reports.size(), 2u);
    check_pair(log, GRHEAP_COLLECTION_RECLAIM);
    GRHEAP_CollectionKind kind =
        deterministic ? GRHEAP_COLLECTION_HOLDING : GRHEAP_COLLECTION_FULL;
    EXPECT_EQ(log.reports[0].kind, kind);
    EXPECT_EQ(log.reports[1].kind, kind);
    EXPECT_EQ(log.reports[1].objects_freed, 5u);
  }
}

TEST(Report, ADecidingCollectionThatCannotKeepThePreciseMarksReportsThatItHeld) {
  bool saw_no_memory = false;
  bool saw_deciding = false;
  for (long n = 1; n < 40; n++) {
    Log log;
    WorldConfig config = reported(log, steady());
    config.trigger = GRHEAP_TRIGGER_ALLOCATED;
    config.auto_collect = false;
    HeapWorld w(config);
    garbage(w, 3);
    uint64_t deciding = w.stats().deciding_collections;
    w.allocator.fail_at = w.allocator.calls + n;
    ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
    w.allocator.fail_at = 0;
    ASSERT_EQ(log.reports.size(), 2u) << n;
    EXPECT_EQ(log.reports[0].kind, GRHEAP_COLLECTION_DECIDING) << "asked to decide";
    GRHEAP_CollectionKind kind = log.reports[1].kind;
    bool decided = w.stats().deciding_collections == deciding + 1;
    if (kind == GRHEAP_COLLECTION_HOLDING_NO_MEMORY) {
      saw_no_memory = true;
      EXPECT_FALSE(decided) << n;
    } else {
      EXPECT_EQ(kind, GRHEAP_COLLECTION_DECIDING) << n;
      EXPECT_TRUE(decided) << n;
      if (n > 1 && saw_no_memory) {
        saw_deciding = true;
        break;
      }
    }
  }
  EXPECT_TRUE(saw_no_memory) << "no injected failure reached the precise copy";
  EXPECT_TRUE(saw_deciding) << "the sweep never got past the precise copy";
}

TEST(Report, AWeakSlotClearedIsCounted) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.auto_collect = false;
  HeapWorld w(config);
  void * cell = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &cell), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kWeakLeaf, &cell), GRHEAP_OK);
  void * target = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &target), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, cell, static_cast<void **>(cell), target), GRHEAP_OK);
  GRHEAP_Stats before = w.stats();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  GRHEAP_Stats after = w.stats();
  ASSERT_EQ(log.ends().size(), 1u);
  EXPECT_EQ(log.ends()[0].weak_cleared, 1u);
  EXPECT_EQ(log.ends()[0].weak_cleared,
      (after.weak_cleared + after.ephemerons_cleared) - (before.weak_cleared + before.ephemerons_cleared));
  ASSERT_EQ(grheap_root_remove(w.heap, &cell), GRHEAP_OK);
}

TEST(Report, AnEphemeronClearedIsCounted) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.auto_collect = false;
  HeapWorld w(config);
  void * eph = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &eph), GRHEAP_OK);
  ASSERT_EQ(grheap_alloc(w.heap, &kEph, &eph), GRHEAP_OK);
  void * key = nullptr;
  ASSERT_EQ(grheap_alloc(w.heap, &kLeaf, &key), GRHEAP_OK);
  ASSERT_EQ(grheap_store(w.heap, eph, &static_cast<Eph *>(eph)->key, key), GRHEAP_OK);
  GRHEAP_Stats before = w.stats();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  GRHEAP_Stats after = w.stats();
  ASSERT_EQ(after.ephemerons_cleared - before.ephemerons_cleared, 1u);
  ASSERT_EQ(log.ends().size(), 1u);
  EXPECT_EQ(log.ends()[0].weak_cleared, 1u);
  ASSERT_EQ(grheap_root_remove(w.heap, &eph), GRHEAP_OK);
}

TEST(Report, TheFunctionRunsWithTheHeapBusyAndMayReadItsStatistics) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.auto_collect = false;
  HeapWorld w(config);
  log.heap = w.heap;
  garbage(w, 2);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  ASSERT_EQ(log.alloc_inside.size(), 2u);
  EXPECT_EQ(log.alloc_inside[0], GRHEAP_ERR_INVALID) << "busy at the start";
  EXPECT_EQ(log.alloc_inside[1], GRHEAP_ERR_INVALID) << "busy at the end";
  EXPECT_EQ(log.collections_seen[0], 0u);
  EXPECT_EQ(log.collections_seen[1], 1u) << "the end sees the collection counted";
  log.heap = nullptr;
  void * p;
  EXPECT_EQ(grheap_alloc(w.heap, &kLeaf, &p), GRHEAP_OK) << "and not busy after";
}

TEST(Report, OverARunTheReportsAddUpToTheStatistics) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.threshold = 2048;
  HeapWorld w(config);
  void * head = nullptr;
  ASSERT_EQ(grheap_root_add(w.heap, &head), GRHEAP_OK);
  GRHEAP_Stats before = w.stats();
  for (int i = 0; i < 3000; i++) {
    void * p;
    ASSERT_EQ(grheap_alloc(w.heap, &kPlainNode, &p), GRHEAP_OK);
    if (i % 7 == 0) {
      ASSERT_EQ(grheap_store(w.heap, p, &static_cast<Node *>(p)->a, head), GRHEAP_OK);
      head = p;
    }
  }
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  GRHEAP_Stats after = w.stats();
  auto ends = log.ends();
  ASSERT_EQ(ends.size(), after.collections - before.collections);
  ASSERT_EQ(log.reports.size(), 2 * ends.size());
  uint64_t freed = 0;
  for (size_t i = 0; i < ends.size(); i++) {
    EXPECT_EQ(ends[i].sequence, before.collections + i + 1);
    EXPECT_EQ(log.reports[2 * i].phase, GRHEAP_COLLECTION_START);
    EXPECT_LE(ends[i].live_bytes_after, ends[i].live_bytes_before) << "nothing is allocated in a collection";
    EXPECT_EQ(ends[i].live_objects_before - ends[i].live_objects_after, ends[i].objects_freed);
    freed += ends[i].objects_freed;
  }
  EXPECT_EQ(freed, after.frees - before.frees);
  EXPECT_EQ(ends.back().live_objects_after, after.live_objects);
  ASSERT_EQ(grheap_root_remove(w.heap, &head), GRHEAP_OK);
}

TEST(Report, ACollectionThatReturnsBlocksReportsTheMappingShrink) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.auto_collect = false;
  HeapWorld w(config);
  garbage(w, 20000); // several blocks of leaves, none rooted
  GRHEAP_Stats before = w.stats();
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  GRHEAP_Stats after = w.stats();
  ASSERT_LT(after.mapped_bytes, before.mapped_bytes) << "empty blocks go back";
  ASSERT_EQ(log.ends().size(), 1u);
  EXPECT_EQ(log.ends()[0].mapped_bytes_before, before.mapped_bytes);
  EXPECT_EQ(log.ends()[0].mapped_bytes_after, after.mapped_bytes);
}

TEST(Report, AnArenaNeverReports) {
  Log log;
  WorldConfig config = reported(log, steady());
  config.mode = GRHEAP_MODE_ARENA;
  HeapWorld w(config);
  garbage(w, 50);
  ASSERT_EQ(grheap_collect(w.heap), GRHEAP_OK);
  ASSERT_EQ(grheap_reclaim(w.heap), GRHEAP_OK);
  EXPECT_TRUE(log.reports.empty());
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
