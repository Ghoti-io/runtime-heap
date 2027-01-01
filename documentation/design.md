# Design

**Status:** In progress. Describes what exists: a precise, non-moving,
stop-the-world mark and sweep collector attached to a `runtime-core` context,
with `gc_store`, registered roots, handles, pins and an arena mode, built to the
runtime stack's architecture decisions (AD-2, AD-3, AD-11, AD-12, AD-13, AD-14,
AD-16 to AD-21, AD-26; each is stated here where this library relies on it),
with weak cells, ephemerons, stable IDs and an identity
hash, the two verification instruments (GC torture and barrier-verify), the
barrier contract, CI, heap images (the heap's half of context snapshots), the
retention query and the relocation torture, a test-only mode that moves every
unpinned object at every collection.
What is still not here is listed at the end.

**It is built for 32-bit and 64-bit targets** (see "Slots on a 32-bit
target"). Besides the host, its own tests are run under qemu-user for i686
(32-bit), s390x (64-bit big-endian) and aarch64. A 32-bit big-endian target
is not among them yet.

## What this library is

`runtime-heap` is the collector. It owns the memory of the objects an engine or
a C embedder allocates, finds what is reachable from the roots a context
reports, and frees the rest. It knows no engine: an object is described to it
by a type (a name, a default size, an optional `trace`, an optional `destroy`),
and a value encoding is described to it as data (a tag test, a mask, a shift
and a base). It attaches to a `runtime-core` context through one
cardinality-one key in the poll's ACT phase, draws its pages from the
context's counting page provider and everything else from the context's
counting allocator, and dies with the context.

## Why its own library, not part of `runtime-core`

AD-3: "`gc` is its own library from day one." Two reasons carry it. The first
is the dependency direction (AD-1, AD-2): `core` never calls `gc`, so `gc`
cannot live inside it without `core` growing a layer of its own that knows
about objects. The second is the C embedder: a program that wants a collected
graph, with no engine and no frames, links `runtime-heap` and `runtime-core`'s
contexts and nothing else (`examples/cyclic_graph.c`). If the collector were
inside `core` that program would carry A, the frame protocol, for no reason.

The edge is enforced, not remembered. `make check-edges` fails on any include
of `runtime-core/a/` or of `runtime-core.h` (whose umbrella includes A) and on
any `NEEDED` entry that is not cutil, `runtime-core` or this library. A and B
ship in one shared object (AD-3), so the link line cannot tell them apart, and
the include rule is what holds the line.

**Rejected: inside `runtime-core`.** It would put a service in the kernel, and
it would make "the collector works without an engine" a property of a build
flag instead of a dependency graph.

**Rejected: a generic allocator interface that `core` calls.** The context
already hands out a counting page provider and allocator. Giving it a
collector hook would be the kernel calling a service (AD-1), when the poll
already lets the service be called instead (the ACT handler).

## Why mark and sweep, and not copying or reference counting

The stack's design says the first implementation does not move (AD-11), and
designs for moving anyway. A mark-sweep heap is the smallest thing that satisfies the
contract: precise tracing from described objects, conservative scanning of
ranges a root source supplies, pinning, and a stable address.

**Rejected: a copying collector.** It would need every root to be updatable at
every GC point (AD-12, AD-17), which the first engine does not yet provide, and
conservative roots (C stack segments) would have to pin whole blocks. It is
the next implementation, not this one; this one keeps its contract identical
so the next changes nothing for callers (a conservative hit pins "for that
cycle", which in a non-moving heap is a mark and costs nothing).

**Rejected: reference counting.** A cycle is the first graph anyone builds
(`examples/cyclic_graph.c` is exactly that), and a count cannot free it. A
cycle collector on top of counts is a tracing collector with extra bookkeeping
on every store, which is the cost `gc_store` exists to avoid paying until a
mode needs it.

## Layout: bump or size classes, headers or side tables

Every object is a 16-byte header `{type pointer, payload size}`, then the
payload, then at least one pad byte, rounded up to 16: a *cell*. The payload
starts 16 bytes in, so it is 16-byte aligned. The pad byte is not
decoration. AD-11 says the heap "pads objects so that a pointer one past the
end never lands on the next object", and a pointer one past the end is what a
loop that has finished iterating leaves in a register. With the pad it is
inside its own cell, and a conservative scan marks the right object;
`APointerOneAfterThePayloadNeverLandsOnTheNextObject` lays down runs of
equal objects at ten sizes and requires exactly one to survive.

Small cells (up to 8,192 bytes) come from *blocks* of `max(64 KiB, page size)`,
one block per size class at a time: 32 to 128 bytes in steps of 16, then four
classes per doubling (160, 192, 224, 256, 320, ...) to 8,192. (A 16-byte cell
cannot exist: the header alone is 16 and a pad byte is required.) Four per
doubling bounds the waste in a cell at about 20 percent while keeping 31
classes. A larger object gets one page-rounded mapping of its own. Each block
has an allocated-bit map and a mark-bit map, a free list threaded through its
free cells, and a bump index: the cells at and above it are the zero pages the
provider gave and have never been touched, so a fresh block costs nothing to
"initialise".

All spans, blocks and large mappings alike, are kept in one array sorted by
base address. An address resolves to a span by binary search and, for a
block, to a cell by one division; an oversized object is a block with one
cell, so lookup, marking and sweeping have one code path. That lookup is the
whole of "is this word a pointer into the heap?", which is the question a
conservative scan asks of every word of a stack.

**Rejected: bump allocation only.** It is what the arena mode is, and it
cannot free one object. A collected heap needs to give cells back.

**Rejected: side tables (an object-start map and a type table kept apart from
the objects).** They save the 16 bytes per object, and cost a second memory
access on every mark and a map that must be kept consistent with the objects
it describes. The header makes an object self-describing: given a payload
start, its type and size are one load away, which is also what makes the
tracer and the destroy hook callable on whatever the sweep finds.

**Rejected: a header with a mark bit.** The mark bits live in a bitmap per
block. Marking never writes to an object, so a collection that finds nothing dead
writes to no object memory at all.

## Roots: raw pointers, handles, pins

A C caller needs to keep a pointer across a collection, and three mechanisms
exist because three situations do.

- A **registered root slot** is the address of a C variable. It is the cheapest
  and the most natural: the variable is read at each collection, so there is no
  call to make when its value changes.
- A **handle** is a heap-owned cell for code that has no variable to register:
  a callback's argument, an array element in a C structure that moves.
- A **pin** keeps an object alive and, in a later moving mode, in place. It is
  counted, per object, up to 255.

**Rejected: only handles.** It would be the safest API (nothing but a handle
could hold an object) and the slowest for the code that matters: an
interpreter's inner loop holds raw pointers and cannot afford an indirection
on each. AD-11 is explicit that `gc`'s object-graph API for C embedders uses
raw pointers; the discipline is that a raw pointer is valid until the next GC
point, and one held longer is a root, a handle or a pin.

**Rejected: pins as a hash table of object to count.** A table needs an
allocation per pinned object and a lookup on every mark of a pinned object. A
count per cell, in a byte table its block makes on the first pin, is a store
and a load, and a block counts how many of its cells are pinned so marking
skips a block that has none. 255 is what a byte holds; the 256th pin of one
object is `ERR_LIMIT`, since a pin count that high is a leak.

### Pin groups: pins a debugger holds (RH-14)

A debugger hands a client object IDs, and each must name the same object
for as long as the client may still use it: while the program is paused,
and for an object group the client holds until it releases it. Those pins
are not the program's. Neither their memory nor their number may come from
the context's budget. A client that holds many IDs must not make the program
run out, and a program near its budget must not refuse the debugger.

`pingroup.h` answers this with an **owner**, made with its own allocator and
a pin limit, and its **groups**. A group is a set of IDs. Destroying a group
releases its pins, and destroying the owner releases every group (detach).
The paused set is one group, released at resume, and a client's object group
is another. `grheap_pin_owner_resolve` finds an object only while one of the
owner's groups pins it, so an ID from a released group is refused even when
its object is still alive for another reason. The limit counts a pin per
object per group. One past it is `ERR_LIMIT`, and zero is a limit (nothing
may be pinned), with `GRHEAP_PIN_UNLIMITED` as the absence of one.

A group pin is a pin in every other respect. Marking roots it, relocation
leaves it in place, the retention query reports it as a pin, the `pins`
statistic counts it (and `group_pins` counts it on its own), and a heap
image is refused while one is held.

The sets are open-addressing tables keyed by payload address, which is
stable because a pinned object does not move. Every byte, the owner's and
each group's, comes from the owner's allocator. The per-cell count tables
above cannot be reused here: a block makes its table on the first pin, and
that allocation is the context's.

**Issuing an ID is not a pin.** `grheap_id_of` may grow the heap's ID table,
charged to the context. An ID is a property of the object, shared with the
identity hash, so its table has one payer. The context's meter does not
move across group pins and releases; it may move when an ID is first issued.

**Rejected: a group as a list of `grheap_pin` calls.** That charges the
count tables to the context and lets a group's pins mix with the program's
in one count, so releasing a group could not be told from the program
unpinning.

An arena reset empties every group, because their objects are gone.
Destroying the context frees any owner still left, with its own allocator.

The context's **persistent-handle table** (`runtime-core`'s `b/persistent.h`)
is a fourth set of precise roots, and it is in no root source. The heap walks
the sources itself, to decode each by its codec, so it asks the table for its
live entries after them (`grcore_context_enumerate_persistent`): marking,
relocation, the mark-torture instrument and the retention query all do. A heap
image does not: what a host holds is not part of the image, and `runtime-core`
refuses a context snapshot while an entry is live.


## The value codec

Roots come from root sources (`runtime-core`'s `b/roots.h`), which hand the heap
precise slots as `uint64_t *` and conservative ranges as plain data. The heap
cannot know how an engine encodes a value, and AD-11 says it assumes no value
encoding. So the encoding is data: a word is a pointer if and only if
`(word & tag_mask) == tag_value`, and then it names
`((word & mask) >> shift) + base`. A conservative range carries its own mask,
shift and base (it is `runtime-core`'s `GRCORE_ConservativeRange`) and no
tag, since a stack word that fails a tag test is not known to be an integer.

The default is the identity, "every word is a pointer", with a zero mask and
value, so that `(word & 0) == 0` is true and no special case is needed for "no
tag test".

**Rejected: a fixed tagging scheme.** NaN-boxing, low-bit tagging and
pointer-compression are each right for some engine and wrong for the next; one
the heap hard-coded would be the heap deciding the second engine's value
representation (AD-9, AD-18). The codec is a few words of data and costs one
mask, one shift and one add.

**Rejected: a decode callback.** It would be general, and an indirect call per
slot in the mark loop, which is the hottest loop in the library.

### One codec per heap is not enough: a codec per type and per root source

Engines that trust each other share one heap, and each keeps its own value
word. A heap-wide codec would make the heap decide which engine's words it can
read. So the codec the heap's options carry is only the *default*, and two
things can name another:

- A **type** names the codec of the encoded words its objects hold
  (`GRHEAP_Type.codec`, the last member of the size-prefixed struct; NULL, and
  absent in a type compiled before it existed, mean the default). Every word
  that type's `trace` reports with `grheap_trace_word`, and every `encoded`
  weak slot of its weak spec, is decoded by it, and rewritten with it when an
  object moves. The tracer carries the codec of the object being walked, so the
  mark loop reads it from the tracer as it read the heap's before: one load, no
  call.
- A **root source** names the codec of the precise slots it reports
  (`GRCORE_RootSource.codec`, `runtime-core`'s `b/roots.h`). The heap
  enumerates the context's sources one at a time, with that source's codec in
  force, so the collector, relocation, the retention query and image take,
  prepare and commit all read a slot with the codec of the source that reported
  it.

A source that reports slots in more than one encoding says so slot by slot.
`runtime-core`'s guest stack is one source holding frames of every engine, so
while it enumerates, the context holds the codec in force for the slot being
reported (`grcore_context_root_codec`: the frame's engine descriptor's, a
deoptimization cell's, a handle-table entry's). The heap decodes a precise root
slot by that codec, else the source's, else the heap's default, in the mark,
the relocation, the retention walk, mark-step torture and the image; an image
therefore records a codec per root and is refused by a context whose engine
states another one.

A codec that is not well formed (a shift of 64 or more, a tag value outside its
tag mask) makes a type invalid and a root source refused, because every decode
under it would be undefined. A **heap image** records the codec of each type
and of each root slot it was taken under, and an instantiation is refused,
changing nothing, when the destination's type or root source for that name or
position uses another: the words it would write would not be the ones the
objects were taken with. The image carries no codec of the heap itself, since
nothing in it is decoded by one.

The codec can also be named for one slot. A `trace` function that reports a
slot with `grheap_trace_word_with(tracer, slot, codec)` has that slot decoded,
rewritten and imaged with the codec it names and not the type's. That is how an
object of one engine holds another engine's words, a reference or an immediate,
directly in a slot, with no one-word box object per immediate. The tracer
already carries the codec in force, so the call overrides it for one slot and
costs the mark loop nothing beyond `grheap_trace_word`. An image records the
codec of such a slot in a table of its own and rebuilds the word with it.

**Weak cells and ephemerons in an image.** A weak slot is not a strong
reference, so what it names is in the image only if something else reaches it.
A take walks the strong closure first, then resolves each weak object's slots
against it: a weak cell whose target is in the image keeps its slot as a
record, one whose target is not is written cleared (word zero), as a collection
would have cleared it. An ephemeron's value is carried only while its key is,
or when its key is an immediate; a null or stale key clears both. A carried
value can reach more keys, so the resolution runs to a fixpoint. The records
are placed after each object's strong ones so an object's slots stay one range.
A restore registers the weak objects it makes (and shadows their weak slots for
barrier-verify), so the first collection judges them like any other; a failed
restore drops their registry entries with the objects. No `cleared` callback
runs at take or restore, and a destination type with a weak spec is accepted
when its slots lie inside the payload and refused when they do not.

## Mark-step torture: the interleaved mark, as an instrument

A stop-the-world collector hides every defect that only an interleaved mark
exposes: a reference written without the heap's store entry is found by the
next full mark wherever it was put. The mark-step torture
(`grheap_options_set_mark_torture`, or `GRHEAP_MARK_TORTURE=1` / `=count`)
makes that class of defect fail now. At every GC point (an allocation, a poll,
a declared point) it advances an incremental mark of its own by one object:
roots shaded when a cycle starts, one grey object traced per point, objects
made during a cycle marked, the `grheap_store` family applying a barrier. When
nothing is grey it runs the collector's stop-the-world mark and reports every
reachable object its own marks miss (`mark_violations`, or an abort naming the
type). Then it collects for real, which poisons what the cycle freed, and the
next point starts the next cycle.

**Why at GC points, not inside stores.** With one owner thread and no helper,
the collector runs only where the mutator calls it, so a step can fall only at a
GC point; a one-object step at each of them covers every interleaving a
collector that marks incrementally could produce.

**Why both barrier disciplines.** Which barrier a production incremental mode
would use is not decided, and each is broken by a different mistake: an
insertion barrier (shade the new value, scan roots again at the end) by an
initializing store written plainly, a deletion barrier (shade the old value,
scan roots only at the start) by a reference removed without a store. Cycles
alternate, so code that is right only under one choice fails under the other.
The barrier shades the values the holder's trace reports for the slots written
and also reads them as raw words and as the holder's codec; extra shading
makes the check less strict, never wrong.

**What it is not.** It is an instrument. The collector stays stop-the-world;
the marks are kept beside it and thrown away. While it is on, the allocation
threshold and the collect-at-every-point torture do nothing at a GC point (they
would end every cycle); an explicit `grheap_collect` or a reclaim request still
collects, and abandons the cycle. What it cannot see: a weak slot loaded
directly and kept (there is no weak-read entry yet), and a slot dropped from a
`trace` report without a store, which a deletion barrier only sees once the
heap has a range-clear entry and a verify arm for it.

## Attaching an engine, and the GC points an engine declares

**An address limit the heap enforces.** An engine's value word encodes only so
many address bits (a NaN-boxed word 48, a compressed one fewer), and an object
the word cannot name would be a silent corruption. The heap therefore takes an
`address_bits` option (default 48 where a pointer is eight bytes, 32 where it
is four), and when the page provider gives a block that reaches `2^address_bits`
the heap returns it and refuses the allocation, counting it in
`address_refusals`. An engine reads the limit with `grheap_address_bits` and,
before it uses a heap the host made, calls `grheap_attach_check` with the bits
it encodes and the modes it runs in: a heap whose limit exceeds the engine's
bits, or whose mode is not one the engine runs in, is refused by name
(`ATTACH_ADDRESS_RANGE`, `ATTACH_MODE`), and the check changes nothing either
way. An engine attaches by using the heap; the check is what makes the refusal
early and explicit.

**GC points.** A torture mode collects at every GC point, and an engine has GC
points the heap does not see: a call out of guest code, a frame push, a nested
activation, a poll the heap's handler does not run. `grheap_gc_point(heap,
kind)` declares one. Under a torture mode it collects (and under relocation
torture moves what it may); otherwise it does nothing. The heap counts, per
kind, the points it saw and the points a mode acted on, including its own
allocation and poll points, so an engine's gate can fail when a kind it has
reports zero acted. Declaring a point from inside `trace`, `destroy` or
`cleared` is refused.

## Precise slots and conservative ranges

A precise slot must decode to the *exact start* of a live payload. Anything
else is counted in `invalid_pointers` and skipped. A conservative range
accepts any address inside an allocated cell, interior and one-past-the-end
pointers included, and counts the word in `conservative_hits`.

The two policies differ on purpose. A precise slot is a statement by the
engine, "this is a reference", and one that is not a payload start is a bug
that should be visible rather than papered over; the counter is where it is.
A conservative range is a statement that nothing is known, and a stack holds
interior pointers (an index into an array, a pointer into the middle of a
string) that are perfectly good references, so refusing them would free
objects that are in use.

**Rejected: scanning stacks in the heap.** AD-11 and AD-18 put it in the root
sources: the owner thread's C segments are a range `core` records when
ownership is taken, spilled registers, ASan fake-stack frames and registered
segments are ranges a source reports, and the heap scans only what it is given.
Doing it here would mean the heap finding stack bounds, which means a platform
layer, which means `gc` knowing how threads work. The scan function carries
`no_sanitize("address")`: reading a stack word that ASan has poisoned is what
the scan is for.

## Instances of host-defined types

A host type (runtime-core's `GRCORE_HostType`) declares value slots, some of
them weak, and raw bytes. Its instances are one object layout here
(`host.h`), not one per engine, so every engine's instances are traced,
cleared, finalized and written into an image the same way. The strong slots
are traced in the engine's codec. The weak ones, which core places after the
strong ones as one run, are the object's weak range. The raw bytes are never
traced: a reference kept only there does not keep its referent.

The heap types are the engine's own static objects, made from this library's
hooks with `GRHEAP_HOST_INSTANCE_TYPE`, which also marks the type
(`host_instance`); the heap knows such a type by the mark. It does not compare
the type's hooks with its own, because a function has no one address: a static
initialiser in a consumer of the Windows DLL holds an import thunk's. The unit
tests link the archive and cannot see that, so `make check-shared-consumer`
runs a C program linked to the shared library.

An image resolves heap types by name through the host, and a destroy hook is
given only the payload, so the heap cannot make them for the engine. Host
types are registered with the heap, which is how an image restore finds an
instance's type by name and version. The image itself carries no type
pointer, and a type with raw bytes must give `encode`, because its bytes may
name host addresses. The instance keeps its slot and weak counts itself,
because a restore patches the slots through the trace before the type is
resolved.

The finalizer is given the dying instance's raw bytes after its type and
slots are cleared, so nothing of the instance is reachable through them. It
needs no copy, and so no allocation in a sweep, where an allocation cannot
fail safely.

Under GC torture an instance carries a canary after its raw bytes. Each
marking trace checks the canary and scans the raw bytes for a word that
decodes to a live object: a reference hidden where the collector cannot see
it. Plain data can decode to a live object by chance, so this is a torture
instrument and nothing more.

## Marking without recursion, and without failing

Marking uses an explicit stack of payloads, so a chain of 100,000 objects
needs no C recursion. The stack grows through the context's allocator, and
the collector must never fail, so when it cannot grow the push is dropped and
a flag is set. The object stays marked (that is what ends cycles). After the
stack drains, every marked object is traced again, and the passes repeat until
one finishes without a dropped push. A dropped push is always for a newly
marked object, so each such pass marks something new and the loop ends. It is
slow when the allocator is failing (a chain found backwards costs one pass per
link) and correct, which is the trade AD-21 wants for a collection triggered by
memory pressure: the allocator is most likely to refuse exactly then.

The stack is freed at the end of every collection. Keeping it would hold memory
between collections for a structure whose size follows the heap's shape, and a
collection that starts from nothing is also the one a test can force to
overflow.

## When it collects

- On `grheap_collect`.
- On `grheap_reclaim`, which a caller runs when memory outside the heap was
  refused: a charge on the context for a block the heap does not hold, or the
  block itself. It differs from `grheap_collect` only in a deterministic heap,
  where it does not decide weak references (below), and in its report's reason.
- At the top of an allocation, when the cell bytes allocated since the last
  collection reach the threshold (default 256 KiB). After a collection the
  threshold in force is `max(threshold, live bytes)`, so a heap that is mostly
  live is not collected every few allocations. Auto-collect is an option.
- Once, with a retry, when a block or a large mapping cannot be had.
  Collecting frees whole blocks, and a freed block is a mapping the retry may
  get. A failure that survives the retry is the caller's.
- In the key's ACT handler, when the poll says the context is over its memory
  budget and asks the handlers that can to reclaim (`reclaim_requested`). B
  defers its memory verdict by one poll for exactly this, so the collection
  happens before the verdict (CAP-2, AD-21). An arena ignores the request:
  nothing it holds can be given back until it is reset.

### Host scheduling entries (designed, not built)

The schedule above is entirely the heap's. A host knows things the heap does
not: the system is short of memory, the page is idle for the next eight
milliseconds, an animation must not stutter. Five entries let it say so.
Their shape is fixed now so that the collector that builds them (the
generational, incremental one) and every host written before it agree. None
of them exists yet.

- **Pressure.** `grheap_pressure(heap, level)` with `GRHEAP_PRESSURE_NONE`,
  `_MODERATE` or `_CRITICAL`. The level stays until it is changed. Moderate
  halves the threshold in force. Critical makes the next GC point the heap
  owns (an allocation or a poll) collect, once per call, and then acts as
  moderate. None restores the schedule. A collection pressure causes is
  reported with the reason `GRHEAP_COLLECTION_PRESSURE`.
- **Idle time.** `grheap_idle(heap, budget_ns, &out_collected)` gives the
  heap time it may spend now. It uses the clock on the options, which the
  collection reports use too, and with no clock it is refused. A
  stop-the-world collector cannot stop part way, so it collects only if it
  would collect soon anyway (half the threshold in force has been allocated)
  and its last collection took no longer than the budget. Otherwise it does
  nothing and says so. An incremental collector spends up to the budget on
  marking. Reported with `GRHEAP_COLLECTION_IDLE`.
- **A quiet window.** `grheap_quiet_begin(heap)` and `grheap_quiet_end(heap)`
  nest, because a host's quiet periods do (a frame inside a transition).
  While the depth is above zero only a failed block (the retry) and a poll
  over the memory budget collect. Those two are the heap's own safety, not
  its schedule. A threshold or pressure collection that falls due inside the
  window runs at the first GC point after it ends, reported with its own
  reason. Torture is an instrument and ignores the window.
- **Sizing.** The initial threshold is the existing option.
  `grheap_options_set_growth(options, percent)` sets the threshold after a
  collection to `live_bytes * percent / 100`, at least the initial
  threshold. `grheap_options_set_threshold_ceiling(options, bytes)` caps it.
  Today's rule is the special case of 100% and no ceiling.
- **Extended statistics.** `grheap_stats_ex(heap, &stats)` fills a
  size-prefixed `GRHEAP_StatsEx`, which can grow where `GRHEAP_Stats`
  cannot. It adds the pressure level, the quiet depth, the threshold in
  force, the time spent collecting by the clock, the last collection's
  duration, and counts of collections by reason.

A deterministic heap (below) refuses pressure, idle and quiet with
`GRHEAP_ERR_UNSUPPORTED` and changes nothing: they are timed by the host, and
its schedule must not be. It ignores growth and the ceiling too, because its
trigger is allocated bytes only and must not depend on what is live.

### A deterministic heap (RH-9)

A program that records and replays a run needs its weak references cleared at
the same points every time, and the default schedule cannot give that: the
threshold is re-based on live bytes, and live bytes count whatever a
conservative range happened to hit, which depends on stack contents, padding
and address layout. Torture and mark torture add collections of their own. So
a heap made with `GRHEAP_TRIGGER_ALLOCATED`, or on a context made
deterministic (runtime-core's `grcore_options_set_deterministic`, which needs a
host-supplied seed), separates two kinds of collection:

- A **deciding** collection runs at the top of an allocation when the cell
  bytes allocated since the last deciding one reach the threshold (never
  re-based), and on `grheap_collect`. It is the only kind that clears a weak
  slot, breaks an ephemeron or queues a `cleared` callback. Its trigger is
  checked before every instrument, so torture cannot move it.
- **Every other** collection (torture, mark torture, the retry after a failed
  block, a reclaim request at the poll, `grheap_reclaim`) marks as usual, then
  marks every weak target of every marked weak object as if the slot were
  strong, to a fixpoint, and frees only what nothing reaches. It clears
  nothing, so it can run at any time without changing what the program
  observes.

A deciding collection marks in two phases. First it marks from the precise
roots (root slots, handles, pins, objects pending a restore, and the context's
precise slots) and runs the ephemeron fixpoint; those marks are copied aside.
Then it marks from the conservative ranges and runs the fixpoint again by
rescanning. A weak target, and an ephemeron key, counts as live only if the
first phase reached it. So an object that only a conservative range reaches is
kept in memory - freeing it would be unsafe, since a native may still hold it
- but its weak references are cleared and its finalization is queued as if it
had died. A conservative hit is never liveness a program can observe.

The two phases walk the context's root sources twice, the first time with a
visitor whose `range` is NULL and the second with one whose `slot` is NULL.
runtime-core's root-source contract already says a source skips a NULL member,
and a deterministic heap is where that is relied on; an ordinary collection
still walks every source once with both.

**The rule this puts on natives.** A native that needs an object across an
allocation holds it in a handle or a precise root. One that keeps only a raw C
pointer has an object that may be counted dead by the next deciding collection
and then stored back into the heap, alive again, with its weak references
already cleared: two different runs could disagree, and one run could see a
`WeakRef` empty while its target is reachable.

**The safeguard.** Under verify (count or abort), torture or mark torture, a
deciding collection records every object it counted dead while a conservative
range held it. A later precise mark or barrier store (`grheap_store`,
`grheap_store_range`, `grheap_store_word`) that reaches one is a native rooting
defect: it is counted in `rooting_defects`, and under verify-abort the run
stops naming the object and the defect. An object leaves the record when it is
reported or freed; if the record cannot grow it checks less rather than
failing an allocation. In a run with no instrument the rule is the same and is
not checked: nothing is recorded and a store costs one test of a zero count.
The tests plant a native that keeps a raw pointer across a deciding collection
and stores it afterwards, and show the check failing on it.

Every allocation is a GC point (AD-17). An allocation, a handle, a pin or a
second collection attempted during a collection or from a `trace` or `destroy`
function is refused with `ERR_INVALID` rather than allowed to corrupt a walk.

### Collection reports (RH-10)

A host that sizes a heap, or schedules work around pauses, needs to know when
and why the heap collected, what it freed and how long it took, without
polling the statistics around every call that might collect. An options
setter takes a report function, which is called at both edges of every
collection with a `GRHEAP_CollectionReport`:
- why it ran: explicit, threshold, retry after a failed block, reclaim (at a
  poll over budget, or `grheap_reclaim`), torture, or the end of a mark-torture cycle;
- what it decided about weak references: full in a heap that is not
  deterministic; deciding or holding in a deterministic one, and holding
  because the precise copy could not be allocated;
- the live and mapped figures before and after, the objects freed, and the
  weak slots and ephemerons cleared.

The counts are the statistics at the two edges, so summed over a run they are
the statistics' own deltas, and the tests hold them to that. One collection
can have two reasons: a poll that tortures and was also asked to reclaim. It
reports the reclaim, because that is the reason a host acts on.

The duration comes from a clock the host supplies on the options. The heap
reads no clock of its own, so a deterministic run stays deterministic, and
with no clock the duration is zero. The clock is read after the start report
and before the end report, so the duration is the collection's own time, not
the report functions'.

Both report functions run with the heap busy: they may read the statistics,
and anything that would allocate or collect is refused. With no function set,
a collection costs one untaken branch at each edge and an allocation costs
nothing. The per-allocation hook is a separate design: profiling needs it to
cost nothing per allocation when unset, and to be armed by a byte interval.

## LIMIT and OOM

A failed allocation says why. If the context's `memory_refusals` rose while the
attempt ran, the budget refused it and the result is `ERR_LIMIT`; otherwise the
allocator or the page provider failed and it is `ERR_OOM`. The distinction is
what lets a host tell "this guest used its quota" from "the machine is out of
memory", and it is read from a counter rather than inferred from the shape of
the failure, so that a refusal on an unexpected allocation (a span table
growing, a pin table) is classified the same way as one on the page.

A refused allocation takes nothing. The room it needs in the span table and in
the weak registry is made first, so that nothing can fail once the cell exists,
and is installed only when the cell does: after a refusal the allocator's live
blocks and the context's metered bytes are what they were. The one change a
refused allocation can leave is the collection it ran before giving up, which
frees what was unreachable.

A failed restore is held to the same rule. It makes many objects, so its tables
may grow several times before the failure; while it runs, the arrays it started
with are kept aside instead of freed, and come back when its objects are
removed, which needs nothing from an allocator that may be the thing refusing.

## `gc_store` is a function

AD-11: every pointer store goes through `gc_store(holder, slot, value)`. In a
stop-the-world non-moving full mark there is no barrier work to do, so each
call writes and counts. It is an exported function and not an inline macro so
that a mode with a barrier changes one file and no caller: a macro would have
been expanded into every engine and every JIT-generated stub, and "add a
barrier" would have meant rebuilding the world. The price is a call on a path
that does nothing yet (`store` in `make bench` measures it).

**Rejected: an inline macro.** For the reason above, and because the JIT will
emit a barrier from a descriptor, not from a header (AD-14), so the macro would
be the thing that had to be kept in step with it.

**Two inline forms, for the two things an interpreter does most** (`inline.h`).
The store into a handle slot and the read of an object's type were a call, a
check of the calling thread and, for the read, a binary search of the span
table, several times an instruction. `grheap_store_root_word` writes a root slot
and counts it itself, and calls `grheap_store_word` whenever the heap's own
state says something has to see the write (`grheap_barrier_needed`: verify, the
poison arm, the safeguard of a deterministic heap, a marking cycle).
`grheap_live_type` reads the header of an object the caller knows to be live.
The barrier's decision stays in this library's header: a mode with a barrier
changes the condition and no caller. The reason above against an inline form of
`gc_store` itself stands for a store into an object, which a JIT emits from a
descriptor; a root slot has no holder and no card to mark. A consumer is built
against the version it runs with, as the inline forms read the heap's first
member.

## Arena mode

An arena bump allocates from chunks the size of a block and never frees one
object. `grheap_arena_reset` runs every `destroy` hook and gives every chunk
back, keeping the heap; destroying the context does the same and then frees the
heap. Handles, pins and roots are accepted and keep nothing alive, so code
written against one mode runs in the other; pins are counted per object and capped
at `GRHEAP_PIN_MAX` as in the collected mode (an arena span keeps one byte per
16-byte granule, made at its first pin), so an unpin of an object that was not
pinned is refused whichever mode it is; a reset clears every handle to NULL
and drops the pins, and leaves registered root slots registered (they are the
caller's memory, and an arena does not scan them). Heap modes without barriers,
an arena and a stop-the-world full mark, are context policy (AD-11).

## Ownership and threads

The heap and its handles belong to the context's owning thread (AD-6, AD-20).
Every function that changes the heap checks `grcore_context_is_owner` and refuses
another thread with `ERR_INVALID`; the exceptions are the queries (`grheap_heap_get`,
`grheap_handle_get`, which answers NULL) and the options and trace functions, which
touch no heap state. So a heap whose context has been released is unusable by
anyone until it is acquired, and migrates with the context. The check is the
context's atomic owner word, released and acquired by the context's own
calls, which is what makes a hand-off free of data races under ThreadSanitizer
(`ThreadsTest`).

A returned object is the heap's: a caller never frees one. The pointer
`grheap_alloc` returns is borrowed, valid until a collection finds the object
unreachable.

## Teardown

There is no public heap destroy (AD-20). The key's destructor runs `destroy`
hooks for every live object (so a resource an object owns outside the heap is
released), hands every page back, and frees the metadata, all through the
context's own allocator and provider. After the context is destroyed the test
allocator holds no live block and the provider no mapping, and the context's
meter reads what it would with no heap at all
(`WhenTheHeapsKeyIsTornDownTheContextsMeterIsBackWhereItWasWithoutAHeap`).

## Gates

`make test` runs the gates `runtime-core` runs, less the one that does not
apply: `check-symbols`, `check-aliasing`, `check-stamps`, `check-labels` (every
header is `@stability stable`; there is no `free` layer here), `check-edges`
(the allowlist, plus the rule against `runtime-core/a/` and the umbrella) and
`check-gates`, which runs each of them against a planted defect and a control
and against an empty tree, and fails unless each behaves. `check-direction` is
dropped: it checks an a/b split this library does not have. It adds
`check-dynamic-gates`, which does the same for the two instruments (see
"Torture" and "Barrier-verify" below). The examples run as part of `make test`.

`make test` also runs `fuzz-replay`: every seed under `tests/fuzz/corpus/image`
once through the image fuzz harness's entry point, in an ordinary build, failing
on a crash or on an empty corpus. The harness reads its input with
`grheap_image_from_bytes` and instantiates what is accepted into a heap of the
harness's own types, then collects and takes it again. An odd first byte has the
harness write this build's prefix and add its length to the body's offsets, so
a seed survives a change of build identity; an even one is the whole image,
prefix included. `tests/fuzz/make_image_seeds.py` writes the seeds from the
format's description, one per stage of the reader (`GRHEAP_FUZZ_TRACE=1` prints
how far each input got). `make fuzz` runs libFuzzer over it with ASan and UBSan,
under clang.

## Benchmarks

`make bench` runs the harness (AD-26): a calibration case, then alloc small,
alloc 1 KiB, one full mark and sweep of a 10,000-node graph, `grheap_store`,
and (torture off, which is the baseline a tortured run is read against) the
clearing of 1,000 weak cells and a stable-ID lookup, and an image of that
10,000-node graph taken, and instantiated into a world made for it (the
destination context is part of the figure: a heap must be empty to take an
image), and one retention query over a 100,000-object heap for an object nothing
reaches (a full walk). No numeric budget is asserted; AD-26 records budgets once a first
measurement exists. `make test` runs it once, with a tiny workload, to prove it builds,
links and runs.

## GC torture

AD-16: "GC torture collects at every GC point." The option is `set_torture`
(or `GRHEAP_TORTURE=1`, which sets the default of every new options object; an
explicit setter wins, so a test that asserts timing can opt out inside a suite
run under the variable). A collected heap then collects at the start of every
allocation, before the cell is taken, and in every ACT poll that runs. That is
every GC point the heap itself owns (AD-17); the others (a call out of guest
code, a frame push) belong to the engine that has them.

A collection finds a missing root only if something then *reads* the freed
object, and a freed cell still lives inside a mapped block, so ASan reports
nothing. So after each sweep every freed cell is **poisoned**: every byte after
its free-list link word becomes `0xDD`. (The link word is the cell's type word;
a cell on a free list has no type, so there is nothing else to clear.) Only
cells of size-class blocks are poisoned: a large object's mapping is returned
to the provider whole, so a dangling read of one faults instead. A read
through a dangling pointer then sees `0xDDDDDDDDDDDDDDDD`, which no valid
payload holds, and `check-dynamic-gates` requires exactly that.

Two details matter. First, torture is a collection, not a mode: it runs the
same code as any other, so a defect it finds is a defect of a collection that
could happen without it. Second, the planted program has to be arranged so the
freed cell is still poisoned when read: a survivor in the same size class keeps
the block mapped, and the next allocation is of another class so it does not
reuse the cell (a reused cell is zeroed, which would still fail the program's
check but would not show the instrument working).

Torture collects whatever `set_auto_collect` says. Poison and torture change no
result the program computes, but torture changes *when* `destroy` and `cleared`
run and the collection counters, and verify's shadow is charged to the
context's memory budget. An arena never collects, so torture does nothing there. A heap is "tortured"
only in collected mode; the statistic `torture_collections` counts the
collections torture made, a subset of `collections`.

**Rejected: ASan manual poisoning** (`ASAN_POISON_MEMORY_REGION` on a freed
cell). It would give an exact report at the faulting read, and only in an ASan
build; torture would then need ASan to be an instrument at all, the same
tooling gap as the TSan job, and a Valgrind or release run could not use it.
Poison in the cell works in every build, and the ASan build gets nothing less
(its own checks all still run).

**Rejected: a stress threshold of zero.** Threshold zero stops being
"collect before every allocation" once a collection finds something live
(the threshold in force is then `max(threshold, live bytes)`), so it is not
stress. Torture ignores the threshold.

**Rejected: randomised collection points.** A seed makes a failure
reproducible, and a collection at every point makes it certain; the second
is stronger, and the first is only needed when the second is too slow.

## Barrier-verify

AD-11: "Every pointer store goes through `gc_store`... Barrier-verify runs in
every heap mode that has barriers." No mode of this heap has barriers, so
barrier-verify here **polices the discipline a barrier will rely on**; it does
no barrier work (AD-11: modes without barriers are context policy). The
option is `set_verify(OFF | COUNT | ABORT)`, and `GRHEAP_VERIFY=1` (ABORT) or
`=count` sets the default of a new options object.

When on, the heap keeps a **shadow table**: for every slot of a heap object
written through `grheap_store`, `_range` or `_word`, the last value written.
A slot never stored to is expected to be zero (objects are zero-filled, and a
store of zero removes its entry). `grheap_verify` and the start of every
collection walk every live object's `trace` slots (the tracer is put in a
verify mode and `trace` runs as it always does) and every weak and ephemeron
slot, and count each slot whose value differs from the shadow. A write that
bypassed the store is exactly such a slot. Each store also checks its holder:
a non-NULL holder whose cell does not contain the slot, or a NULL holder for a
slot that lies inside a live heap object, is a violation. The store still
happens and still returns OK, so that COUNT can finish a run and show the
count. ABORT prints the type name and the slot to stderr and calls `abort()`.

The shadow of a dead object is removed in the sweep before its `destroy` hook
runs: the range of its own cell, and then the slot of every pointer its `trace`
reports (walked in a forget mode that reads nothing), which includes slots that
are not in the cell, so a cell that comes back as another type, with its traced
slots elsewhere, or a buffer reused after its owner died, is not blamed for the
old occupant. If the table cannot grow, the
heap stops trusting it (`grheap_verify` says `ERR_OOM`) instead of reading an
absent entry as a bypass. Verify changes no result the heap computes, though its
tables are charged to the context's memory budget; a test runs one program with
it on and off and compares what is left.

**The traced set.** A reference also leaves an object when `trace` stops
reporting its slot: an array shortened by changing its length, a table entry
deleted by moving a count, a field retired by a layout change. That is not a
store, and a collector that marks while the program runs never learns the
edge is gone (`v = a[n-1]; n = n - 1`: if `v` then lives only in a frame slot
read after the cycle's root scan, a snapshot barrier never sees it). The rule
(store.h) is that a slot is cleared through a store before `trace` stops
reporting it, and `grheap_clear_range(heap, holder, first, count)` clears
several at once through the barrier. Verify enforces it: every walk tags the
shadow entries its `trace` calls report, and after the walk an entry that no
walk reported, inside a live object's payload (not a buffer the object owns,
not the cell's slack), is a violation, "a slot left the traced set without a
store". It is reported at every walk until the slot is stored to or its
object dies, as a bypassed write is. A reference stored into a field `trace`
never reports is the same violation from the start. The tag costs one word
per shadow entry and the check one pass over the table; nothing is allocated.
A weak slot is reported by the heap from the type's spec, so it is in the
traced set.

What it does not do: it sees a bypass only at the next walk (not at the write,
which is a plain store the heap is never called for), and a slot that `trace`
never reports and that was never stored to is not compared. Both are the point:
this mode has no barrier work, so the question verify answers is "would a
barrier have been told".

**Rejected: an `mprotect` write barrier.** It finds the write when it happens,
and it is page-granular (a block holds thousands of objects), needs a signal
handler in a library, does not exist on MSYS2, and turns every legitimate store
into a fault storm unless every store goes through the very function being
checked.

**Rejected: card marking.** It is what a generational barrier does, and nothing
here is generational. A card table would record where a store happened and
never what it wrote, so it cannot tell a store through `grheap_store` from one
that bypassed it.

**Rejected: checking only at collection.** It is what the shadow does, plus a
value to compare against. A scan with no shadow can only say a pointer is
valid, not that it arrived by the right path.

## The barrier contract

This is the contract between a heap mode, the code that stores pointers into
heap objects (hand-written C, an interpreter, JIT code) and barrier-verify
(AD-7, AD-11, AD-16). AD-7 says it has an unshared and a shared variant and
that milestone 1 implements only the unshared one.

### Unshared variant (implemented)

An *unshared* heap belongs to one context and one thread at a time (AD-6):
there is no concurrent mutator and no concurrent collector. The barrier is for
modes that *may* need work on a store (generational, incremental); the modes
implemented, an arena and a stop-the-world full mark, need none.

**What `grheap_store*` must do.** Write the value (or values) to the slot or
slots; for every call, count it (`stores`); and, if verify is on, check the
holder and record the written values in the shadow. A mode with a barrier adds
its work here and in no caller: the call is an exported function (not an inline
macro), the holder is a parameter, and `_range` is one call so a mode can
barrier a copied range once. The holder is passed even where today's mode does
not use it, since a remembered-set barrier needs the object.

**What a compiled store must emit.** The JIT's store is equivalent to a call of
the function: it must (a) write the slot, (b) make exactly the barrier work
the heap mode's descriptor prescribes (nothing, in a mode without one), and (c)
tell verify what it wrote when verify is on, which the JIT does by calling the
function while verify is on and inlining the plain store otherwise. An
engine's interpreter calls the function.

**What the holder is.** The object whose payload contains the slot. NULL only
for a slot that is in no heap object (a registered root slot, a C variable, a
root-source slot). Out-of-line storage that a `trace` function reports is
covered by the same rule, with the *owning* object as holder, and verify counts
such a store as a bad holder; the structure has to live in the object for verify
to see it.

**What verify checks.** (1) Every slot a `trace` function reports, and every
weak and ephemeron slot, holds what the last `grheap_store*` wrote to it, or
zero if none did. (2) Each store's holder contains the slot; a NULL holder is
never given for a slot inside a heap object. It runs at the start of every
collection and in `grheap_verify`, and the first violation aborts (ABORT) or is
counted (COUNT).

**What the collector may assume.** Nothing between collections: in this mode a
collection reads every slot afresh. A mode with a barrier replaces that with
the barrier's records, and verify then compares the slot with the record and
with the shadow both.

### Shared variant (designed, not built)

A *shared* heap (AD-7's tier 2, a reserved seam) is read and written by several
contexts at once, and holds only objects that reference other shared objects:
"a shared object never references an unshared one, and a handle to an
unshared object is itself unshared".

- **The store.** An atomic release store of the slot (an `__atomic_store_n`
  with `__ATOMIC_RELEASE`, the same ordering mapping AD-7 gives the JIT), so a
  reader that loads the slot with acquire sees an initialised object. Plain
  loads of reference slots are acquire loads; relaxed word-wise accesses stay
  the rule for byte regions only.
- **Remembered sets.** Each context keeps its own remembered set: the shared
  slots it has written that point into its own unshared young space are not
  allowed (the rule above), so the set records shared slots that point to shared
  objects the *collector* has not yet seen. Per-context sets need no lock to
  append to and are drained at the group rendezvous, which AD-7 says waits only
  for contexts running guest code.
- **AD-4.** Another thread posts a request, never touches a context's state,
  and a collection of a shared heap is requested the same way: the collector is
  a handler in the ACT phase of the group's coordinating context, and the
  other contexts reach the rendezvous at their next poll.
- **AD-20.** A shared heap dies with its group, not with a context; handles to
  shared objects are shared handles and migrate with nothing. An unshared heap
  keeps the rule that it dies with its context.
- **Verify.** The shadow becomes per-context shadows merged at the rendezvous;
  a shared slot is compared at the rendezvous, never mid-store.

**Rejected: one global variant.** An atomic store on every pointer write in
an unshared heap would cost every engine for a property only the shared heap
needs. The two variants have different call signatures only in their
descriptor, not at the call site.

**Rejected: a lock around the store.** It serialises the mutators and adds a
priority-inversion hazard to the poll's fast path; the release store and the
rendezvous give the same visibility with no lock.

**Rejected: writing the contract with the first barrier mode.** The earlier
draft of this section said the contract would be written together with the
first mode that has a barrier. That ordered the work backwards: a verify mode
with no written contract has nothing to check against, and the shared variant
changes the shape of `_range`. It is written now and the barrier work replaces
the "nothing" in it.

## A type states its own size

A `GRHEAP_Type` is a public struct that the embedder defines as a static
object, and it has grown twice at the end (`weak`, then the image hooks
`snapshot` and `restore`), each time forcing an edit of every type in every
library. After a release a new trailing member would also be a binary break: a
type compiled before it existed cannot be told from one with garbage in it. So
it follows runtime-core's rule for `GRCORE_Key` (the argument and the rejected
alternatives are in that library's `b/key.h` and design document): the first
member is the `sizeof(GRHEAP_Type)` the type was compiled against, written by
`GRHEAP_TYPE_INIT(name, size, trace, destroy, weak, snapshot, restore)`, and the
heap reads a member after `destroy` only through accessors that check the size
covers it, taking an absent one as NULL (no weak slot, no hook). `size` is the
payload's, so this member is `struct_size`. `grheap_alloc`, `grheap_alloc_sized`
and an image's type resolver refuse with `ERR_INVALID`, before anything is read
or stored, a type whose `struct_size` is below `GRHEAP_TYPE_MIN_SIZE` (the
layout through `destroy`; zero is the forgotten size) or off the struct's
alignment; a larger size is accepted and the unknown tail ignored. The header
of an object points at its type, and only a type that passed that check is ever
put there, so the mark and sweep read `trace` and `destroy` directly and the
rest through the accessors. A definition in the old positional form starts with
a string where there is now a `size_t` and does not compile: the one-time break.

`GRHEAP_RestoreEnv` (`image.h`) is the other struct the embedder fills in and
the heap reads. It has the same leading `size` and `GRHEAP_RESTORE_ENV_INIT`,
and `grheap_image_instantiate` and the context restore refuse an environment
that `grheap_restore_env_valid` does not accept. It has no member after its
first generation yet, so its tests cover the rule and not an older layout. Not
given a size: the options and the heap (opaque, set by setters), the stats
struct (written by the heap, read by the embedder), and `GRHEAP_WeakSpec`,
which a type points at and which is read whole by this library only.
`test_type_size.cpp` builds an older-layout type as a heap block exactly as
large as its `struct_size`, so a read past the end is a finding under ASan and
Valgrind, arms a weak spec and both image hooks beyond the stated size so that a
heap that ignores it fails a plain run, and has a full-size control for every
refusal. An image of objects of a type whose resolver result is invalid is
refused with the same image otherwise acceptable, so that the refusal is shown
to come from the size and not from another check.

## Slots on a 32-bit target

A slot is of one of two kinds, and the kind says its width. A raw pointer
(`void *`, reported with `grheap_trace_slot`, stored with `grheap_store` and
`grheap_store_range`, a weak slot whose spec is not `encoded`) is
pointer-wide: four bytes on a 32-bit target. An encoded value word
(`uint64_t`, `grheap_trace_word`, `grheap_store_word`, an `encoded` weak
slot) is eight bytes on every target, because an engine's value word is.
Every place that reads, writes, masks, shadows, images or relocates a slot
takes the width from the kind. Before this, the heap read every slot as a
64-bit word, which on a 32-bit target reads or writes the four bytes after a
pointer slot: the next field. So the header refused to build there.

A slot of either kind is only pointer-aligned. i386 lays out a `uint64_t`
member of a struct at a multiple of four, so a word slot there may sit at
offset 4. Every alignment rule (a weak spec's offsets, `grheap_clear_range`'s
`first`) is therefore pointer alignment. Every walk over the addresses a slot
may start at (the shadow of a dead or moved cell, a conservative range) steps
by the pointer width. A word slot is read and written through `memcpy`.

`grheap_clear_range` takes its size in bytes. A count of slots would need to
know the kind, and the two kinds differ in width on a 32-bit target, so
`n * sizeof(void *)` clears `n` pointer slots and `n * sizeof(uint64_t)` `n`
word slots, on every target. Verify and the barrier treat the range as
pointer-wide slots, the finest a slot is laid out at. The statistic counts one
store per pointer-wide slot.

A conservative range is a span of value words, decoded by the range. On a
64-bit target each 8-aligned word is read, as before. On a 32-bit one each
pointer-aligned position is read twice: as the 64-bit word starting there (if
eight bytes fit) and as the pointer-wide word there. An engine frame holds
value words that may be only four-aligned. A native frame holds four-byte raw
pointers, and on a big-endian target, or in the range's last four bytes, such
a pointer is not the low half of any 8-byte word read. A candidate that names
nothing costs a lookup; a pointer never read would be an object freed while
reachable. If both readings of one position name the same address, it counts
as one hit. Two positions that name one address count twice, which is what a
zero-extended pointer in a value word does on a 32-bit big-endian target.

The weak poison arm masks a pointer slot with the mask's low pointer-wide
bits. The mask's low bit is set in every width, so a masked pointer is never
a payload start. The top bit of each width is set too, which on a 64-bit
target also takes a masked pointer out of the user address space; a 32-bit
address space has no such bit, and the low bit alone is what keeps a masked
pointer from being read as an object there.

An image records the taking machine's pointer width and byte order in its
header. A type with a layout is read on a host of either width or order: its
integers are little-endian, its raw pointer slots are cleared fields of the
width the layout states, and a destination whose layout of the type differs
(a pointer field of the other width, say) refuses it naming the type. A type
without one is refused, as unsupported, by a heap of the other width or byte
order.

`test_slotwidth.cpp` puts two slots, or a slot and a field, inside the eight
bytes that reading every slot as a 64-bit word would touch: a word right
after a pointer, a weak target followed by a strong pointer, a weak array of
pointers, the poison arm, a conservative range with a word at a four-aligned
place and a pointer in its last four bytes, and an image with its width
changed. On a 64-bit target these are ordinary tests. On i686 each width
mistake (a weak clear eight bytes wide, a verify that reads eight, a weak
array with an eight-byte stride, a conservative scan that reads no
pointer-wide word) fails them.

## A type may trace a range

`trace_range(tracer, payload, first_byte, last_byte)` is an optional member
after `codec`, made with `GRHEAP_TYPE_INIT_RANGED` and absent from the other
two initialisers. It reports exactly the slots `trace` reports whose first
byte lies in the range, with the same codecs; a slot in a buffer the object
owns lies in no range. A collector that remembers which part of a large object
was stored to (an old array that took one young store) rescans that part, not
the whole length; a type without the member is traced whole and the slots
outside the range ignored, which is correct and costs the whole object. A type
with a ranged trace and no `trace` is invalid: `trace` is what it must agree
with, and every walk but a ranged rescan still calls it. The mark-step instrument's store barrier asks
for the stored range, so a ranged trace runs under that torture.

Two such functions in one type are two copies of one logic, which drift. A
tracer in a digest mode sums a mix of each reported slot's offset, its kind
(pointer or encoded word) and its codec, so the sum does not depend on the
order of reporting and changes when a slot is missed, added, repeated any
number of times, or reported with another codec. `trace` is filtered to the
range and `trace_range` is not, so a slot reported outside its range counts
against it. Barrier-verify compares the two over the whole payload at every
walk (`"trace_range disagrees with trace"`), which costs two traces per such
object. `grheap_trace_range_check` compares them on one object over the
coarsest partition and the finest, the whole payload and every byte: a
ranged trace that ignores its range, excludes an end, or tests a slot by a
byte other than its first is right over the whole payload and wrong over some
byte, and one that stops at its first slot is right over every byte. Its cost
is quadratic in the object's size, so it is a test of a type, which an engine
runs in its own suite on an object of each ranged type.

## Weak cells and ephemerons

AD-11: "`gc` reports a cleared weak cell to its engine through the cell's
descriptor." AD-12: "weak references and ephemerons are part of `gc`'s design".
A type may carry a `GRHEAP_WeakSpec`: a weak cell (one slot), an ephemeron
(a key slot and a value slot) or a weak array (many slots), each a raw pointer or a codec-encoded word, and
a `cleared` callback. The type's `trace` must not report these slots; the heap
handles them.

A collection runs, in this order:

```
verify? -> mark roots -> ephemeron fixpoint -> clear weak/ephemeron -> drop dead ids
        -> drop dead shadow entries -> sweep (destroy, poison) -> cleared() callbacks
```

1. **Fixpoint.** For each live ephemeron whose key is marked, mark its value
   and drain; repeat until a pass marks nothing (the value of one ephemeron may
   be the key of another).
2. **Clear.** A live weak cell whose target is not marked gets NULL (word 0);
   a live ephemeron whose key is not marked gets NULL in key and value. They are
   queued as cleared. A dead cell is dropped from the registry without a call.
3. **Sweep**, then
4. **`cleared(heap, payload)`**, once per cell that had a slot cleared, with
   the heap busy: it can read the cell and the report and nothing allocates. It
   is given the heap so that the report needs no global to be read; anything a
   host must see about the clearing it queues, to run after the collection.

The fixpoint is driven by what marking reaches. An ephemeron's value is marked
when its own cell is marked and its key holds, so it becomes ready at exactly two
events: its key being marked, or its cell being marked. Two tables sorted by
address (ephemerons by key, ephemerons by their own cell) are built for the
fixpoint, the marker reports each cell it newly marks through a hook that only
queues what has become ready, and each ephemeron is queued once. A chain registered
against its links used to resolve one link per pass over the registry (4,096 links:
255 ms for one collection, the `ephemeron-chain-4k` bench case; 1.6 ms now). The
tables are working memory from the context's allocator; if they cannot be had the
fixpoint scans the registry as it did, so a collection still never fails.

Weak slots are judged only after the fixpoint, so a weak cell never sees a
target that an ephemeron value was about to keep. A pinned or conservatively
found target is marked and so stays. A slot that is not NULL and does not
decode to a live payload start is counted in `invalid_pointers` and cleared; an
encoded word that fails the tag test is an immediate and left alone (an
ephemeron keyed by an immediate keeps its value, so "a value with a NULL key is
cleared" holds for raw-pointer slots only).

The queue is not a separate structure. The registry entry of each cell has a
`pending` flag; the collector sets it while clearing and the callbacks pass
reads it after the sweep. So the collector allocates nothing, which it cannot
do (a collection never fails). The registry itself is an array appended to at
allocation, **grown before the cell is taken**, so an allocation that fails
changes nothing a caller can see. Arena mode registers nothing and never
clears.

**Rejected: a weak cell as a slot kind** (a `grheap_trace_weak` a type's `trace`
reports). It reads like the rest of tracing and is wrong in two places: `trace`
is called more than once per collection (on an overflow rescan), and a weak
slot has to be judged after marking, not during it, so every `trace` call would
need to remember weak slots for a pass the collector has not started. A spec
the heap owns is read once, at the right time.

**Rejected: a registry the engine owns.** An engine would register each cell
(a call per allocation, in a language that makes thousands), and a cell it
forgot would never clear. The type says what the object is; the heap finds it.

**Rejected: a callback queue the engine owns** (the heap reports and the engine
queues). AD-11 says the *engine* owns its own job queue, and it does: `cleared`
is the report. But a heap that calls the engine from inside the collector is a
heap that runs engine code in the collector, which AD-12 forbids. The heap
owns the queue's *timing* (after the sweep, busy) and the engine owns what
`cleared` does with it.

**Rejected: running `cleared` before the sweep.** It would see cells whose
neighbours are half-destroyed, and could not be told that the target's
`destroy` had already run.

### Weak arrays

A table of weak references (an atom table, a cache of what compiled code has
seen) is one object with many weak slots, not one weak cell per entry. A weak
cell per entry costs a header, a registry entry and a callback per slot, and
a table of ten million entries is ten million registrations. A weak array is a
`GRHEAP_WEAK_ARRAY` spec: the slots are every 8 bytes from `target_offset` to
the end of the payload. **The count is the payload's size**, so the object's
capacity and its slot count cannot disagree; an unused slot is zero, and a table
that grows is a new object. A tail that is not a whole number of slots is
refused at allocation.

Clearing is the weak cell's, slot by slot, after the same fixpoint, so a weak
array never sees a target that an ephemeron value was about to keep. What is
new is the report. A table whose entry died must unlink it (from a hash chain, a
bucket), so `cleared(payload)` has to say *which* slots, and the collector
cannot allocate to say it. The answer is made when the object is: a registry
entry for a weak array carries one bit per slot, allocated with the array
(before its cell is taken, so a refused allocation still changes nothing), and
the clearing walk sets the bit of each slot it zeroes. After the sweep
`cleared(payload)` is called once, and reads the bits through
`grheap_weak_cleared_next(heap, payload, &cursor, &index)`, in increasing index
order; when `cleared` returns the bits are reset. So a collection allocates the
same whether it clears one slot or all of them, and the work is linear in the
slots plus the bit words.

**Rejected: a tombstone word in the slot.** It needs no memory, but a cleared
slot must read as empty (zero), an encoded slot has no word that is not a
possible immediate, and a reader that races the report would see a value that
is neither a reference nor empty.

**Rejected: zeroing after the report.** Leaving the dead word in the slot and
finding it later (it names no live object once the sweep has run) breaks when a
moving pass runs between, because a new cell can take the dead one's address.

**Rejected: an index list the collector allocates.** A collection never fails;
a list that may not be had would have to be dropped, and the table would keep
an entry for an object that is gone.

In an image, a weak array's slots are resolved once the strong closure is
final, one at a time: a slot whose target is in the image is kept as a record,
any other is written cleared. An array adds nothing to the closure, so there is
nothing to wait for.

### A weak range

A weak array fixes its slots' place in the type: every object of the type has
them from `target_offset` to the end. An engine's host-defined object types
(one heap type serving every layout a host declares: a header, strong slots,
weak slots, raw bytes) need the place to come from the object. So a weak spec
of kind `GRHEAP_WEAK_RANGE` names no offset, and the type carries
`weak_range(payload, bytes, &first_offset, &count)`, plain C that reads the
payload. Its slots are then exactly a weak array's: the same clearing walk, the
same report (indices count from `first_offset`), the same image resolution,
the same relocation, the same `grheap_weak_read` contract. One function,
`grheap_weak_run`, gives every walk the run of slots for either kind, so there
is no second copy of any of them.

The function is a host callback, and it runs during a collection, but only in
the sense a type's `trace` does: it reads the object's bytes and returns. It
cannot allocate, store, or reach anything outside the payload, and nothing a
guest supplies runs.

The report's bits are allocated with the object, as an array's are, but at
allocation the range is not yet known (a new object is zero-filled, and the
engine writes its header after): so they are sized for the most slots the
payload could hold, `bytes / slot width`, which bounds every range that fits.
A range that does not fit (misaligned, or running past the payload) is taken
as empty everywhere, so no walk reads outside the object, and barrier-verify
reports it as a violation. A slot leaves the range only by being stored 0
first; one that leaves holding a value is a reference that left the traced set
without a store, which barrier-verify already reports.

The function is a member of the type, not of the weak spec, because every
spec in use is written positionally and a new trailing member would make each
of them an incomplete initialiser; the type is versioned by `struct_size`,
which is what a trailing member needs.

### Ephemeron tables

What a weak array is to weak cells, an ephemeron table is to ephemerons. An
engine's weak maps, its atom table and its shape-transition table are tables of
key-value ephemerons, and one ephemeron object per entry costs a header, a
registry entry and a size-class cell each. A `GRHEAP_EPHEMERON_TABLE` spec
makes pairs of slots from `target_offset` to the end of the payload, a key and
then its value. The tail must be whole pairs, and an unused pair has a null
key; the slots before `target_offset` are the engine's own (a count, a hash
seed, its tombstones).

**Each pair is an ephemeron, exactly.** It is judged by the same rules, in the
same fixpoint as every single ephemeron, so a value of one pair may be the key
of another pair, of another table or of a single ephemeron, in either order.
The indexed fixpoint's unit is the pair: a sorted table of the live keys says
which pairs a newly marked object is the key of, and a sorted table of owners
says which table it is. A newly marked table considers each of its pairs once;
each pair is queued at most once. So the work stays linear in the pairs times
a log, as it was in the ephemerons. When the fixpoint cannot get its memory,
the rescanning fixpoint walks every pair of every marked table per pass.

After the fixpoint, a pair whose key is dead has both slots cleared, and an
invalid value under a live key is cleared and counted, as for an ephemeron.
Each cleared pair counts once in `ephemerons_cleared`. The report is the weak
array's: one bit per pair, allocated with the table, read through
`grheap_weak_cleared_next` as pair indices, so a collection allocates nothing
to make it.

Every key and value slot is one of the table's run of slots
(`grheap_weak_run` gives twice the pairs), so the walks that only need "every
weak slot" (relocation, the poison arm, barrier-verify, `grheap_weak_read`)
take a table with no code of their own. Only what reads a pair as a pair has a
branch: the fixpoint, the clearing walk, retention queries, mark-step torture
and the image take. In an image, each round of the take brings in the value of
every pair whose key is already in the image (or is an immediate), which can
put another pair's key in; once the closure is final, a pair whose key is in
the image is written as records, and any other is written cleared.

**Rejected: a table of single ephemerons.** It needs no new kind, but it is
the per-entry cost the table exists to remove.

**Rejected: a weak array of keys and a strong array of values.** A strong value
keeps its key alive whenever the value reaches the key, which is the cycle
ephemerons exist to collect.

### Reading a weak slot

A collector that marks while the program runs may find a weakly held object
unmarked, and a reference loaded from the slot and stored into an object the
marker has already finished is invisible to a snapshot barrier: the object is
freed while reachable. So a weak slot is never loaded directly. `grheap_weak_read`
returns the referent as a strong reference (and, while a snapshot cycle runs,
keeps it alive), `grheap_weak_read_word` returns the stored word, and
`grheap_weak_equals` compares without making a reference. A slot that is empty,
cleared or names no live object reads as NULL (zero), and a collection clears
all of a cycle's dead slots at once, so a reader never sees a table half
cleared. A weak read is not a GC point: it allocates nothing and moves nothing,
so a raw reference held across it stays valid. Today the collector is
stop-the-world and the entry is a lookup; the contract is what lets a marking
collector arrive without changing an engine.

**The poison arm** catches a load that skipped the entry. With it on
(`grheap_options_set_weak_poison`, or `GRHEAP_WEAK_POISON=1`) the heap keeps
every non-zero weak slot XORed with a mask of its own: odd, so a masked pointer
is unaligned, with the top bit set, so it is no user address, and different for
each heap. The store entries apply the mask when the destination is a weak slot
of its holder; the collector, an image take and restore, and the relocation
pass remove and re-apply it; the read entries remove it. Engine code is the
same with the arm on or off. A direct load then yields a word that is not a
reference, and marking reports, as a verify violation (counted, or fatal under
`GRHEAP_VERIFY_ABORT`), a precise slot whose word with the mask removed names a
live object: the weak slot was loaded without the entry and stored somewhere
the heap traces. Zero is never masked, so an empty slot reads as empty either
way. A copy from one weak slot to another is a `grheap_weak_read_word` and a
store, never a block copy, because a block copy would carry the mask.

**Rejected: a check in the read entry alone.** The entry cannot see the loads
that skip it; only a representation that makes the skipped load wrong does.

### Allocation with a lifetime hint

`grheap_alloc_with(heap, type, bytes, lifetime, &object)` is
`grheap_alloc_sized` plus a `GRHEAP_Lifetime`: `GRHEAP_LIFETIME_DEFAULT` or
`GRHEAP_LIFETIME_LONG`. The hint changes what an allocation costs and never what
it means: both values obey every rule above, and a long-lived object is
collected when unreachable like any other. It exists so that a collector with an
old generation can create what is known to live long (shapes, atoms, a realm's
intrinsics, what a restore makes) in that generation and not copy it out of the
young one. This collector has one generation, so today the hint costs one
counter, `long_lived_allocations`, and a value outside the enum is refused so a
later hint is never silently read as the default.

## Stable IDs and the identity hash

AD-12: nothing outside `gc` keys by address; an ID is unique within its heap and
holds its object weakly; issuing one never triggers a GC; an identity hash comes
from `gc`. `grheap_id_of` returns the object's ID, assigning the next one
(monotonic from 1, never reused) if it has none. `grheap_object_of_id` resolves
one, and refuses an unknown or dead ID. `grheap_identity_hash` is a mix of the
ID, so it is the same whether or not the object moves.

Two structures, both in the context's allocator: a **dense array** of
`{id, object}` sorted by ID (IDs are appended in increasing order, so it stays
sorted, and lookup by ID is a binary search), and an **index** from object
address to array position, open addressing with linear probing and no
deletion, rebuilt when the array is compacted by a collection that dropped IDs
and when it grows. The index is the one place in the heap that is keyed by an
address, which AD-12 allows inside `gc`; **a moving collector re-keys it** (it
would rebuild it from the new addresses) and nothing outside the heap would
notice. A collection removes the entry of every unmarked object before its
`destroy` hook runs.

Growth failure is `ERR_LIMIT` or `ERR_OOM` per the heap's rule, with nothing
changed: the new index is built before the array grows, and each is discarded
if the other cannot be had.

**Rejected: an ID in the header.** It costs 8 bytes in every object for a
property most objects never use, and a number stored in the object has to be
kept in step with the table that finds it (an ID with no entry, or an entry for
an object that no longer has one).

**Rejected: the address as the ID, or as the hash.** It is the first thing
AD-12 prohibits: the day an object moves, every hash table keyed by it is wrong.

**Rejected: a hash table keyed by ID.** The array is sorted for free, a lookup
by ID is a binary search with no hashing, and the dense array is what a debugger
walks to list the IDs it has handed out. The only hash table is the one the
other direction needs.

**Rejected: a separate identity hash.** One mechanism, one table; the hash of an
object that has been asked for its hash is its ID's mix, and asking assigns the
ID.

## Heap images

A heap image (`image.h`) is the heap's half of a context snapshot: the objects
a context's roots reach, frozen in a form that holds no address, so that many
contexts can start from the same warmed-up heap. The stack's design reserves
the seam (AD-12: nothing is keyed by address, and no host pointer is stored in
a heap), and context snapshots are what it is for.

**Which build wrote it.** The heap's key carries the heap's build identity,
`GRHEAP_BUILD_ID`, as its `snapshot_identity`. That is a digest of the heap's
sources, headers and Makefile, generated at build time and not installed.
runtime-core writes it into the heap's blob and refuses, as unsupported and
before the key's restore hook runs, a blob from another build of the heap.
Until a decision says which images a later build must read, a heap image in a
snapshot is private to one build.

**What an image is.** *Data about objects*, not memory. For each object
reachable from the roots a context's sources report: its type's *name*, its
payload bytes with every slot the type's `trace` reports turned into an *index*
into the image, its stable ID if it had one, and whatever extra bytes the type's
`snapshot` hook wrote. For each precise root slot: a plain word, or an index.
The next ID to issue, and the value codec, are copied. The image is a single
block of bytes, reference-counted with an atomic count, immutable, may outlive
the heap it came from, and can be instantiated any number of times and on any
thread. It takes no heap id: a restored heap has its own.

**An image is its bytes (RH-8).** The block `grheap_image_bytes` lends is the
whole image, and `grheap_image_from_bytes` reads one back from bytes held
anywhere (a file, a socket, a mapping), at any alignment, as hostile input:

    prefix   "GRHIMAG\1" | kind u16 (1) | version u16 (1) |
             producer length u8 | producer | identity length u8 | identity
    header   18 u64: flags, pointer bytes, next id, then the counts of objects,
             types, roots, slots and codecs, the offsets of the types,
             objects, slots, codecs, roots, strings, layouts, data and extra
             sections, and the total size
    sections fixed-size records, every field little-endian

No struct is written as memory: each record is encoded field by field, so the
bytes of an image are the same on every host for the same heap, and two takes
of the same heap are byte-identical. The sections follow the header in order
and each count must fill exactly the room before the next. The reader answers
in three kinds: `ERR_CORRUPT` for bytes that are not a well-formed image (a
reason says which check), `ERR_UNSUPPORTED` for a well-formed image this build
will not read (another kind, version, producer or build identity), and
`ERR_LIMIT` for one past `GRHEAP_IMAGE_MAX_BYTES` (2^36) or
`GRHEAP_IMAGE_MAX_OBJECTS` (2^28), caps that hold a hostile count away from
the allocator. The prefix and header are read on the caller's bytes, so a
refused image costs no copy; then the bytes are copied and every section is
checked (names, recorded layouts, object bounds against their layouts, slot
widths, roots, unique stable IDs) before an image exists. A snapshot carries
the same bytes as the heap key's blob.

**Portability is the type's choice.** A payload is the type's bytes, and only
the type knows which of them are integers. A type that gives a *layout*
(`GRHEAP_Layout` in `type.h`) describes its payload as a head of fixed size
and, for a variable-sized object, a repeated element, each covered exactly
once by fields: an unsigned integer of 1, 2, 4 or 8 bytes, bytes copied as
they are, or padding. An image writes a laid-out payload's integers
little-endian and its padding as zero, and records the layout beside the type;
a restore requires the destination's layout of that name to be equal, or
refuses with `ERR_UNSUPPORTED` naming the type. Every traced or weak slot of a
laid-out type must sit on an integer field of the slot's width (eight for an
encoded word, a pointer's width for a raw pointer), which the take checks, so
the image never carries a slot inside bytes it does not understand. A type
with no layout is written in its taking host's order, with header flag bit 0
saying whether that host was big-endian, and a restore on a host of another
byte order or pointer width refuses it with `ERR_UNSUPPORTED` naming the type.
Layouts are optional on design grounds: an image is also the in-process and
same-host format, where host order costs nothing; a layout is one more table
that can disagree with the struct it describes (the take's checks catch a slot
outside it, not a field of the wrong width); and a host-order type is refused
cleanly, never misread. Host instances (`GRHEAP_HOST_INSTANCE_TYPE`) are laid
out by the heap, which defines their payload: the header's integers, the type
pointer as padding (the snapshot hook clears it and the restore hook sets it,
so a planted address is zeroed rather than trusted on a refused restore), and
then 8-byte words: the value slots, the raw bytes (cleared; the host type's
`encode` carries them) and the canary. An image of instances therefore reads
on any byte order and pointer width, as far as each host type's `encode` is
portable.

**Why it failed.** Core's snapshot failure record names only the heap's key,
and its reasons are static. `grheap_image_failure` returns the last take's or
restore's result, the type it was about and a static reason; the key hooks
pass the same reason to core. A type name the destination does not resolve is
named by a copy the heap keeps until its next take or restore, since the image
it came from may be released first.

**The planted length.** The heap knows where an object's bytes are, not what
they mean: an integer field that a type later uses as a length or an index is
whatever the image says. A type whose payload holds such a value checks it in
its `restore` hook, which may refuse; the restore then removes everything it
made. The tests plant a length past a type's buffer as the control.

**How it is taken.** By the same walk the collector trusts. The roots are
enumerated through the context's sources in the collector's order; every object
found is numbered in discovery order, copied, and walked with its type's `trace`
and the tracer in a third mode (beside MARK and VERIFY): IMAGE. A slot that
names a live object becomes a record `{offset, target, kind}`, and the copy's
slot is cleared (zero for a raw pointer; for an encoded word, the word without
its address bits, so a tag the codec has survives). A type that is correct for
the collector is correct for an image, and the one new duty is naming what is
not heap. The take refuses, with `ERR_INVALID` and no change, whatever it
cannot carry: a registered C root (a pointer the heap cannot rewrite), a handle
or a pin (a keep-alive the destination cannot recreate), a conservative range
that a source reports as non-empty (the words in it are guesses), a type with
no name or one that shares its name with another type, a slot reported outside
its payload, a pointer word the codec cannot encode back to itself, and a
laid-out object whose size or slots its layout does not describe. Weak cells
and ephemerons are carried as the value codec section describes. A root or a payload slot that names nothing live (a stale word)
is not an error: the collector skips it, so the image carries the slot cleared,
and no address.

**How it is restored.** In three steps, which the heap key spreads over the
phases of a context restore: APPLY makes every object (a cell from the heap's
own allocator, charged to the context's memory budget; the heap's allocation
path, where a collection can run, is not used, so none can), copies the
payloads, patches the recorded slots with the new addresses, runs the types'
`restore` hooks in the image's order with the heap busy, records the slots for
barrier-verify (so that every restored reference counts as stored through the
barrier, which is what the instrument requires of a heap object), and adopts the
stable IDs; PREPARE checks that the context's root sources report as many
slots as the image has and no range; COMMIT writes them. The ID table is rebuilt
from the new addresses, which is the one place the heap keys by address. A
failure before COMMIT removes exactly the objects APPLY made: in a collected
heap every other cell is marked and a sweep frees the rest, so the sweep's own
bookkeeping applies (the `destroy` hooks run once, shadow entries are forgotten,
free lists are rebuilt). An arena cannot free one object, so what a failed
restore made stays until the arena is reset, unreachable.

A destination that does not match is refused *before* anything changes (the
CHECK pass of a context restore): a different value codec, a type name the host's
resolver does not know, a layout or a byte order the type cannot be read in, a
resolved weak spec whose slots fall outside the payload, extra bytes for a type
with no `restore`. `grheap_image_instantiate` also refuses a heap that holds an
object or an ID. (A context restore into a fresh execution is the one place a heap
is not empty: the engine has already made an object of its own, the preallocated
out-of-memory error, which the restore leaves behind unreachable once its root
slot is overwritten; the key's restore does not insist on an empty heap, only on a
fresh ID numbering.)

**Types with host pointers.** A payload that holds an address outside the heap
(a pointer to a library member, to a registry) cannot be in an image as it is.
The type gives `snapshot` and `restore` hooks: `snapshot` is handed a *copy* of
the payload, clears the pointer in it and writes what it named, by name;
`restore` is handed the new object, resolves the name at the destination and
stores the pointer. A type with neither is copied verbatim, so its documentation
must say it holds nothing but plain data and the slots `trace` reports. The test
that proves it holds is a scan of an image for every address of the source (the
objects, the roots, the types), with a type that forgot its hook as the control
that the scan finds one; the same scan runs over a laid-out image, with a type
that keeps an address in bytes it calls plain as its control.

**A subgraph, merged into a live heap (RH-16).** A context image replaces a
heap; a realm brought into an agent that is already running has to join one.
`grheap_image_take_subgraph` takes the objects reachable from roots the caller
states (payload pointers) rather than from the context's root sources, and
`grheap_image_instantiate_subgraph` makes them in a heap that may hold
anything, returning the new roots in the order they were stated. Header flag
bit 1 marks such an image, and each call refuses the other kind: a subgraph has
no root slots to write, and a whole heap's numbering cannot merge.

- *Externals are named, not carried.* The take's environment
  (`GRHEAP_SubgraphEnv`) has an `external` test. An object it accepts (an
  engine's atom, symbol, shape or intrinsic) is not walked: a slot that
  references it, strong or weak, records its index in a table of names instead
  of an object index (slot kind bit 2). The test is asked once per distinct
  object. Two externals with one name, an empty name or one past
  `GRHEAP_IMAGE_MAX_EXTERNAL_NAME` refuse the take, and so does a stated root
  the test accepts: the roots are what the subgraph is closed over. Names are
  bytes with a length, since an engine's atom may hold any code unit. The
  destination resolves every name once, before it makes anything, through a
  resolver passed to the merge call; a name it does not resolve to a live object
  of the heap refuses the merge, and `grheap_image_failure` keeps a copy of it
  (`external`, `external_length`). The resolver is a parameter rather than a
  member of `GRHEAP_RestoreEnv` because the merge is the only call that reads
  it, and a parameter cannot be silently absent where it is needed.
- *Weak slots* follow the whole-heap rule with "in the image or external" as
  the test: a weak slot to an external is kept by name, an ephemeron whose key
  is external holds its value, and a weak slot to anything else outside the
  subgraph is written cleared.
- *What does not refuse it.* The whole-heap take refuses registered roots,
  handles and pins because those are roots it cannot carry. A subgraph's roots
  are stated, so none of them matters, and a pinned object inside it is copied
  like any other.
- *IDs are fresh, hashes are kept.* The destination has issued IDs already, so
  a merged object cannot keep its own. Each one that had an ID is given the
  heap's next one, and keeps the identity hash it answered with: an ID entry
  holds the number its hash mixes (`hash`), which is its own ID except for a
  merged object, and every image records it (`hash_id`), so a whole-heap image
  of a heap that received merged objects keeps their hashes too. A hashed
  container among the merged objects stays valid with no hook to rehash it. It
  costs eight bytes per ID entry, paid only by objects that were asked for an
  ID. A subgraph image numbers its IDs as ordinals in image order, so a retake
  from the destination is byte-identical to the image it came from. A payload
  that stores another object's ID as a number (rather than a slot) is not
  portable into a live heap; nothing in the stack does that.
- *Refusal leaves the heap as it was:* its objects, IDs (count, numbering and
  contents) and weak registrations. A failure after the cells were taken (a
  `restore` hook that refuses) sweeps exactly the cells the merge made, as the
  whole-heap restore does, and a merge's IDs are appended last, after every step
  that can fail. The allocation counters and free lists are not part of the
  promise: the cells were taken and given back. The new objects are reachable
  only through the returned roots, so the caller roots them before its next
  allocation, which may collect.

*Rejected:* externals by address with a fixup table, which ties the image to
one process, the thing the bytes form removed; the heap knowing atoms or
shapes, which it cannot without knowing an engine's types (the same argument as
the type resolver's); remapping IDs and asking each type to rehash, which every
hashed container would have to implement to do what a recorded hash makes
unnecessary.

**Rejected alternatives.**

- *Restoring at the same addresses.* The page provider picks addresses, so the
  restore would have to ask it for a particular one. That ties a snapshot to one
  process layout, makes sharing between contexts impossible (two contexts cannot
  hold one address), and fails whenever the address is taken. It also carries
  every function pointer in a type descriptor into a "frozen" object.
- *Copying whole spans.* It is the cheapest take, and it copies free cells,
  stale words and padding, whose contents are not the program's; it is the same
  address problem; and it makes the image's size the heap's footprint instead
  of the live data's. The walk the collector already trusts takes only what is
  reachable.
- *A type registry in the heap.* The heap would then know every type of every
  engine and resolve names itself. The host knows its types (a resolver is a
  small function over a table it already has), and a registry in the heap is one
  more piece of process-wide state (CONVENTIONS section 13).
- *Rewriting slots in place in the live heap and copying the result.* It makes
  the take mutate what it is photographing, and a failure half way leaves the
  source corrupt; the copy is cleared, not the original.
- *Running `trace` again at restore to find the slots.* It depends on the
  payload that the take cleared, and `trace` is free to branch on a slot that is
  now an index; the recorded offsets do not.

## The retention query

`retention.h` answers CAP-13: *why is this object still alive?* `grheap_retention_path`
returns the **shortest chain of ordinary references** (a root, then slots a `trace` reports) from a root to one live object,
breadth-first, and it is one chain on purpose: the developer's question is "what
is holding this", and one chain answers it. The set of everything retained is a
heap-dump tool with another design.

**It is the collector's walk with the marking taken out.** Roots come in the
collector's order (registered root slots, handles, pinned objects, then each
context root source), each object's references come from its type's `trace`
through a fourth tracer mode, `GRHEAP_TRACE_RETAIN`, beside MARK, VERIFY and the
image's modes, and a type that is right for the collector is right for the
query. MARK's behaviour is not touched: torture and verify run unchanged. A weak
slot is never an edge (the type's `trace` does not report it). An ephemeron's
value is reached the way `weak.c` reaches it: once the ephemeron itself and its
key are both reached, or the key is an immediate. That hop is marked in the
result, naming the ephemeron, so an object kept alive only that way is still
explained. The hops are found in rounds after the plain walk, as the collector's
fixpoint does, so a chain through an ephemeron is the one the fixpoint would
use. An ephemeron route is considered only after every ordinary route has been exhausted: a longer ordinary chain wins over a shorter one that needs a hop, and "shortest" says nothing about hops. In a hop step the offset is the ephemeron's value slot, not the key's.

**The answer.** A root (kind, the root source's name, the slot's ordinal in
*that* source's enumeration, a conservative word's byte offset in its range) and
one step per object on the chain: its type, and the byte offset in its payload of
the slot that references the next. The target is always the last step. Ties are
broken by the collector's root order, then the type's slot order, so the answer
is deterministic. An object no root reaches (unswept garbage) is a successful
answer, `retained` false: never an empty path presented as success, and never an
error. To name sources, the query needs to call them one at a time, which
`grcore_context_enumerate_roots` cannot do; `runtime-core` gained
`grcore_context_root_source` for it.

**No identity in the result (AD-12).** Nothing is keyed by address *outside* the
heap, and the result stores none as an identity: its addresses are valid only
until the heap next collects or the context next runs, and a host that wants a
durable name asks `grheap_id_of` for the steps it cares about. The result is
made with the allocator the caller gives, so it does not depend on the context.

**When.** The owning thread, with the context parked, paused or at a poll, and
the heap not busy. The query marks the heap busy while it walks, so a `trace` that
tries to allocate (or to ask the query again) is refused exactly as in a
collection. The heap cannot see which phase a handler runs in, so a query from
any phase of a poll is accepted; it reads and changes nothing, so no phase can
be harmed by it. A context that is running between polls is refused.

**What it leaves alone.** No mark bit, pin, ID, statistic, free list or the mark
stack. A `src/heap/digest.c` function folds the heap's bookkeeping (the statistics, every span's allocation, mark and pin bits, free lists and counts, the mark stack's fields, the root and weak registries' and ID tables' sizes) into a 64-bit
value for the tests, which compare it before and after every query, after every
refusal and after every injected allocation failure.

**Scratch.** One array of nodes, which is also the queue (a node is expanded in
the order it was discovered, so the first discovery is the shortest), and an
open-addressing table over it, both from the context's counting allocator (the result alone is made with the caller's) and
grown by doubling, released on every path. A failure to grow ends the query as
`OOM`, or `LIMIT` if the memory budget refused, with everything freed. The
visited set is keyed by address. That is legal for the reason the ID index is
(it lives in `gc`, AD-12) and for a second one: no GC point can occur during the
query, since nothing allocates in the GC heap and the heap is busy, so an
address names one object from the first discovery to the last read. **A moving
collector would have to change this**: key the set by something a move keeps
(a forwarding table, or a transient ID) and translate the result's addresses
through the same table.

**Cost.** About 100 ns per reachable object (`retention-100k`: a full walk of a
100,000-object heap, for an object nothing reaches, takes about 11 ms), against
about 20 ns per object for a mark and sweep; the difference is the hash table
and the node records.

*Rejected:*

- *A back-pointer in every header.* It costs every object a word for a question
  asked rarely.
- *A second marking pass that records parents in the mark bits.* It touches
  MARK, which the collector's correctness and the instruments depend on, and a
  query would then have to restore the bits.
- *An id-keyed result.* It would issue stable IDs as a side effect of asking, and
  AD-12 keys nothing by address *or* by an identity the heap did not give out.
- *Depth-first search.* It is cheaper in scratch and finds a chain, but not the
  shortest, and a long chain through a cache is the less useful explanation.

## Relocation torture

The collector never moves an object (above, "Why mark and sweep"), so nothing
proves that a reference a precise walk reports is one a collector *may rewrite*.
A compiled frame's stack-map slot, a derived pointer, an engine field that its
`trace` reports through a copy: each works today and breaks the first time a
moving collector exists. Compiled call chains make that risk large (AD-28,
CAP-10 of the calls spec), so this library has a test-only mode that moves
objects, to find those references now. It exists only in a build made with
`RELOCATE=yes`.

**What a collection does in the mode.** After marking, weak processing and the
dropping of dead IDs, and before the sweep (`src/heap/relocate.c`):

1. *Choose.* Every marked object that no conservative range hit and no pin
   holds goes into a table of `{from, to}` kept in address order. A conservative
   hit (a mark-time bit per cell, `stay`) or a pin keeps its object in place:
   that is AD-17, a conservative range cannot be rewritten, and it is the only
   exemption. If the table cannot be had, nothing moves in this collection.
2. *Take a new cell for each.* An object whose cell cannot be had stays where it
   is (counted in `stayed_no_cell`). No old cell is reused until every object has
   moved, so no object lands where another was.
3. *Rewrite every reference the collector was shown*, by the new addresses and
   nothing else: registered root slots and handles; every precise slot of every
   root source (with the codec, keeping the bits outside the address); every slot
   a marked object's `trace` reports; and every weak and ephemeron slot in a
   payload. This is done in the *old* cells, before they are copied, so the copy
   carries the rewritten slots and a cycle or a self-reference needs no case of
   its own.
4. *Copy* each old cell to its new one and mark it.
5. *Re-address the tables* that hold an address: the weak registry, the ID table
   and its address index (rebuilt; the dense array is keyed by ID and keeps its
   order), and the barrier-verify shadow table (the entry of a slot inside a
   moved cell follows the cell, and the value of a rewritten slot follows what
   was written to it).
6. *Free and poison every old cell* as a swept one is (every byte after its
   free-list link word `0xDD`), without running its `destroy`: the object lives
   on. A large object's old mapping is returned to the provider whole, as a swept
   one is, so a stale read of it faults instead of reading poison.

The poisoned old cell is the whole detector. A reference that was visited by the
mark but not updated is indistinguishable from a good one until its object moves,
and then it reads poison, the same signal the missing-root gates use. Nothing in
the phase checks anything.

**Contract.** A move happens only inside a collection, which is a GC point, so no
C code holds a stale address across it unless it broke the rules (AD-12, AD-17,
AD-28). It never happens during `grheap_image_take` or a restore (neither
collects, and a collection between a restore's apply and commit moves nothing,
because the restore holds the addresses of what it made). A reference that is
visited but not written (a copy, a root source that reads and does not write), a
field `trace` leaves out, and an address used as a key outside this library's own
tables are the defects it finds. runtime-core's compiled-frame pass keeps a
derived pointer consistent with its base (see its `design.md`).

**Build.** One make variable, `RELOCATE=yes|no` (default `no`, anything else is
an error), in the style of lang-tang's `JIT=` and `WITH_DEBUG=`. The flag stamps
record it. A build with it has its own tree (`build/<os>/<build>-reloc`), and is
installed into a private prefix under the same package name, so a consumer picks
it by `PKG_CONFIG_PATH`; only that build installs `relocate.h`, and `make
check-install` checks that the header is installed exactly when
`grheap_relocation_available()` says the mode is there. The run-time switch is
`GRHEAP_RELOCATE=1` (the default of every new options object, as `GRHEAP_TORTURE`
is) and `grheap_options_set_relocate`, which wins. With torture, which makes a
collection happen at every GC point, it is a move at every GC point.

**The shipped library.** The shared library and the default static archive of a
build without the option contain no relocation code and no relocation symbol: the
Makefile leaves `relocate.c` out, the other files guard the few hooks with
`#ifdef GRHEAP_RELOCATE`, and `make check-no-relocation` reads every symbol name
and string of both artifacts and fails on any relocation name but the query's.
`check-gates` shows that gate failing on the artifacts of a build made with the
option (and passing a clean build), and shows the converse gate
(`check-relocation-present`) failing on a normal build. The only trace of the
feature in a normal build is `grheap_relocation_available()`, which returns
false, a new shipped symbol that exists so that a consumer can fail, not skip,
when it is pointed at a heap without the mode.

**Seen to fail.** `make check-relocation-gates` builds two small programs twice
(a slot reported through a copy, and a field `trace` omits; the planted build
fails under `GRHEAP_RELOCATE=1` naming the poisoned read, passes without it, and
the control passes under it), and the library itself eleven times, each with one
table, slot kind or step left undone (`GRHEAP_PLANT_RELOC_ROOT_STALE`,
`_HANDLE_STALE`, `_SOURCE_STALE`, `_ENCODE_STALE` (the codec word's rewrite),
`_COPY_SKIP` (the copy of the cell), `_WEAK_STALE`, `_WEAKSLOT_STALE`,
`_IDS_STALE`, `_INDEX_STALE`, `_SHADOW_STALE`, `_MOVE_PINNED`). Each has a test
of its own in `tests/unit/test_relocate.cpp`, run alone, and must fail on its
own assertions (or die while it is the test that runs); a failure of any other
test, or a build that failed, does not count as catching it. The control passes
the whole suite. `make test-relocate`
runs every unit test with the mode on, and `make test-torture` under a
relocating build is a collection and a move at every allocation under ASan+UBSan
with barrier-verify. A test that keeps an address in a C variable across a
collection (which is what the mode makes stale) opts its world out with
`unmoved()`.

**Rejected.**

- *Mutating in place with a shadow copy.* It would keep every address and check
  that each reported slot still names a live object. That finds nothing: a stale
  reference to an object that has not moved reads good data, which is exactly the
  state a moving collector turns into a crash. The poison only means something
  if the object really left.
- *A real compacting collector.* It would be the right way to ship a moving
  collector, and it is a different project: it needs a read of every
  conservative pin, a policy for large objects, a plan for the image and the
  snapshot, and a justification in a benchmark. Nothing in the stack's design asks
  for it, and a test mode needs only the property that moves are *possible*.
- *Relocating only the roots.* It would move the registered roots and handles and
  skip the objects' own slots; but a field an engine reports through a copy is
  the defect worth finding, and it lives inside objects.
- *Shipping the mode in every build behind a flag.* A runtime flag in the shipped
  library is code every consumer carries and a symbol every consumer could call,
  and the property to prove is that the shipped collector does not move
  anything. A separate build can be inspected for absence; a flag cannot.

Limits, stated:

- An old *large* object's mapping is unmapped, so a stale read of it faults
  (loud) rather than reading `0xDD`. So does a stale address whose block was
  unmapped because every cell moved out of it.
- The mode finds only a reference the program reads after the move.
- It skips a collection that runs while a restore is pending (between a restore's
  apply and its commit), because the restore holds the addresses of the objects
  it made. A collection in that window keeps them: the mark treats the objects a
  pending restore has made as roots until its commit or abandon, and
  `test_image.cpp` restores through a second key whose apply allocates in this
  heap under torture. The relocation arm of that window is covered by lang-tang's
  snapshot tests passing under it, whose engine does exactly that.

**Cost, and the extra tree.** A build with the option has its own tree and a
second compile of every source. `make check-gates` and the relocation gates need
the artifacts of *both* builds, so each runs a nested `make RELOCATE=no all` and
`make RELOCATE=yes all` (the second is a full build of the library in
`build/<os>/<build>-reloc`, a few tens of seconds), and `check-relocation-gates`
builds the library again for each of its eleven plants. A nested build that
fails fails the gate; nothing is skipped. `make test` of a normal build runs
`check-gates`, so it pays for the extra tree too.

**The private prefix a consumer needs.** A relocation build is installed beside
nothing: its package name is the normal one, so it must never go into a shared
prefix (the one the other libraries are installed into, or `/usr/local`), where
it would replace the heap every consumer links. Make a prefix of its own, say
`<work>-reloc/`, holding runtime-heap's dependencies installed beside it
(cutil and runtime-core, and for lang-tang also unicode, text, regex, chron,
ctang, runtime-jit and runtime-debug: copy a prefix that has them and rewrite its
`.pc` `prefix` lines, or install each library into it). Then `make install
RELOCATE=yes PREFIX=<that prefix>` in `libs/runtime-heap`, and point the
consumer's `RELOCATE_PREFIX` (and `PKG_CONFIG_PATH`) at it. Delete the prefix when
the work finishes.

## Calls (AD-28, CAP-2, CAP-10 of the calls spec)

Calls as deoptimization exits were milestone 1's defect (Corey, 2026-10-05): a
compiled function left compiled code at every call, which made call-heavy code slower
with the JIT than without it and, as a side effect, meant a collection never found
more than one compiled frame. Compiled functions now call each other, so a collection
can be inside a chain fifty or five thousand frames deep, each frame holding
references in registers and frame slots that a stack map names. The call protocol is
`runtime-jit`'s ("Calls between compiled functions"), the walk of the chain is
`runtime-core`'s ("A, part 5"), and the engine's side is lang-tang's; this section is
this library's part and is only that.

**What the collector does with a chain.** Nothing of its own. It asks the core for the
precise roots of every frame, compiled or not, treats each stack-map slot as a root
source exactly as it treats a guest frame's slots, and under relocation torture
(above) rewrites each slot in place in the old cell before the copy. A compiled frame
has no conservative range: AD-17 makes JIT frames precise, which is also what makes a
move legal under them. The chain adds no mark rule, no barrier case and no root kind.

**What proves it.** The relocation torture moves every unpinned object at every GC
point, and the compiled call is itself a GC point (the push of the callee's guest
frame, and the call site's stack map). `runtime-jit` does not depend on this library, so the proof is
lang-tang's: with the relocation build, its `testJit_calls` and `testNative_calls`
(a chain of sixty and of five thousand compiled frames, references in padded frames,
the arguments of a native called from compiled code) run under it, and `make
test-relocate` of lang-tang is the arm. A reference left
out of a stack map is caught by the torture without relocation (the missing-root
gate); a reference that is visited and not updated is caught only with it, by a read
of poisoned memory. lang-tang's planted defects 15, 20 and 27 are the second kind,
and `check-planted-relocate` shows each caught with relocation and passing with
torture alone, so the move, not the collection, is the instrument.

**Rejected.**

- *Scanning compiled frames conservatively.* It would keep a missed stack-map entry
  alive and hide it, pin every object a chain touches so that nothing under a call
  could move, and make the relocation torture prove nothing about the frames it most
  needs to prove something about. AD-17 forbids it.
- *Updating a compiled frame's references through a side table the collector keeps.*
  A second source of truth for where references are, which can disagree with the
  stack map the debugger and the frame differential read.
- *Teaching the heap the compiled frame layout.* It is the core's walk and the code
  metadata's format; the heap sees a slot to read and write and a codec.
- *Calls as deopt exits,* the defect, as a way to keep chains short: it removes the
  chain by removing the speed, and the property to prove would still be unproved on
  the first engine that did not do it.

Cost: none beyond the relocation build's own. The shipped collector contains no
relocation code; the call-heavy figures are lang-tang's ("Calls, measured"), and this
library's benchmarks, below, are unchanged by calls.

## CI

`.github/workflows/ci.yml` runs the jobs AD-16 names for `gc`: both compilers
(with install and a consumer), ASan+UBSan, TSan, Valgrind, the torture modes
(`make test-torture` and `make check-dynamic-gates`), a coverage floor of 80, and
Windows under MSYS2. The setup action builds cutil and `runtime-core` into one
prefix, in dependency order. It is the same shape as
`runtime-core`'s and `compress`'s. It cannot be run from here, and it has not
been run: it was checked only for being valid YAML that names these jobs.

## What is not here

No portable form for a type that gives no layout (it is read only on a host of
its taker's byte order and pointer width).
No whole-heap image of a heap with a C root, a handle, a pin or a conservative
range (a subgraph image, whose roots are stated, has no such limit). No image
that follows a slot outside its object's payload. No moving collector (the test-only relocation torture moves, to find what one would break), no generations, no concurrent or incremental marking, and no stack
scanning of its own: a stack's words come from a root source, the embedder's or
A's. (The relocation torture moves objects in a test-only build; it is not a
moving collector for production.) No host scheduling entries yet (pressure, idle time, a quiet window, growth and a ceiling, extended statistics): their shape is above, under "When it collects". No real barrier (store or remembered-set work): the contract above is the
design, and barrier-verify polices the discipline. No shared heap: the shared
variant of the contract is designed, not built (AD-7, tier 2). A weak cell's
`cleared` callback cannot allocate in the heap; an engine that wants to enqueue
a job copies what it needs into its own memory.
