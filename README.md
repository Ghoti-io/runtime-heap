# Ghoti.io Runtime-heap

Garbage collection for C programs. You describe what your objects look like,
allocate them, and never free them: the library finds the ones nothing points to
any more and frees them for you, even when they point at each other.

**Want to run scripts?** Start with
[Lang-tang](https://github.com/Ghoti-io/lang-tang) (templates and scripts) or
[Lang-wasm](https://github.com/Ghoti-io/lang-wasm) (WebAssembly) instead. This
library is for people building a language, or a C program whose data is a tangle
of objects that is hard to free by hand.

It is written in C17, works from C++, and is part of the
[Ghoti.io suite](https://github.com/Ghoti-io/suite).

**Contents:** [A first look](#a-first-look) · [Get it](#get-it) · [What's in the box](#whats-in-the-box) · [How it fits with the other runtime libraries](#how-it-fits-with-the-other-runtime-libraries) · [Good to know](#good-to-know) · [Learn more](#learn-more) · [Platforms](#platforms-and-status) · [Working on Runtime-heap](#working-on-runtime-heap)

## A first look

This program, `show.c`, makes two people who are each other's best friend. Neither is
freed while the program holds one of them. Once it lets go, both are.

```c
#include <ghoti.io/runtime-heap/runtime-heap.h>
#include <stdio.h>

typedef struct {
  int age;
  void * best_friend;
} Person;

// Tells the collector where the pointers in a Person are.
static void person_trace(GRHEAP_Tracer * tracer, void * object) {
  Person * person = object;
  grheap_trace_slot(tracer, &person->best_friend);
}

// Runs just before a Person is freed.
static void person_destroy(void * object) {
  Person * person = object;
  printf("freeing the person aged %d\n", person->age);
}

static const GRHEAP_Type person_type = GRHEAP_TYPE_INIT(
    "person", sizeof(Person), person_trace, person_destroy, NULL, NULL, NULL);

int main(void) {
  GRCORE_Group * group = NULL;
  GRCORE_Context * context = NULL;
  GRHEAP_Heap * heap = NULL;
  void * ada = NULL;
  void * bob = NULL;
  int status = 1;

  if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK
      || grcore_context_create(group, NULL, &context) != GRCORE_OK
      || grheap_heap_create(context, NULL, &heap) != GRHEAP_OK) {
    goto done;
  }

  // Whatever `ada` points to is now kept alive, and all that it leads to.
  if (grheap_root_add(heap, &ada) != GRHEAP_OK
      || grheap_alloc(heap, &person_type, &ada) != GRHEAP_OK
      || grheap_alloc(heap, &person_type, &bob) != GRHEAP_OK) {
    goto done;
  }
  ((Person *)ada)->age = 36;
  ((Person *)bob)->age = 41;

  // Pointers inside objects are always written with grheap_store().
  if (grheap_store(heap, ada, &((Person *)ada)->best_friend, bob)
          != GRHEAP_OK
      || grheap_store(heap, bob, &((Person *)bob)->best_friend, ada)
          != GRHEAP_OK) {
    goto done;
  }

  printf("collecting while we hold ada\n");
  grheap_collect(heap);
  ada = NULL;
  printf("collecting after letting go\n");
  grheap_collect(heap);
  status = 0;

done:
  if (context) {
    grcore_context_destroy(context);  // Destroys the heap too.
  }
  if (group) {
    grcore_group_destroy(group);
  }
  return status;
}
```

It prints:

```
collecting while we hold ada
collecting after letting go
freeing the person aged 36
freeing the person aged 41
```

## Get it

Runtime-heap comes with the Ghoti.io suite. Follow the
[suite's instructions](https://github.com/Ghoti-io/suite) to build and install
the libraries, then compile your program with:

```bash
cc -o show show.c $(pkg-config --cflags --libs ghoti.io-runtime-heap-0)
```

The suite's "Use a library in your program" section covers the setup this
command needs.

## What's in the box

`<ghoti.io/runtime-heap/runtime-heap.h>` includes everything a program needs.

| I want to... | Header | Start with |
| --- | --- | --- |
| Create a heap, allocate and collect | [`heap.h`](include/ghoti.io/runtime-heap/heap.h) | `grheap_heap_create()` |
| Describe my objects | [`type.h`](include/ghoti.io/runtime-heap/type.h) | `GRHEAP_TYPE_INIT` |
| Keep an object alive from C | [`roots.h`](include/ghoti.io/runtime-heap/roots.h) | `grheap_root_add()`, `grheap_handle_create()`, `grheap_pin()` |
| Write a pointer into an object | [`store.h`](include/ghoti.io/runtime-heap/store.h) | `grheap_store()` |
| Choose when to collect, or free everything at once instead | [`options.h`](include/ghoti.io/runtime-heap/options.h) | `grheap_options_create()` |
| Point at an object without keeping it alive (a weak reference) | [`type.h`](include/ghoti.io/runtime-heap/type.h), [`weak.h`](include/ghoti.io/runtime-heap/weak.h) | `GRHEAP_WeakSpec`, `grheap_weak_read()` |
| Give an object a lasting number or a hash | [`id.h`](include/ghoti.io/runtime-heap/id.h) | `grheap_id_of()` |
| Find out why an object is still alive | [`retention.h`](include/ghoti.io/runtime-heap/retention.h) | `grheap_retention_path()` |
| Save a set of objects and recreate them in another heap | [`image.h`](include/ghoti.io/runtime-heap/image.h) | `grheap_image_take()` |

The [`examples/`](examples/README.md) directory has complete programs for
keeping objects alive, weak references and hunting a leak.

## How it fits with the other runtime libraries

| Library | What it adds to a language |
| --- | --- |
| [Runtime-core](https://github.com/Ghoti-io/runtime-core) | Limits, pausing, and the stack of calls a program is in. The other three need it. |
| **Runtime-heap** (this one) | Memory for the program's values, with garbage collection |
| [Runtime-jit](https://github.com/Ghoti-io/runtime-jit) | Turning busy functions into machine code |
| [Runtime-debug](https://github.com/Ghoti-io/runtime-debug) | Breakpoints, stepping and looking at variables |

A heap always belongs to a Runtime-core context, even in a program with no
language, and the context's memory limit covers it.

## Good to know

- **Any allocation may collect.** An object you hold only in an ordinary C
  variable can be freed by the next `grheap_alloc()`. Register the variable with
  `grheap_root_add()`, or use a handle or a pin.
- **Never write a pointer into an object directly.** Use `grheap_store()`, also
  for `NULL`.
- **`trace` must mention every pointer.** If you leave one out, the object it
  points to can be freed while you still use it.
- **Test with torture mode.** Run your program with `GRHEAP_TORTURE=1` in the
  environment and it collects at every allocation, so the mistakes above show up
  at once. `GRHEAP_VERIFY=1` catches pointers written without `grheap_store()`.
- **New objects are filled with zeros,** and objects never move.
- **Running out has two results.** `GRHEAP_ERR_LIMIT` means the context's memory
  limit said no. `GRHEAP_ERR_OOM` means the system did.
- **One thread at a time.** A heap belongs to the thread that owns its context,
  and moves with it.

## Learn more

[Design](documentation/design.md) covers how objects are found and freed, weak
references, images and the testing modes. For the full reference, run
`make docs` and open `docs/html/index.html`.

## Platforms and status

Runtime-heap has not had its first release, so its API can still change.

A collection stops the program until it is done: there is no background or
step-by-step collection.

| Platform | State |
| --- | --- |
| Linux on x86-64 | The main platform |
| Linux on arm64 | Tested |
| Windows on x86-64 | Built with MinGW and tested under Wine, not on a real Windows machine |
| macOS | No test results |

## Working on Runtime-heap

Runtime-heap needs [CUtil](https://github.com/Ghoti-io/cutil) for the basics and
[Runtime-core](https://github.com/Ghoti-io/runtime-core), whose contexts it
attaches to. The suite installs them for you. The tests also need
[GoogleTest](https://github.com/google/googletest), and the fuzzers need Clang.

From the directory that holds `suite/` and `libs/`, after a local install:

```bash
export PKG_CONFIG_PATH="$PWD/.local/share/pkgconfig"
make -C libs/runtime-heap test PREFIX="$PWD/.local"
```

| Command | What it does |
| --- | --- |
| `make test` | Runs the tests, the examples and the build checks |
| `make test-torture` | Runs the tests with a collection at every allocation |
| `make test-asan` | Runs them with memory and undefined-behavior checks |
| `make examples` | Builds and runs the examples |
| `make bench` | Runs the benchmarks |
| `make help` | Lists everything else |

`make RELOCATE=yes` builds a special copy that moves objects at every collection,
for testing a language. Install it into a prefix of its own;
[Design](documentation/design.md#relocation-torture) explains it.

## License

LGPL-3.0-only. See [COPYING.LESSER](COPYING.LESSER) for the license, and
[COPYING](COPYING) for the GPL text it is written as additional permissions
on top of.

Contributions are not being accepted at this time; see
[CONTRIBUTING.md](CONTRIBUTING.md) for what is useful instead.
