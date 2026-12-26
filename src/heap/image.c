/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Runtime-heap.
 *
 * Ghoti.io Runtime-heap is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Runtime-heap is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * Heap images (AD-11, AD-12): taking one from the objects a context's roots
 * reach, instantiating one into a fresh heap, and the heap key's snapshot
 * hooks that carry one inside a context snapshot.
 *
 * **Take.** The roots a context's sources report are walked in the order the
 * collector walks them; every object found is numbered in discovery order, and
 * each object's payload is copied and then walked with its type's `trace`,
 * with the tracer in IMAGE mode. A slot the type reports that names a live
 * object becomes a record `{offset, target index, kind}` and the copy's slot
 * is cleared (to zero for a raw pointer; for an encoded word to the word
 * without its address bits, so a tag, if the codec has one, survives). The
 * types are recorded by name. A type's `snapshot` hook then gets the copy to
 * clear any host pointer it holds and to write what the pointer named.
 *
 * **Instantiate.** In three steps that the heap key spreads over a restore:
 * APPLY makes every object (a cell from the heap's own allocator, charged to
 * the context's budget; no collection can run), copies the payloads, patches
 * the recorded slots with the new addresses, runs the `restore` hooks, shadows
 * the slots for barrier-verify, and adopts the stable IDs; PREPARE checks that
 * the context's root sources report as many slots as the image has; COMMIT
 * writes them. A failure before COMMIT removes exactly the objects APPLY made
 * (every other cell is marked live and a sweep frees the rest, so the sweep's
 * own bookkeeping, the `destroy` hooks and the shadow forgetting apply).
 *
 * **The bytes (RH-8).** An image is one block of bytes, and the same bytes are
 * what ::grheap_image_bytes lends out, what a context snapshot carries and
 * what ::grheap_image_from_bytes reads back:
 *
 *     prefix   "GRHIMAG\1" | kind u16 (1) | version u16 (1) |
 *              producer length u8 | producer | identity length u8 | identity
 *     header   18 u64: flags, pointer bytes, next id, objects, types, roots,
 *              slots, codecs, and the offsets of the types, objects, slots,
 *              codecs, roots, strings, layouts, data and extra sections, and
 *              the total
 *     sections fixed-size records, every field little-endian
 *
 * No struct is written as memory: each record is encoded field by field and
 * decoded the same way (`put_*`, `get_*`), so the bytes are the same on every
 * host for the same heap. A payload is the type's: with a layout its integer
 * fields are written little-endian and the layout is recorded beside the
 * type; without one it is written as the taking host holds it, and header
 * flag bit 0 records whether that host was big-endian. Everything a restore
 * reads is bounds-checked first, because the bytes may come from anywhere.
 */

#include <ghoti.io/runtime-heap/macros.h>

#include "heap_internal.h"

#include <ghoti.io/runtime-heap/image.h>
#include <ghoti.io/runtime-heap/libver.h>

#include <internal/grheap_build_id.h>

#include <stdlib.h>
#include <string.h>

/* ---- the layout of an image ------------------------------------------ */

#define MAGIC "GRHIMAG\1"
#define MAGIC_SIZE 8
#define KIND_HEAP_IMAGE 1
#define FORMAT_VERSION 1
#define PRODUCER "ghoti.io runtime-heap " GRHEAP_VERSION_STRING
#define IDENTITY GRHEAP_BUILD_ID

/* Header flag bit 0: the payloads of host-order types were written by a
 * big-endian host. Bit 1: the image is of a subgraph (RH-16), whose roots are
 * stated objects and whose slots may name externals; only
 * grheap_image_instantiate_subgraph reads one, and only it reads nothing else.
 * No other bit is defined. */
#define FLAG_BIG_ENDIAN UINT64_C(1)
#define FLAG_SUBGRAPH UINT64_C(2)
/* Type record flag bit 0: the type was laid out, and its layout is recorded. */
#define TYPE_LAID_OUT UINT64_C(1)

#define HEADER_FIELDS 20u
#define HEADER_BYTES (HEADER_FIELDS * 8u)
#define REC_CODEC 40u
#define REC_TYPE (8u + 8u + REC_CODEC + 8u + 8u + 8u)
#define REC_OBJECT (4u + 4u + 7u * 8u)
#define REC_SLOT 16u
/* An external reference: its name's offset (from the image's start, inside
 * the strings section) and length. */
#define REC_EXTERNAL 16u
#define REC_ROOT (8u + 8u + REC_CODEC)
/* A recorded layout: head size u64, element size u64, head count u32,
 * element count u32, then each field as offset u32, width u16, kind u16. */
#define LAYOUT_FIXED 24u
#define LAYOUT_FIELD 8u

/* The header as read. Offsets are from the start of the image. The fields are
 * written in this order except the externals' two, which come last (fields 18
 * and 19); their section lies between the codecs and the roots. */
typedef struct ImgHeader {
  uint64_t flags;
  uint64_t pointer_bytes;
  uint64_t next_id;
  uint64_t nobjects, ntypes, nroots, nslots, ncodecs;
  uint64_t types_off, objects_off, slots_off, codecs_off, roots_off;
  uint64_t strings_off, layouts_off, data_off, extra_off;
  uint64_t total;
  uint64_t nexternals, externals_off;
} ImgHeader;

/* A value codec as the image records it: the one a type's encoded words, or a
 * root source's precise slots, were taken under. A restore requires the
 * destination to use the same, because the words it writes are encoded by it. */
typedef struct ImgCodec {
  uint64_t tag_mask, tag_value, mask, shift, base;
} ImgCodec;

typedef struct ImgType {
  uint64_t name_off;
  uint64_t name_len;
  ImgCodec codec; /* what the type's encoded words were taken under */
  uint64_t flags;
  uint64_t layout_off; /* from the image's start; zero unless laid out */
  uint64_t layout_len;
} ImgType;

typedef struct ImgObject {
  uint32_t type;
  uint32_t nslots;
  uint64_t size;
  uint64_t payload_off; /* from data_off */
  uint64_t id;          /* zero: none */
  uint64_t slots_first; /* index into the slot table */
  uint64_t extra_off;   /* from extra_off */
  uint64_t extra_len;
  uint64_t hash_id;     /* what its identity hash mixes; zero iff `id` is */
} ImgObject;

typedef struct ImgSlot {
  uint32_t offset; /* in the payload */
  uint32_t target; /* an object index, or an external one (SLOT_EXTERNAL) */
  uint32_t kind;   /* 0: a raw pointer; 1: an encoded word in its type's codec;
                      2: an encoded word in the codec table's entry `codec`;
                      plus SLOT_EXTERNAL when `target` is an external */
  uint32_t codec;
} ImgSlot;

typedef struct ImgRoot {
  uint64_t word;        /* the word, or the template of an encoded pointer */
  uint64_t target_plus1; /* zero: the word is as it is */
  ImgCodec codec;       /* what the root source's slot was taken under */
} ImgRoot;

enum { SLOT_RAW = 0, SLOT_WORD = 1, SLOT_WORD_CODEC = 2, SLOT_EXTERNAL = 4 };
#define SLOT_ENCODING(kind) ((kind) & 3u)

struct GRHEAP_Image {
  GRHEAP_Allocator allocator; /* a copy: the image outlives its caller's */
  size_t refs;                /* `__atomic` builtins only */
  size_t size;
  _Alignas(16) unsigned char bytes[];
};

static size_t align8(size_t n) {
  return (n + 7u) & ~(size_t)7u;
}

/* ---- little-endian fields --------------------------------------------- */

static unsigned char * put_u16(unsigned char * p, uint16_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
  return p + 2;
}

static unsigned char * put_u32(unsigned char * p, uint32_t v) {
  for (unsigned i = 0; i < 4u; i++) {
    p[i] = (unsigned char)(v >> (8u * i));
  }
  return p + 4;
}

static unsigned char * put_u64(unsigned char * p, uint64_t v) {
  for (unsigned i = 0; i < 8u; i++) {
    p[i] = (unsigned char)(v >> (8u * i));
  }
  return p + 8;
}

static uint16_t get_u16(const unsigned char * p) {
  return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

static uint32_t get_u32(const unsigned char * p) {
  uint32_t v = 0;
  for (unsigned i = 0; i < 4u; i++) {
    v |= (uint32_t)p[i] << (8u * i);
  }
  return v;
}

static uint64_t get_u64(const unsigned char * p) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 8u; i++) {
    v |= (uint64_t)p[i] << (8u * i);
  }
  return v;
}

static bool host_big_endian(void) {
  const uint16_t one = 1;
  unsigned char first;
  memcpy(&first, &one, 1);
  return first == 0;
}

/* The records, both ways. A record is decoded from bytes already known to be
 * inside the image. */
static unsigned char * put_codec(unsigned char * p, const ImgCodec * c) {
  p = put_u64(p, c->tag_mask);
  p = put_u64(p, c->tag_value);
  p = put_u64(p, c->mask);
  p = put_u64(p, c->shift);
  return put_u64(p, c->base);
}

static ImgCodec get_codec(const unsigned char * p) {
  ImgCodec c = {get_u64(p), get_u64(p + 8), get_u64(p + 16), get_u64(p + 24),
      get_u64(p + 32)};
  return c;
}

static void put_type(unsigned char * p, const ImgType * t) {
  p = put_u64(p, t->name_off);
  p = put_u64(p, t->name_len);
  p = put_codec(p, &t->codec);
  p = put_u64(p, t->flags);
  p = put_u64(p, t->layout_off);
  (void)put_u64(p, t->layout_len);
}

static ImgType get_type(const unsigned char * p) {
  ImgType t;
  t.name_off = get_u64(p);
  t.name_len = get_u64(p + 8);
  t.codec = get_codec(p + 16);
  t.flags = get_u64(p + 16 + REC_CODEC);
  t.layout_off = get_u64(p + 24 + REC_CODEC);
  t.layout_len = get_u64(p + 32 + REC_CODEC);
  return t;
}

static void put_object(unsigned char * p, const ImgObject * o) {
  p = put_u32(p, o->type);
  p = put_u32(p, o->nslots);
  p = put_u64(p, o->size);
  p = put_u64(p, o->payload_off);
  p = put_u64(p, o->id);
  p = put_u64(p, o->slots_first);
  p = put_u64(p, o->extra_off);
  p = put_u64(p, o->extra_len);
  (void)put_u64(p, o->hash_id);
}

static ImgObject get_object(const unsigned char * p) {
  ImgObject o;
  o.type = get_u32(p);
  o.nslots = get_u32(p + 4);
  o.size = get_u64(p + 8);
  o.payload_off = get_u64(p + 16);
  o.id = get_u64(p + 24);
  o.slots_first = get_u64(p + 32);
  o.extra_off = get_u64(p + 40);
  o.extra_len = get_u64(p + 48);
  o.hash_id = get_u64(p + 56);
  return o;
}

static void put_slot(unsigned char * p, const ImgSlot * s) {
  p = put_u32(p, s->offset);
  p = put_u32(p, s->target);
  p = put_u32(p, s->kind);
  (void)put_u32(p, s->codec);
}

static ImgSlot get_slot(const unsigned char * p) {
  ImgSlot s = {get_u32(p), get_u32(p + 4), get_u32(p + 8), get_u32(p + 12)};
  return s;
}

static void put_root(unsigned char * p, const ImgRoot * r) {
  p = put_u64(p, r->word);
  p = put_u64(p, r->target_plus1);
  (void)put_codec(p, &r->codec);
}

static ImgRoot get_root(const unsigned char * p) {
  ImgRoot r;
  r.word = get_u64(p);
  r.target_plus1 = get_u64(p + 8);
  r.codec = get_codec(p + 16);
  return r;
}

/* ---- layouts (type.h) --------------------------------------------------- */

/* Whether a payload of `size` bytes is a head and a whole number of
 * elements. */
static bool layout_fits(const GRHEAP_Layout * l, uint64_t size) {
  if (size < l->head_size) {
    return false;
  }
  if (l->element_size == 0) {
    return size == l->head_size;
  }
  return (size - l->head_size) % l->element_size == 0;
}

/* The field that starts at `offset` of a payload the layout fits, or NULL
 * when `offset` is inside a field or past the end. */
static const GRHEAP_LayoutField * layout_field_at(
    const GRHEAP_Layout * l, uint64_t size, uint64_t offset) {
  const GRHEAP_LayoutField * fields = l->head;
  size_t count = l->head_count;
  uint64_t at = offset;
  if (offset >= l->head_size) {
    if (l->element_size == 0 || offset >= size) {
      return NULL;
    }
    fields = l->element;
    count = l->element_count;
    at = (offset - l->head_size) % l->element_size;
  }
  /* The fields are in order and contiguous (grheap_layout_valid): search. */
  size_t lo = 0, hi = count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2u;
    if (fields[mid].offset < at) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return lo < count && fields[lo].offset == at ? &fields[lo] : NULL;
}

/* Whether a slot of `width` bytes at `offset` sits on an integer field of
 * its own width. */
static bool layout_slot_ok(
    const GRHEAP_Layout * l, uint64_t size, uint64_t offset, size_t width) {
  const GRHEAP_LayoutField * f = layout_field_at(l, size, offset);
  return f != NULL && f->kind == GRHEAP_FIELD_UINT && f->width == width;
}

static void fix_fields(const GRHEAP_LayoutField * fields, size_t count,
    unsigned char * base, bool swap) {
  for (size_t i = 0; i < count; i++) {
    unsigned char * p = base + fields[i].offset;
    if (fields[i].kind == GRHEAP_FIELD_PAD) {
      memset(p, 0, fields[i].width);
    } else if (swap && fields[i].kind == GRHEAP_FIELD_UINT) {
      for (size_t a = 0, b = fields[i].width - 1u; a < b; a++, b--) {
        unsigned char x = p[a];
        p[a] = p[b];
        p[b] = x;
      }
    }
  }
}

/* Between the host's order and little-endian, which is the same reversal
 * both ways, and padding to zero. On a little-endian host only the padding
 * changes. */
static void layout_fix(const GRHEAP_Layout * l, unsigned char * payload, uint64_t size) {
  bool swap = host_big_endian();
  fix_fields(l->head, l->head_count, payload, swap);
  if (l->element_size != 0) {
    for (uint64_t at = l->head_size; at < size; at += l->element_size) {
      fix_fields(l->element, l->element_count, payload + at, swap);
    }
  }
}

static uint64_t layout_bytes(const GRHEAP_Layout * l) {
  return LAYOUT_FIXED + ((uint64_t)l->head_count + l->element_count) * LAYOUT_FIELD;
}

static unsigned char * put_layout(unsigned char * p, const GRHEAP_Layout * l) {
  p = put_u64(p, l->head_size);
  p = put_u64(p, l->element_size);
  p = put_u32(p, (uint32_t)l->head_count);
  p = put_u32(p, (uint32_t)l->element_count);
  for (size_t i = 0; i < l->head_count + l->element_count; i++) {
    const GRHEAP_LayoutField * f =
        i < l->head_count ? &l->head[i] : &l->element[i - l->head_count];
    p = put_u32(p, f->offset);
    p = put_u16(p, f->width);
    p = put_u16(p, f->kind);
  }
  return p;
}

/* Whether a recorded layout is well formed, which grheap_layout_valid says of
 * a type's: read field by field, so no table is built from untrusted bytes. */
static bool recorded_run_ok(const unsigned char * p, uint64_t count, uint64_t size) {
  uint64_t at = 0;
  for (uint64_t i = 0; i < count; i++, p += LAYOUT_FIELD) {
    uint32_t offset = get_u32(p);
    uint16_t width = get_u16(p + 4);
    uint16_t kind = get_u16(p + 6);
    if (offset != at || width == 0 ||
        (kind == GRHEAP_FIELD_UINT && width != 1 && width != 2 && width != 4 &&
            width != 8) ||
        (kind != GRHEAP_FIELD_UINT && kind != GRHEAP_FIELD_BYTES &&
            kind != GRHEAP_FIELD_PAD)) {
      return false;
    }
    at += width;
    if (at > size) {
      return false;
    }
  }
  return at == size;
}

static bool recorded_layout_ok(const unsigned char * p, uint64_t len) {
  if (len < LAYOUT_FIXED) {
    return false;
  }
  uint64_t head_size = get_u64(p), element_size = get_u64(p + 8);
  uint64_t head_count = get_u32(p + 16), element_count = get_u32(p + 20);
  if (len != LAYOUT_FIXED + (head_count + element_count) * LAYOUT_FIELD ||
      head_size > UINT32_MAX || element_size > UINT32_MAX ||
      (element_size == 0 && element_count != 0)) {
    return false;
  }
  return recorded_run_ok(p + LAYOUT_FIXED, head_count, head_size) &&
      recorded_run_ok(p + LAYOUT_FIXED + head_count * LAYOUT_FIELD,
          element_count, element_size);
}

/* Whether a recorded layout (already found well formed) is the type's. */
static bool recorded_layout_is(const unsigned char * p, uint64_t len,
    const GRHEAP_Layout * l) {
  if (l == NULL || len != layout_bytes(l) || get_u64(p) != l->head_size ||
      get_u64(p + 8) != l->element_size || get_u32(p + 16) != l->head_count ||
      get_u32(p + 20) != l->element_count) {
    return false;
  }
  p += LAYOUT_FIXED;
  for (size_t i = 0; i < l->head_count + l->element_count; i++, p += LAYOUT_FIELD) {
    const GRHEAP_LayoutField * f =
        i < l->head_count ? &l->head[i] : &l->element[i - l->head_count];
    if (get_u32(p) != f->offset || get_u16(p + 4) != f->width ||
        get_u16(p + 6) != f->kind) {
      return false;
    }
  }
  return true;
}

/* ---- the codec, both ways ---------------------------------------------- */

static ImgCodec img_codec(const GRHEAP_ValueCodec * c) {
  ImgCodec r = {c->tag_mask, c->tag_value, c->mask, c->shift, c->base};
  return r;
}

static bool img_codec_equal(const ImgCodec * a, const GRHEAP_ValueCodec * c) {
  return a->tag_mask == c->tag_mask && a->tag_value == c->tag_value &&
      a->mask == c->mask && a->shift == c->shift && a->base == c->base;
}

static uint64_t encode_word(
    const GRHEAP_ValueCodec * c, uint64_t template_word, uint64_t address) {
  return template_word | (((address - c->base) << c->shift) & c->mask);
}

/* ---- the image object --------------------------------------------------- */

GRHEAP_Image * grheap_image_retain(GRHEAP_Image * image) {
  if (image != NULL) {
    __atomic_add_fetch(&image->refs, 1, __ATOMIC_RELAXED);
  }
  return image;
}

void grheap_image_release(GRHEAP_Image * image) {
  if (image == NULL) {
    return;
  }
  if (__atomic_sub_fetch(&image->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    GRHEAP_Allocator a = image->allocator;
    a.free_fn(a.ctx, image);
  }
}

size_t grheap_image_refcount(const GRHEAP_Image * image) {
  return image == NULL ? 0 : __atomic_load_n(&image->refs, __ATOMIC_ACQUIRE);
}

size_t grheap_image_size(const GRHEAP_Image * image) {
  return image == NULL ? 0 : image->size;
}

const void * grheap_image_bytes(const GRHEAP_Image * image, size_t * out_size) {
  if (out_size != NULL) {
    *out_size = image == NULL ? 0 : image->size;
  }
  return image == NULL ? NULL : image->bytes;
}

static GRHEAP_Result read_header(
    const unsigned char * bytes, size_t size, ImgHeader * h, const char ** reason);

size_t grheap_image_object_count(const GRHEAP_Image * image) {
  ImgHeader h;
  return image != NULL && read_header(image->bytes, image->size, &h, NULL) == GRHEAP_OK
      ? (size_t)h.nobjects
      : 0;
}

size_t grheap_image_root_count(const GRHEAP_Image * image) {
  ImgHeader h;
  return image != NULL && read_header(image->bytes, image->size, &h, NULL) == GRHEAP_OK
      ? (size_t)h.nroots
      : 0;
}

/* ---- the writer and the reader a type's hooks are given ------------------ */

typedef struct Buffer {
  unsigned char * p;
  size_t len;
  size_t cap;
} Buffer;

/* Room for `more` bytes at the end, through `a`; false leaves it as it was.
 * The buffer has storage once this has returned true, even for `more` of zero:
 * the caller hands `p + len` to `memcpy` and to a type's hooks, and an object
 * of no size is still an object with a payload address. */
static bool buffer_reserve(const GRHEAP_Allocator * a, Buffer * b, size_t more) {
  if (more > SIZE_MAX - b->len) {
    return false;
  }
  size_t need = b->len + more;
  if (need <= b->cap && b->p != NULL) {
    return true;
  }
  size_t cap = b->cap == 0 ? 256u : b->cap;
  while (cap < need) {
    if (cap > SIZE_MAX / 2u) {
      return false;
    }
    cap *= 2u;
  }
  unsigned char * grown = a->realloc_fn(a->ctx, b->p, cap);
  if (grown == NULL) {
    return false;
  }
  b->p = grown;
  b->cap = cap;
  return true;
}

/* A growing array of `element` bytes each: room for one more after `count`.
 * Returns the array (moved if it grew), or NULL with the array as it was. An
 * array with room is never NULL, so NULL always means failure. */
static void * array_reserve(const GRHEAP_Allocator * a, void * array,
    size_t * cap, size_t count, size_t element) {
  if (count < *cap) {
    return array;
  }
  size_t grown_cap = *cap == 0 ? 16u : *cap * 2u;
  if (grown_cap > SIZE_MAX / element) {
    return NULL;
  }
  void * grown = a->realloc_fn(a->ctx, array, grown_cap * element);
  if (grown == NULL) {
    return NULL;
  }
  *cap = grown_cap;
  return grown;
}

typedef struct TakeWeakSlot {
  uint32_t object; /* whose slot */
  ImgSlot slot;
} TakeWeakSlot;

typedef struct GRHEAP_Take {
  GRHEAP_Heap * heap;
  const GRHEAP_Allocator * a;
  GRHEAP_Result failure; /* the first, sticky */
  const GRHEAP_Type * fail_type; /* the type the first failure is about, if one */
  const char * fail_reason;      /* static, or NULL */
  bool range_seen;

  /* The object whose copy `trace` is walking, for the layout check. */
  const GRHEAP_Type * cur_type;
  const GRHEAP_Layout * cur_layout;
  uint64_t cur_size;

  ImgObject * objs;
  void ** payloads;
  size_t nobjs, objs_cap, payloads_cap;
  uint32_t * table; /* object index + 1, open addressing by address */
  size_t table_cap;

  const GRHEAP_Type ** types;
  size_t ntypes, types_cap;

  ImgSlot * slots;
  size_t nslots, slots_cap;

  ImgCodec * codecs; /* the explicit-codec slots' codecs, without repeats */
  size_t ncodecs, codecs_cap;

  /* Weak slots, resolved after the strong closure is known (RH-7). */
  struct TakeWeakSlot * wslots;
  size_t nwslots, wslots_cap;
  unsigned char * wdone; /* per object: its weak slots are resolved */
  size_t wdone_cap;

  ImgRoot * roots;
  size_t nroots, roots_cap;

  /* A subgraph take (RH-16): the external test, and the externals found,
   * numbered in the order they were met, with their own address table. */
  bool subgraph;
  const GRHEAP_SubgraphEnv * env;
  void ** ext;
  size_t n_ext, ext_cap;
  uint32_t * ext_table;
  size_t ext_table_cap;
  uint64_t * ext_name_off; /* into `names` */
  uint64_t * ext_name_len;
  size_t ext_name_off_cap, ext_name_len_cap;

  Buffer data;
  Buffer extra;
  Buffer names; /* NUL-terminated type names, in type order */
  uint64_t * name_offsets;
  size_t name_offsets_cap;
} GRHEAP_Take;

struct GRHEAP_ImageWriter {
  GRHEAP_Take * take;
};

GRHEAP_Result grheap_image_writer_write(
    GRHEAP_ImageWriter * writer, const void * data, size_t size) {
  if (writer == NULL || (data == NULL && size != 0)) {
    return GRHEAP_ERR_INVALID;
  }
  if (size == 0) {
    return GRHEAP_OK;
  }
  GRHEAP_Take * t = writer->take;
  if (!buffer_reserve(t->a, &t->extra, size)) {
    return GRHEAP_ERR_OOM;
  }
  memcpy(t->extra.p + t->extra.len, data, size);
  t->extra.len += size;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_image_writer_string(
    GRHEAP_ImageWriter * writer, const char * text) {
  size_t length = text == NULL ? 0 : strlen(text);
  GRHEAP_Result r = grheap_image_writer_u64(writer, length);
  if (r != GRHEAP_OK) {
    return r;
  }
  return grheap_image_writer_write(writer, text == NULL ? "" : text, length + 1);
}

GRHEAP_Result grheap_image_writer_u64(GRHEAP_ImageWriter * writer, uint64_t value) {
  unsigned char b[8];
  put_u64(b, value);
  return grheap_image_writer_write(writer, b, sizeof b);
}

GRHEAP_Result grheap_image_writer_u32(GRHEAP_ImageWriter * writer, uint32_t value) {
  unsigned char b[4];
  put_u32(b, value);
  return grheap_image_writer_write(writer, b, sizeof b);
}

struct GRHEAP_ImageReader {
  const unsigned char * data;
  size_t size;
  size_t at;
  bool failed;
};

GRHEAP_Result grheap_image_reader_read(
    GRHEAP_ImageReader * reader, void * out, size_t size) {
  if (reader == NULL || (out == NULL && size != 0)) {
    return GRHEAP_ERR_INVALID;
  }
  if (reader->failed || size > reader->size - reader->at) {
    reader->failed = true;
    return GRHEAP_ERR_CORRUPT;
  }
  if (size != 0) {
    memcpy(out, reader->data + reader->at, size);
  }
  reader->at += size;
  return GRHEAP_OK;
}

GRHEAP_Result grheap_image_reader_u64(GRHEAP_ImageReader * reader, uint64_t * out_value) {
  unsigned char b[8];
  if (out_value == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_Result r = grheap_image_reader_read(reader, b, sizeof b);
  if (r == GRHEAP_OK) {
    *out_value = get_u64(b);
  }
  return r;
}

GRHEAP_Result grheap_image_reader_u32(GRHEAP_ImageReader * reader, uint32_t * out_value) {
  unsigned char b[4];
  if (out_value == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_Result r = grheap_image_reader_read(reader, b, sizeof b);
  if (r == GRHEAP_OK) {
    *out_value = get_u32(b);
  }
  return r;
}

GRHEAP_Result grheap_image_reader_string(
    GRHEAP_ImageReader * reader, const char ** out_text, size_t * out_length) {
  uint64_t n;
  if (out_text == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_Result r = grheap_image_reader_u64(reader, &n);
  if (r != GRHEAP_OK) {
    return r;
  }
  if (n >= reader->size - reader->at ||
      reader->data[reader->at + (size_t)n] != '\0') {
    reader->failed = true;
    return GRHEAP_ERR_CORRUPT;
  }
  *out_text = (const char *)reader->data + reader->at;
  reader->at += (size_t)n + 1;
  if (out_length != NULL) {
    *out_length = (size_t)n;
  }
  return GRHEAP_OK;
}

/* ---- take: the table of objects by address -------------------------------- */

static size_t address_hash(uintptr_t address) {
  uint64_t x = (uint64_t)(address >> 4);
  x ^= x >> 30;
  x *= UINT64_C(0xbf58476d1ce4e5b9);
  x ^= x >> 27;
  x *= UINT64_C(0x94d049bb133111eb);
  x ^= x >> 31;
  return (size_t)x;
}

static void take_fail_type(GRHEAP_Take * t, GRHEAP_Result why,
    const GRHEAP_Type * type, const char * reason) {
  if (t->failure == GRHEAP_OK) {
    t->failure = why;
    t->fail_type = type;
    t->fail_reason = reason;
  }
}

static void take_fail(GRHEAP_Take * t, GRHEAP_Result why) {
  if (t->failure == GRHEAP_OK) {
    t->failure = why;
  }
}

static bool table_rebuild(GRHEAP_Take * t, size_t cap) {
  uint32_t * fresh = t->a->calloc_fn(t->a->ctx, cap, sizeof *fresh);
  if (fresh == NULL) {
    return false;
  }
  for (size_t i = 0; i < t->nobjs; i++) {
    size_t at = address_hash((uintptr_t)t->payloads[i]) & (cap - 1u);
    while (fresh[at] != 0) {
      at = (at + 1u) & (cap - 1u);
    }
    fresh[at] = (uint32_t)(i + 1u);
  }
  t->a->free_fn(t->a->ctx, t->table);
  t->table = fresh;
  t->table_cap = cap;
  return true;
}

/* The index of `payload` in the image, numbering it if it is new. Returns
 * UINT32_MAX after recording a failure. */
static uint32_t take_intern(GRHEAP_Take * t, void * payload) {
  if (t->table_cap != 0) {
    size_t at = address_hash((uintptr_t)payload) & (t->table_cap - 1u);
    while (t->table[at] != 0) {
      if (t->payloads[t->table[at] - 1u] == payload) {
        return t->table[at] - 1u;
      }
      at = (at + 1u) & (t->table_cap - 1u);
    }
  }
  if (t->nobjs >= UINT32_MAX - 1u) {
    take_fail(t, GRHEAP_ERR_LIMIT);
    return UINT32_MAX;
  }
  if (t->table_cap == 0 || (t->nobjs + 1u) * 2u > t->table_cap) {
    size_t cap = t->table_cap == 0 ? 64u : t->table_cap * 2u;
    if (!table_rebuild(t, cap)) {
      take_fail(t, GRHEAP_ERR_OOM);
      return UINT32_MAX;
    }
  }
  void * objs = array_reserve(
      t->a, t->objs, &t->objs_cap, t->nobjs, sizeof *t->objs);
  if (objs == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->objs = objs;
  void * payloads = array_reserve(
      t->a, t->payloads, &t->payloads_cap, t->nobjs, sizeof *t->payloads);
  if (payloads == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->payloads = payloads;
  uint32_t index = (uint32_t)t->nobjs++;
  memset(&t->objs[index], 0, sizeof t->objs[index]);
  t->payloads[index] = payload;
  size_t at = address_hash((uintptr_t)payload) & (t->table_cap - 1u);
  while (t->table[at] != 0) {
    at = (at + 1u) & (t->table_cap - 1u);
  }
  t->table[at] = index + 1u;
  return index;
}

/* ---- externals (RH-16) ---------------------------------------------------- */

/* The index of `payload` among the externals found, or UINT32_MAX. */
static uint32_t ext_find(const GRHEAP_Take * t, const void * payload) {
  if (t->ext_table_cap == 0) {
    return UINT32_MAX;
  }
  size_t at = address_hash((uintptr_t)payload) & (t->ext_table_cap - 1u);
  while (t->ext_table[at] != 0) {
    if (t->ext[t->ext_table[at] - 1u] == payload) {
      return t->ext_table[at] - 1u;
    }
    at = (at + 1u) & (t->ext_table_cap - 1u);
  }
  return UINT32_MAX;
}

static bool ext_table_rebuild(GRHEAP_Take * t, size_t cap) {
  uint32_t * fresh = t->a->calloc_fn(t->a->ctx, cap, sizeof *fresh);
  if (fresh == NULL) {
    return false;
  }
  for (size_t i = 0; i < t->n_ext; i++) {
    size_t at = address_hash((uintptr_t)t->ext[i]) & (cap - 1u);
    while (fresh[at] != 0) {
      at = (at + 1u) & (cap - 1u);
    }
    fresh[at] = (uint32_t)(i + 1u);
  }
  t->a->free_fn(t->a->ctx, t->ext_table);
  t->ext_table = fresh;
  t->ext_table_cap = cap;
  return true;
}

/* Records `payload` as external under the name the host gave. UINT32_MAX
 * after recording a failure. */
static uint32_t ext_add(GRHEAP_Take * t, void * payload, const void * name, size_t length) {
  if (name == NULL || length == 0 || length > GRHEAP_IMAGE_MAX_EXTERNAL_NAME) {
    take_fail_type(t, GRHEAP_ERR_INVALID, NULL,
        "an external reference whose name is empty or too long");
    return UINT32_MAX;
  }
  if (t->n_ext >= UINT32_MAX - 1u) {
    take_fail(t, GRHEAP_ERR_LIMIT);
    return UINT32_MAX;
  }
  if ((t->n_ext + 1u) * 2u > t->ext_table_cap &&
      !ext_table_rebuild(t, t->ext_table_cap == 0 ? 64u : t->ext_table_cap * 2u)) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  void * ext = array_reserve(t->a, t->ext, &t->ext_cap, t->n_ext, sizeof *t->ext);
  if (ext == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->ext = ext;
  void * offs = array_reserve(
      t->a, t->ext_name_off, &t->ext_name_off_cap, t->n_ext, sizeof *t->ext_name_off);
  if (offs == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->ext_name_off = offs;
  void * lens = array_reserve(
      t->a, t->ext_name_len, &t->ext_name_len_cap, t->n_ext, sizeof *t->ext_name_len);
  if (lens == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->ext_name_len = lens;
  if (!buffer_reserve(t->a, &t->names, length)) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  uint32_t index = (uint32_t)t->n_ext++;
  t->ext[index] = payload;
  t->ext_name_off[index] = t->names.len;
  t->ext_name_len[index] = length;
  memcpy(t->names.p + t->names.len, name, length);
  t->names.len += length;
  size_t at = address_hash((uintptr_t)payload) & (t->ext_table_cap - 1u);
  while (t->ext_table[at] != 0) {
    at = (at + 1u) & (t->ext_table_cap - 1u);
  }
  t->ext_table[at] = index + 1u;
  return index;
}

/* Whether `payload`, which is not in the image, is external: the externals
 * found so far, then the host. `*out_index` is its external index. */
static bool take_external(GRHEAP_Take * t, void * payload, uint32_t * out_index) {
  if (!t->subgraph) {
    return false;
  }
  uint32_t found = ext_find(t, payload);
  if (found != UINT32_MAX) {
    *out_index = found;
    return true;
  }
  const void * name = NULL;
  size_t length = 0;
  if (t->env == NULL || t->env->external == NULL ||
      !t->env->external(t->env->user, payload, &name, &length)) {
    return false;
  }
  *out_index = ext_add(t, payload, name, length);
  return *out_index != UINT32_MAX;
}

/* What a reference to a live object becomes: an image object, numbered if it
 * is new, or an external. UINT32_MAX after recording a failure. */
static uint32_t take_ref(GRHEAP_Take * t, void * payload, bool * out_external) {
  *out_external = false;
  if (t->subgraph) {
    uint32_t index = UINT32_MAX;
    if (t->table_cap != 0) {
      size_t at = address_hash((uintptr_t)payload) & (t->table_cap - 1u);
      while (t->table[at] != 0) {
        if (t->payloads[t->table[at] - 1u] == payload) {
          return t->table[at] - 1u;
        }
        at = (at + 1u) & (t->table_cap - 1u);
      }
    }
    if (take_external(t, payload, &index)) {
      *out_external = true;
      return index;
    }
    if (t->failure != GRHEAP_OK) {
      return UINT32_MAX;
    }
  }
  return take_intern(t, payload);
}

/* What a word names: false if it is not a pointer at all or a null pointer;
 * `*out_payload` is set when it names a live object. */
typedef enum { WORD_PLAIN = 0, WORD_OBJECT, WORD_STALE } WordKind;

static WordKind classify(const GRHEAP_Heap * heap,
    const GRHEAP_ValueCodec * codec, uint64_t word, bool encoded,
    uint64_t * out_address) {
  uint64_t address;
  if (encoded) {
    if (!grheap_decode_with(codec, word, &address)) {
      return WORD_PLAIN;
    }
  } else {
    address = word;
  }
  if (address == 0) {
    return WORD_PLAIN;
  }
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(heap, (uintptr_t)address, true, &span, &index)) {
    return WORD_STALE;
  }
  *out_address = address;
  return WORD_OBJECT;
}

/* The index of `c` in the take's codec table, adding it. UINT32_MAX after a
 * failure. */
static uint32_t take_codec(GRHEAP_Take * t, const GRHEAP_ValueCodec * c) {
  ImgCodec want = img_codec(c);
  for (size_t i = 0; i < t->ncodecs; i++) {
    if (memcmp(&t->codecs[i], &want, sizeof want) == 0) {
      return (uint32_t)i;
    }
  }
  void * grown = array_reserve(
      t->a, t->codecs, &t->codecs_cap, t->ncodecs, sizeof *t->codecs);
  if (grown == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->codecs = grown;
  t->codecs[t->ncodecs] = want;
  return (uint32_t)t->ncodecs++;
}

void grheap_image_trace(GRHEAP_Tracer * tracer, void * slot, bool encoded) {
  GRHEAP_Take * t = tracer->take;
  if (t->failure != GRHEAP_OK) {
    return;
  }
  /* A slot outside the payload cannot be patched at the destination: the
   * type keeps references somewhere the image does not copy. */
  uintptr_t s = (uintptr_t)slot;
  uintptr_t b = (uintptr_t)tracer->base;
  size_t width = grheap_slot_bytes(encoded);
  if (tracer->size < width || s < b || s - b > tracer->size - width ||
      (s - b) > UINT32_MAX) {
    take_fail(t, GRHEAP_ERR_INVALID);
    return;
  }
  if (t->cur_layout != NULL &&
      !layout_slot_ok(t->cur_layout, t->cur_size, s - b, width)) {
    take_fail_type(t, GRHEAP_ERR_INVALID, t->cur_type,
        "a traced slot that is not an integer field of its width in the type's layout");
    return;
  }
  const GRHEAP_ValueCodec * c = tracer->codec;
  uint64_t word = grheap_slot_load(slot, width);
  uint64_t address = 0;
  WordKind kind = classify(t->heap, c, word, encoded, &address);
  if (kind == WORD_PLAIN) {
    return;
  }
  uint64_t template_word = encoded ? (word & ~c->mask) : 0;
  if (kind == WORD_OBJECT) {
    /* The word must be exactly what the destination will rebuild. */
    if (encoded && encode_word(c, template_word, address) != word) {
      take_fail(t, GRHEAP_ERR_INVALID);
      return;
    }
    bool external = false;
    uint32_t target = take_ref(t, (void *)(uintptr_t)address, &external);
    if (target == UINT32_MAX) {
      return;
    }
    void * slots = array_reserve(
        t->a, t->slots, &t->slots_cap, t->nslots, sizeof *t->slots);
    if (slots == NULL) {
      take_fail(t, GRHEAP_ERR_OOM);
      return;
    }
    t->slots = slots;
    uint32_t kind = encoded ? SLOT_WORD : SLOT_RAW;
    uint32_t codec_index = 0;
    if (encoded && tracer->codec_explicit) {
      codec_index = take_codec(t, c);
      if (codec_index == UINT32_MAX) {
        return;
      }
      kind = SLOT_WORD_CODEC;
    }
    if (external) {
      kind |= SLOT_EXTERNAL;
    }
    t->slots[t->nslots++] = (ImgSlot){(uint32_t)(s - b), target, kind, codec_index};
  }
  /* An object slot and a stale one are both cleared in the copy: a stale one
   * names nothing live, and an address must not be in an image. */
  grheap_slot_write(slot, width, template_word);
}

static void take_root_slot(void * user, uint64_t * slot) {
  GRHEAP_Take * t = user;
  if (t->failure != GRHEAP_OK) {
    return;
  }
  const GRHEAP_ValueCodec * c = grheap_root_codec(t->heap);
  uint64_t word = *slot;
  uint64_t address = 0;
  WordKind kind = classify(t->heap, c, word, true, &address);
  void * roots = array_reserve(
      t->a, t->roots, &t->roots_cap, t->nroots, sizeof *t->roots);
  if (roots == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return;
  }
  t->roots = roots;
  ImgRoot root = {word, 0, img_codec(c)};
  if (kind != WORD_PLAIN) {
    root.word = word & ~c->mask;
    if (kind == WORD_OBJECT) {
      if (encode_word(c, root.word, address) != word) {
        take_fail(t, GRHEAP_ERR_INVALID);
        return;
      }
      uint32_t target = take_intern(t, (void *)(uintptr_t)address);
      if (target == UINT32_MAX) {
        return;
      }
      root.target_plus1 = (uint64_t)target + 1u;
    }
  }
  t->roots[t->nroots++] = root;
}

static void take_root_range(void * user, const GRCORE_ConservativeRange * range) {
  GRHEAP_Take * t = user;
  if (range->hi > range->lo) {
    t->range_seen = true;
  }
}

/* The index of `type` in the take's table, adding it. UINT32_MAX after a
 * failure. */
static uint32_t take_type(GRHEAP_Take * t, const GRHEAP_Type * type) {
  for (size_t i = 0; i < t->ntypes; i++) {
    if (t->types[i] == type) {
      return (uint32_t)i;
    }
  }
  if (type->name == NULL) {
    take_fail(t, GRHEAP_ERR_INVALID);
    return UINT32_MAX;
  }
  for (size_t i = 0; i < t->ntypes; i++) {
    if (strcmp(t->types[i]->name, type->name) == 0) {
      take_fail(t, GRHEAP_ERR_INVALID); /* two types, one name */
      return UINT32_MAX;
    }
  }
  size_t length = strlen(type->name) + 1u;
  void * types = array_reserve(
      t->a, (void *)t->types, &t->types_cap, t->ntypes, sizeof *t->types);
  if (types == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->types = types;
  void * offsets = array_reserve(t->a, t->name_offsets, &t->name_offsets_cap,
      t->ntypes, sizeof *t->name_offsets);
  if (offsets == NULL || !buffer_reserve(t->a, &t->names, length)) {
    /* `types` stays grown: the table keeps it for the next type. */
    if (offsets != NULL) {
      t->name_offsets = offsets;
    }
    take_fail(t, GRHEAP_ERR_OOM);
    return UINT32_MAX;
  }
  t->name_offsets = offsets;
  t->name_offsets[t->ntypes] = t->names.len;
  memcpy(t->names.p + t->names.len, type->name, length);
  t->names.len += length;
  t->types[t->ntypes] = type;
  return (uint32_t)t->ntypes++;
}

/* Copies object `i` and walks the copy. */
static void unflip_slot(void * user, const void * slot, size_t slot_bytes) {
  uint64_t word = grheap_weak_flip(user, grheap_slot_load(slot, slot_bytes), slot_bytes);
  grheap_slot_write((void *)(uintptr_t)slot, slot_bytes, word);
}

static void take_object(GRHEAP_Take * t, size_t i) {
  GRHEAP_Heap * heap = t->heap;
  void * payload = t->payloads[i];
  const GRHEAP_Header * header = grheap_header(payload);
  const GRHEAP_Type * type = header->type;
  uint64_t size = header->size;
  uint32_t type_index = take_type(t, type);
  if (type_index == UINT32_MAX) {
    return;
  }
  /* 16-aligned, as a payload in the heap is: `trace` runs on this copy, and a
   * payload with a 16-aligned member would be read misaligned at an 8 offset. */
  size_t off = (t->data.len + 15u) & ~(size_t)15u;
  if (size > SIZE_MAX / 2u || !buffer_reserve(t->a, &t->data,
          off - t->data.len + align8((size_t)size))) {
    take_fail(t, GRHEAP_ERR_OOM);
    return;
  }
  memset(t->data.p + t->data.len, 0, off - t->data.len);
  memcpy(t->data.p + off, payload, (size_t)size);
  memset(t->data.p + off + size, 0, align8((size_t)size) - (size_t)size);
  t->data.len = off + align8((size_t)size);

  ImgObject * obj = &t->objs[i];
  obj->type = type_index;
  obj->size = size;
  obj->payload_off = off;
  obj->slots_first = t->nslots;
  obj->id = grheap_id_lookup(heap, payload);
  obj->hash_id = grheap_id_hash_lookup(heap, payload);

  unsigned char * copy = t->data.p + off;
  if (heap->state.weak_mask != 0 && grheap_type_weak(type) != NULL) {
    /* The image holds real words, never the poison arm's. */
    grheap_weak_each_slot(type, copy, (size_t)size, unflip_slot, heap);
  }
  const GRHEAP_Layout * layout = grheap_type_layout(type);
  if (layout != NULL && !layout_fits(layout, size)) {
    take_fail_type(t, GRHEAP_ERR_INVALID, type,
        "an object whose size the type's layout cannot describe");
    return;
  }
  if (type->trace != NULL) {
    GRHEAP_Tracer tracer = {.heap = heap, .mode = GRHEAP_TRACE_IMAGE,
        .codec = grheap_type_codec(heap, type)};
    tracer.take = t;
    tracer.base = copy;
    tracer.size = (size_t)size;
    tracer.payload = copy;
    t->cur_type = type;
    t->cur_layout = layout;
    t->cur_size = size;
    type->trace(&tracer, copy);
    t->cur_layout = NULL;
  }
  /* `objs` may have moved while the walk numbered new objects. */
  obj = &t->objs[i];
  obj->nslots = (uint32_t)(t->nslots - obj->slots_first);
  if (t->failure != GRHEAP_OK) {
    return;
  }
  obj->extra_off = t->extra.len;
  if (grheap_type_snapshot(type) != NULL) {
    GRHEAP_ImageWriter writer = {t};
    GRHEAP_Result r = grheap_type_snapshot(type)(heap->context, copy, &writer);
    if (r != GRHEAP_OK) {
      take_fail_type(t, r, type, "a type's snapshot hook refused its object");
      return;
    }
  }
  t->objs[i].extra_len = t->extra.len - t->objs[i].extra_off;
}

/* ---- weak slots (RH-7) -------------------------------------------------- */

/* A weak slot is not traced, so what it names is in the image only if some
 * strong path reaches it. After the strong closure, a weak cell whose target is
 * in the image keeps its slot as a record; one whose target is not is written
 * cleared (word zero), as a collection would have cleared it. An ephemeron's
 * value is in the image only while its key is (or is an immediate), which can
 * add objects whose own references reach more keys, so the resolution runs to
 * a fixpoint. */

static uint32_t take_find(const GRHEAP_Take * t, const void * payload) {
  if (t->table_cap == 0) {
    return UINT32_MAX;
  }
  size_t at = address_hash((uintptr_t)payload) & (t->table_cap - 1u);
  while (t->table[at] != 0) {
    if (t->payloads[t->table[at] - 1u] == payload) {
      return t->table[at] - 1u;
    }
    at = (at + 1u) & (t->table_cap - 1u);
  }
  return UINT32_MAX;
}

static bool take_wdone_fit(GRHEAP_Take * t) {
  if (t->wdone_cap >= t->nobjs) {
    return true;
  }
  size_t cap = t->wdone_cap == 0 ? 64u : t->wdone_cap;
  while (cap < t->nobjs) {
    cap *= 2u;
  }
  unsigned char * grown = t->a->calloc_fn(t->a->ctx, cap, 1);
  if (grown == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return false;
  }
  if (t->wdone != NULL) {
    memcpy(grown, t->wdone, t->wdone_cap);
    t->a->free_fn(t->a->ctx, t->wdone);
  }
  t->wdone = grown;
  t->wdone_cap = cap;
  return true;
}

static void * take_copy_slot(GRHEAP_Take * t, size_t i, size_t offset) {
  return t->data.p + t->objs[i].payload_off + offset;
}

/* What a weak slot of object `i` holds. */
typedef enum { WS_NULL, WS_IMMEDIATE, WS_STALE, WS_OBJECT } WeakSlotKind;

static WeakSlotKind take_weak_slot(const GRHEAP_Take * t, size_t i, size_t offset,
    bool encoded, void ** out_payload) {
  const GRHEAP_Type * type = t->types[t->objs[i].type];
  uint64_t word = grheap_slot_load(
      t->data.p + t->objs[i].payload_off + offset, grheap_slot_bytes(encoded));
  uint64_t address;
  if (encoded &&
      !grheap_decode_with(grheap_type_codec(t->heap, type), word, &address)) {
    return WS_IMMEDIATE;
  }
  if (!encoded) {
    address = word;
  }
  if (address == 0) {
    return WS_NULL;
  }
  GRHEAP_Span * span;
  size_t index;
  if ((uint64_t)(uintptr_t)address != address ||
      !grheap_locate(t->heap, (uintptr_t)address, true, &span, &index)) {
    return WS_STALE;
  }
  *out_payload = grheap_payload(span, index);
  return WS_OBJECT;
}

/* Where a weak slot's live target is in the image: an object (false in
 * `*out_external`), an external, or nowhere (UINT32_MAX). Never numbers an
 * object: a weak slot does not bring its target in. */
static uint32_t take_weak_target(GRHEAP_Take * t, void * payload, bool * out_external) {
  *out_external = false;
  uint32_t index = take_find(t, payload);
  if (index != UINT32_MAX) {
    return index;
  }
  if (take_external(t, payload, &index)) {
    *out_external = true;
    return index;
  }
  return UINT32_MAX;
}

/* Records that object `i`'s weak slot at `offset` names image object `target`,
 * and leaves the copy holding what the restore will rebuild it from. */
static void take_weak_record(GRHEAP_Take * t, size_t i, size_t offset,
    bool encoded, uint32_t target, bool external) {
  void * grown = array_reserve(
      t->a, t->wslots, &t->wslots_cap, t->nwslots, sizeof *t->wslots);
  if (grown == NULL) {
    take_fail(t, GRHEAP_ERR_OOM);
    return;
  }
  t->wslots = grown;
  const GRHEAP_Type * type = t->types[t->objs[i].type];
  void * slot = take_copy_slot(t, i, offset);
  size_t width = grheap_slot_bytes(encoded);
  uint64_t template_word = 0;
  if (encoded) {
    template_word =
        grheap_slot_load(slot, width) & ~grheap_type_codec(t->heap, type)->mask;
  }
  uint32_t kind = (encoded ? SLOT_WORD : SLOT_RAW) | (external ? SLOT_EXTERNAL : 0u);
  t->wslots[t->nwslots++] = (TakeWeakSlot){(uint32_t)i,
      (ImgSlot){(uint32_t)offset, target, kind, 0}};
  grheap_slot_write(slot, width, template_word);
}

/* Object `i`'s weak slots are all of its spec's width. */
static void take_weak_clear(GRHEAP_Take * t, size_t i, size_t offset) {
  const GRHEAP_WeakSpec * spec = grheap_type_weak(t->types[t->objs[i].type]);
  memset(take_copy_slot(t, i, offset), 0, grheap_weak_slot_bytes(spec));
}

/* Resolves object `i`'s weak slots if it can be done now. */
static bool take_weak_resolve(GRHEAP_Take * t, size_t i) {
  const GRHEAP_WeakSpec * spec = grheap_type_weak(t->types[t->objs[i].type]);
  void * target = NULL;
  if (spec->kind == GRHEAP_WEAK_CELL) {
    switch (take_weak_slot(t, i, spec->target_offset, spec->encoded, &target)) {
      case WS_OBJECT: {
        bool external = false;
        uint32_t index = take_weak_target(t, target, &external);
        if (index == UINT32_MAX) {
          return t->failure != GRHEAP_OK;
        }
        take_weak_record(t, i, spec->target_offset, spec->encoded, index, external);
        return true;
      }
      case WS_STALE:
        take_weak_clear(t, i, spec->target_offset);
        return true;
      default:
        return true; /* empty, or an immediate the image keeps as it is */
    }
  }
  /* An ephemeron: the value is kept while the key is, or when the key is an
   * immediate. A null or stale key clears both, as a collection does. */
  bool holds = false;
  switch (take_weak_slot(t, i, spec->key_offset, spec->encoded, &target)) {
    case WS_IMMEDIATE:
      holds = true;
      break;
    case WS_OBJECT: {
      bool external = false;
      uint32_t index = take_weak_target(t, target, &external);
      if (index == UINT32_MAX) {
        return t->failure != GRHEAP_OK;
      }
      take_weak_record(t, i, spec->key_offset, spec->encoded, index, external);
      holds = true;
      break;
    }
    case WS_STALE:
      take_weak_clear(t, i, spec->key_offset);
      take_weak_clear(t, i, spec->value_offset);
      return true;
    case WS_NULL:
      take_weak_clear(t, i, spec->value_offset);
      return true;
  }
  if (holds) {
    void * value = NULL;
    switch (take_weak_slot(t, i, spec->value_offset, spec->encoded, &value)) {
      case WS_OBJECT: {
        bool external = false;
        uint32_t index = take_ref(t, value, &external);
        if (index == UINT32_MAX) {
          return true;
        }
        take_weak_record(t, i, spec->value_offset, spec->encoded, index, external);
        break;
      }
      case WS_STALE:
        take_weak_clear(t, i, spec->value_offset);
        break;
      default:
        break;
    }
  }
  return true;
}

/* A weak array's or range's slots, once the closure is final: each slot whose
 * target is in the image is kept as a record, and any other is written
 * cleared, as a collection would have cleared it. A run adds nothing to the
 * closure, so there is nothing to wait for. A range is read from the live
 * object, whose bytes the copy has too. */
static void take_weak_run(
    GRHEAP_Take * t, size_t i, const GRHEAP_WeakSpec * spec) {
  size_t first;
  size_t n;
  (void)grheap_weak_run(t->types[t->objs[i].type], t->payloads[i],
      (size_t)t->objs[i].size, &first, &n);
  for (size_t k = 0; k < n && t->failure == GRHEAP_OK; k++) {
    size_t offset = first + k * grheap_weak_slot_bytes(spec);
    void * target = NULL;
    switch (take_weak_slot(t, i, offset, spec->encoded, &target)) {
      case WS_OBJECT: {
        bool external = false;
        uint32_t index = take_weak_target(t, target, &external);
        if (index == UINT32_MAX) {
          take_weak_clear(t, i, offset);
        } else {
          take_weak_record(t, i, offset, spec->encoded, index, external);
        }
        break;
      }
      case WS_STALE:
        take_weak_clear(t, i, offset);
        break;
      default:
        break; /* empty, or an immediate the image keeps as it is */
    }
  }
  t->wdone[i] = 1;
}

/* One round for an ephemeron table: each pair whose key is in the image (or is
 * an immediate) brings its value into the closure, as a single ephemeron's
 * does. Interning is idempotent, so a later round repeats it harmlessly; a
 * round that interns anything new grows the closure, which is the walk's
 * progress. */
static void take_table_round(
    GRHEAP_Take * t, size_t i, const GRHEAP_WeakSpec * spec) {
  size_t pairs = grheap_weak_pairs(spec, (size_t)t->objs[i].size);
  for (size_t k = 0; k < pairs && t->failure == GRHEAP_OK; k++) {
    void * key = NULL;
    switch (take_weak_slot(t, i, grheap_weak_pair_key(spec, k), spec->encoded, &key)) {
      case WS_IMMEDIATE:
        break;
      case WS_OBJECT: {
        bool external = false;
        if (take_weak_target(t, key, &external) == UINT32_MAX) {
          continue;
        }
        break;
      }
      default:
        continue;
    }
    void * value = NULL;
    if (take_weak_slot(t, i, grheap_weak_pair_value(spec, k), spec->encoded,
            &value) == WS_OBJECT) {
      bool external = false;
      (void)take_ref(t, value, &external);
    }
  }
}

/* An ephemeron table's slots, once the closure is final: a pair whose key is
 * in the image (or is an immediate) keeps its key and value as records, and
 * any other pair is written cleared, as a collection would have cleared it. */
static void take_table_final(
    GRHEAP_Take * t, size_t i, const GRHEAP_WeakSpec * spec) {
  size_t pairs = grheap_weak_pairs(spec, (size_t)t->objs[i].size);
  for (size_t k = 0; k < pairs && t->failure == GRHEAP_OK; k++) {
    size_t key_offset = grheap_weak_pair_key(spec, k);
    size_t value_offset = grheap_weak_pair_value(spec, k);
    void * key = NULL;
    switch (take_weak_slot(t, i, key_offset, spec->encoded, &key)) {
      case WS_IMMEDIATE:
        break;
      case WS_OBJECT: {
        bool external = false;
        uint32_t index = take_weak_target(t, key, &external);
        if (index == UINT32_MAX) {
          take_weak_clear(t, i, key_offset);
          take_weak_clear(t, i, value_offset);
          continue;
        }
        take_weak_record(t, i, key_offset, spec->encoded, index, external);
        break;
      }
      case WS_STALE:
        take_weak_clear(t, i, key_offset);
        take_weak_clear(t, i, value_offset);
        continue;
      case WS_NULL:
        take_weak_clear(t, i, value_offset);
        continue;
    }
    void * value = NULL;
    switch (take_weak_slot(t, i, value_offset, spec->encoded, &value)) {
      case WS_OBJECT: {
        bool external = false;
        uint32_t index = take_weak_target(t, value, &external);
        if (index == UINT32_MAX) {
          take_weak_clear(t, i, value_offset);
        } else {
          take_weak_record(t, i, value_offset, spec->encoded, index, external);
        }
        break;
      }
      case WS_STALE:
        take_weak_clear(t, i, value_offset);
        break;
      default:
        break;
    }
  }
  t->wdone[i] = 1;
}

/* Walks every object the strong closure and the weak rounds discover, then
 * clears the weak slots whose targets never joined the image. */
static void take_walk_all(GRHEAP_Take * t) {
  size_t next = 0;
  for (;;) {
    while (next < t->nobjs && t->failure == GRHEAP_OK) {
      take_object(t, next++);
    }
    if (t->failure != GRHEAP_OK || !take_wdone_fit(t)) {
      return;
    }
    bool progress = false;
    size_t before = t->nobjs;
    for (size_t i = 0; i < t->nobjs && t->failure == GRHEAP_OK; i++) {
      if (i >= t->wdone_cap && !take_wdone_fit(t)) {
        return;
      }
      const GRHEAP_WeakSpec * ws = grheap_type_weak(t->types[t->objs[i].type]);
      if (t->wdone[i] || ws == NULL || grheap_weak_is_run(ws)) {
        continue; /* a run is resolved once the closure is final, below */
      }
      if (ws->kind == GRHEAP_EPHEMERON_TABLE) {
        /* Its pairs' values join the closure now; its slots are written
         * once the closure is final, below. */
        take_table_round(t, i, ws);
        continue;
      }
      if (take_weak_resolve(t, i)) {
        if (!take_wdone_fit(t)) {
          return;
        }
        t->wdone[i] = 1;
        progress = true;
      }
    }
    if (t->nobjs != before) {
      progress = true;
    }
    if (!progress) {
      break;
    }
  }
  for (size_t i = 0; i < t->nobjs; i++) {
    if (t->wdone[i] || grheap_type_weak(t->types[t->objs[i].type]) == NULL) {
      continue;
    }
    const GRHEAP_WeakSpec * spec = grheap_type_weak(t->types[t->objs[i].type]);
    if (grheap_weak_is_run(spec)) {
      take_weak_run(t, i, spec);
    } else if (spec->kind == GRHEAP_EPHEMERON_TABLE) {
      take_table_final(t, i, spec);
    } else if (spec->kind == GRHEAP_WEAK_CELL) {
      take_weak_clear(t, i, spec->target_offset);
    } else {
      take_weak_clear(t, i, spec->key_offset);
      take_weak_clear(t, i, spec->value_offset);
    }
  }
}

/* Puts each object's weak slot records after its strong ones, so that an
 * object's slots stay one contiguous range of the table. */
static void take_merge_weak(GRHEAP_Take * t) {
  if (t->nwslots == 0) {
    return;
  }
  size_t total = t->nslots + t->nwslots;
  ImgSlot * merged = t->a->malloc_fn(t->a->ctx, total * sizeof *merged);
  /* Counting sort of the weak records by object: `start[i]` is where object
   * i's first weak record goes in `sorted`. */
  size_t * start = t->a->calloc_fn(t->a->ctx, t->nobjs + 1u, sizeof *start);
  ImgSlot * sorted = t->a->malloc_fn(t->a->ctx, t->nwslots * sizeof *sorted);
  if (merged == NULL || start == NULL || sorted == NULL) {
    t->a->free_fn(t->a->ctx, merged);
    t->a->free_fn(t->a->ctx, start);
    t->a->free_fn(t->a->ctx, sorted);
    take_fail(t, GRHEAP_ERR_OOM);
    return;
  }
  for (size_t k = 0; k < t->nwslots; k++) {
    start[t->wslots[k].object + 1u]++;
  }
  for (size_t i = 0; i < t->nobjs; i++) {
    start[i + 1u] += start[i];
  }
  for (size_t k = 0; k < t->nwslots; k++) {
    sorted[start[t->wslots[k].object]++] = t->wslots[k].slot;
  }
  /* `start[i]` is now the end of object i's weak records. */
  size_t at = 0;
  for (size_t i = 0; i < t->nobjs; i++) {
    size_t first = (size_t)t->objs[i].slots_first;
    size_t n = t->objs[i].nslots;
    size_t weak_end = start[i];
    size_t weak_begin = i == 0 ? 0 : start[i - 1u];
    if (n != 0) {
      memcpy(merged + at, t->slots + first, n * sizeof *merged);
    }
    t->objs[i].slots_first = at;
    at += n;
    size_t w = weak_end - weak_begin;
    if (w != 0) {
      memcpy(merged + at, sorted + weak_begin, w * sizeof *merged);
      at += w;
      t->objs[i].nslots += (uint32_t)w;
    }
  }
  t->a->free_fn(t->a->ctx, sorted);
  t->a->free_fn(t->a->ctx, start);
  t->a->free_fn(t->a->ctx, t->slots);
  t->slots = merged;
  t->slots_cap = total;
  t->nslots = total;
}

/* After the weak slots are settled, each laid-out object's copy: its weak
 * slots must be integer fields of their width, as its traced ones were, and
 * its fields become little-endian and its padding zero. */
typedef struct WeakCheck {
  const unsigned char * copy;
  const GRHEAP_Layout * layout;
  uint64_t size;
  bool bad;
} WeakCheck;

static void weak_check(void * user, const void * slot, size_t slot_bytes) {
  WeakCheck * w = user;
  uint64_t offset = (uint64_t)((const unsigned char *)slot - w->copy);
  if (!layout_slot_ok(w->layout, w->size, offset, slot_bytes)) {
    w->bad = true;
  }
}

static void take_portable(GRHEAP_Take * t) {
  for (size_t i = 0; t->failure == GRHEAP_OK && i < t->nobjs; i++) {
    const GRHEAP_Type * type = t->types[t->objs[i].type];
    const GRHEAP_Layout * layout = grheap_type_layout(type);
    if (layout == NULL) {
      continue;
    }
    unsigned char * copy = t->data.p + t->objs[i].payload_off;
    if (grheap_type_weak(type) != NULL) {
      WeakCheck w = {copy, layout, t->objs[i].size, false};
      grheap_weak_each_slot(type, copy, (size_t)t->objs[i].size, weak_check, &w);
      if (w.bad) {
        take_fail_type(t, GRHEAP_ERR_INVALID, type,
            "a weak slot that is not an integer field of its width in the type's layout");
        return;
      }
    }
    layout_fix(layout, copy, t->objs[i].size);
  }
}

static void take_free(GRHEAP_Take * t) {
  const GRHEAP_Allocator * a = t->a;
  a->free_fn(a->ctx, t->objs);
  a->free_fn(a->ctx, t->payloads);
  a->free_fn(a->ctx, t->table);
  a->free_fn(a->ctx, (void *)t->types);
  a->free_fn(a->ctx, t->slots);
  a->free_fn(a->ctx, t->codecs);
  a->free_fn(a->ctx, t->wslots);
  a->free_fn(a->ctx, t->wdone);
  a->free_fn(a->ctx, t->roots);
  a->free_fn(a->ctx, t->data.p);
  a->free_fn(a->ctx, t->extra.p);
  a->free_fn(a->ctx, t->names.p);
  a->free_fn(a->ctx, t->name_offsets);
  a->free_fn(a->ctx, t->ext);
  a->free_fn(a->ctx, t->ext_table);
  a->free_fn(a->ctx, t->ext_name_off);
  a->free_fn(a->ctx, t->ext_name_len);
}

static size_t prefix_bytes(void) {
  return MAGIC_SIZE + 2u + 2u + 1u + (sizeof PRODUCER - 1u) + 1u + (sizeof IDENTITY - 1u);
}

/* Adds `n` to `*at`, refusing a total past GRHEAP_IMAGE_MAX_BYTES (which is
 * also below SIZE_MAX / 2 on a 64-bit host; a 32-bit one checks SIZE_MAX). */
static bool grow(uint64_t * at, uint64_t n) {
  if (n > GRHEAP_IMAGE_MAX_BYTES - *at) {
    return false;
  }
  *at += n;
  return true;
}

/* Two externals with one name would resolve to one object: the merge would
 * join two identities. Sorted by length, then bytes. */
typedef struct NameRef {
  const unsigned char * p;
  uint64_t len;
} NameRef;

static int compare_names(const void * a, const void * b) {
  const NameRef * x = a;
  const NameRef * y = b;
  if (x->len != y->len) {
    return x->len < y->len ? -1 : 1;
  }
  return memcmp(x->p, y->p, (size_t)x->len);
}

/* GRHEAP_OK, INVALID for a repeated name, or OOM. */
static GRHEAP_Result names_distinct(const GRHEAP_Allocator * a,
    const unsigned char * base, const uint64_t * offs, size_t offs_stride,
    const uint64_t * lens, size_t n) {
  if (n < 2) {
    return GRHEAP_OK;
  }
  NameRef * refs = a->malloc_fn(a->ctx, n * sizeof *refs);
  if (refs == NULL) {
    return GRHEAP_ERR_OOM;
  }
  for (size_t i = 0; i < n; i++) {
    refs[i].p = base + offs[i * offs_stride];
    refs[i].len = lens[i * offs_stride];
  }
  qsort(refs, n, sizeof *refs, compare_names);
  bool repeated = false;
  for (size_t i = 1; i < n && !repeated; i++) {
    repeated = compare_names(&refs[i - 1u], &refs[i]) == 0;
  }
  a->free_fn(a->ctx, refs);
  return repeated ? GRHEAP_ERR_INVALID : GRHEAP_OK;
}

/* Lays out the sections and writes the image, every field little-endian. */
static GRHEAP_Result take_assemble(GRHEAP_Take * t, GRHEAP_Image ** out) {
  const GRHEAP_Heap * heap = t->heap;
  if (t->nobjs > GRHEAP_IMAGE_MAX_OBJECTS) {
    return GRHEAP_ERR_LIMIT;
  }
  ImgHeader h;
  memset(&h, 0, sizeof h);
  h.flags = (host_big_endian() ? FLAG_BIG_ENDIAN : 0) | (t->subgraph ? FLAG_SUBGRAPH : 0);
  h.nexternals = t->n_ext;
  h.pointer_bytes = sizeof(void *);
  h.next_id = heap->next_id;
  if (t->subgraph) {
    /* A merge issues fresh IDs, so a subgraph's say only which objects had
     * one: ordinals in image order, which keep the image independent of the
     * source's numbering (a retake from the destination is byte-identical).
     * The hash each answered with is `hash_id`. */
    uint64_t ordinal = 0;
    for (size_t i = 0; i < t->nobjs; i++) {
      if (t->objs[i].id != 0) {
        t->objs[i].id = ++ordinal;
      }
    }
    h.next_id = ordinal;
  }
  h.nobjects = t->nobjs;
  h.ntypes = t->ntypes;
  h.nroots = t->nroots;
  h.nslots = t->nslots;
  h.ncodecs = t->ncodecs;
  uint64_t layouts_len = 0;
  for (size_t i = 0; i < t->ntypes; i++) {
    const GRHEAP_Layout * l = grheap_type_layout(t->types[i]);
    layouts_len += l == NULL ? 0 : layout_bytes(l);
  }
  uint64_t at = prefix_bytes() + HEADER_BYTES;
  bool fits = true;
  h.types_off = at;
  fits = fits && grow(&at, (uint64_t)t->ntypes * REC_TYPE);
  h.objects_off = at;
  fits = fits && grow(&at, (uint64_t)t->nobjs * REC_OBJECT);
  h.slots_off = at;
  fits = fits && grow(&at, (uint64_t)t->nslots * REC_SLOT);
  h.codecs_off = at;
  fits = fits && grow(&at, (uint64_t)t->ncodecs * REC_CODEC);
  h.externals_off = at;
  fits = fits && grow(&at, (uint64_t)t->n_ext * REC_EXTERNAL);
  h.roots_off = at;
  fits = fits && grow(&at, (uint64_t)t->nroots * REC_ROOT);
  h.strings_off = at;
  fits = fits && grow(&at, t->names.len);
  h.layouts_off = at;
  fits = fits && grow(&at, layouts_len);
  h.data_off = at;
  fits = fits && grow(&at, t->data.len);
  h.extra_off = at;
  fits = fits && grow(&at, t->extra.len);
  h.total = at;
  if (!fits || at > SIZE_MAX - sizeof(GRHEAP_Image)) {
    return GRHEAP_ERR_LIMIT;
  }
  GRHEAP_Image * image =
      t->a->calloc_fn(t->a->ctx, 1, sizeof *image + (size_t)at);
  if (image == NULL) {
    return GRHEAP_ERR_OOM;
  }
  image->allocator = *t->a;
  image->refs = 1;
  image->size = (size_t)at;
  unsigned char * b = image->bytes;

  unsigned char * p = b;
  memcpy(p, MAGIC, MAGIC_SIZE);
  p += MAGIC_SIZE;
  p = put_u16(p, KIND_HEAP_IMAGE);
  p = put_u16(p, FORMAT_VERSION);
  *p++ = (unsigned char)(sizeof PRODUCER - 1u);
  memcpy(p, PRODUCER, sizeof PRODUCER - 1u);
  p += sizeof PRODUCER - 1u;
  *p++ = (unsigned char)(sizeof IDENTITY - 1u);
  memcpy(p, IDENTITY, sizeof IDENTITY - 1u);
  p += sizeof IDENTITY - 1u;
  const uint64_t fields[HEADER_FIELDS] = {h.flags, h.pointer_bytes, h.next_id,
      h.nobjects, h.ntypes, h.nroots, h.nslots, h.ncodecs, h.types_off,
      h.objects_off, h.slots_off, h.codecs_off, h.roots_off, h.strings_off,
      h.layouts_off, h.data_off, h.extra_off, h.total, h.nexternals,
      h.externals_off};
  for (size_t i = 0; i < HEADER_FIELDS; i++) {
    p = put_u64(p, fields[i]);
  }

  uint64_t layout_at = h.layouts_off;
  for (size_t i = 0; i < t->ntypes; i++) {
    const GRHEAP_Layout * l = grheap_type_layout(t->types[i]);
    ImgType rec = {h.strings_off + t->name_offsets[i], strlen(t->types[i]->name),
        img_codec(grheap_type_codec(heap, t->types[i])), 0, 0, 0};
    if (l != NULL) {
      rec.flags = TYPE_LAID_OUT;
      rec.layout_off = layout_at;
      rec.layout_len = layout_bytes(l);
      put_layout(b + layout_at, l);
      layout_at += rec.layout_len;
    }
    put_type(b + h.types_off + i * REC_TYPE, &rec);
  }
  for (size_t i = 0; i < t->nobjs; i++) {
    put_object(b + h.objects_off + i * REC_OBJECT, &t->objs[i]);
  }
  for (size_t i = 0; i < t->nslots; i++) {
    put_slot(b + h.slots_off + i * REC_SLOT, &t->slots[i]);
  }
  for (size_t i = 0; i < t->ncodecs; i++) {
    put_codec(b + h.codecs_off + i * REC_CODEC, &t->codecs[i]);
  }
  for (size_t i = 0; i < t->n_ext; i++) {
    unsigned char * e = b + h.externals_off + i * REC_EXTERNAL;
    e = put_u64(e, h.strings_off + t->ext_name_off[i]);
    (void)put_u64(e, t->ext_name_len[i]);
  }
  for (size_t i = 0; i < t->nroots; i++) {
    put_root(b + h.roots_off + i * REC_ROOT, &t->roots[i]);
  }
  if (t->names.len != 0) {
    memcpy(b + h.strings_off, t->names.p, t->names.len);
  }
  if (t->data.len != 0) {
    memcpy(b + h.data_off, t->data.p, t->data.len);
  }
  if (t->extra.len != 0) {
    memcpy(b + h.extra_off, t->extra.p, t->extra.len);
  }
  *out = image;
  return GRHEAP_OK;
}

void grheap_image_failure_free(GRHEAP_Heap * heap) {
  if (heap->image_failure_name != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->image_failure_name);
    heap->image_failure_name = NULL;
  }
  if (heap->image_failure_external != NULL) {
    heap->allocator->free_fn(heap->allocator->ctx, heap->image_failure_external);
    heap->image_failure_external = NULL;
  }
}

/* Records the outcome of a take or restore. `unresolved`, when not NULL, is a
 * type name the destination did not resolve, read from the image: the record
 * keeps a copy, since the image may be released before the host reads it. A
 * copy the allocator refuses leaves the record's type NULL; the result and
 * the reason still say what happened. */
static void image_fail(GRHEAP_Heap * heap, GRHEAP_Result result,
    const GRHEAP_Type * type, const char * unresolved, const char * reason) {
  grheap_image_failure_free(heap);
  heap->image_failure.result = result;
  heap->image_failure.type = type == NULL ? NULL : type->name;
  heap->image_failure.reason = reason;
  heap->image_failure.external = NULL;
  heap->image_failure.external_length = 0;
  if (unresolved != NULL) {
    size_t n = strlen(unresolved) + 1u;
    heap->image_failure_name = heap->allocator->malloc_fn(heap->allocator->ctx, n);
    if (heap->image_failure_name != NULL) {
      memcpy(heap->image_failure_name, unresolved, n);
    }
    heap->image_failure.type = heap->image_failure_name;
  }
}

/* Adds to the record an external name the destination did not resolve, read
 * from the image: a copy, as image_fail's type name is. */
static void image_fail_external(GRHEAP_Heap * heap, const void * name, size_t length) {
  heap->image_failure_external = heap->allocator->malloc_fn(heap->allocator->ctx, length);
  if (heap->image_failure_external != NULL) {
    memcpy(heap->image_failure_external, name, length);
    heap->image_failure.external = heap->image_failure_external;
    heap->image_failure.external_length = length;
  }
}

GRHEAP_Result grheap_image_failure(
    const GRHEAP_Heap * heap, GRHEAP_ImageFailure * out_failure) {
  if (heap == NULL || out_failure == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  *out_failure = heap->image_failure;
  return GRHEAP_OK;
}

/* The walk, the checks and the assembly, shared by both takes. */
static GRHEAP_Result take_finish(GRHEAP_Take * t, GRHEAP_Result r, GRHEAP_Image ** out_image) {
  GRHEAP_Heap * heap = t->heap;
  heap->busy++; /* a hook that allocates in the heap is refused */
  if (r == GRHEAP_OK && t->failure == GRHEAP_OK) {
    take_walk_all(t);
    take_merge_weak(t);
    take_portable(t);
  }
  heap->busy--;
  if (r == GRHEAP_OK) {
    r = t->failure;
  }
  if (r == GRHEAP_OK) {
    r = names_distinct(t->a, t->names.p, t->ext_name_off, 1, t->ext_name_len, t->n_ext);
    if (r == GRHEAP_ERR_INVALID) {
      t->fail_reason = "two external objects with one name";
    }
  }
  if (r == GRHEAP_OK) {
    r = take_assemble(t, out_image);
  }
  if (r != GRHEAP_OK) {
    image_fail(heap, r, t->fail_type, NULL, t->fail_reason);
  }
  take_free(t);
  return r;
}

GRHEAP_Result grheap_image_take(GRHEAP_Heap * heap,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image) {
  if (!grheap_usable(heap) || out_image == NULL || heap->busy != 0) {
    return GRHEAP_ERR_INVALID;
  }
  image_fail(heap, GRHEAP_OK, NULL, NULL, NULL);
  /* What a heap can hold that an image cannot carry: a pointer the heap does
   * not own and so cannot rewrite, a keep-alive the destination has no way to
   * recreate, and a slot that is not traced. Refused before anything is
   * walked. */
  if (heap->nroots != 0 || heap->handles != NULL || heap->state.stats.pins != 0) {
    image_fail(heap, GRHEAP_ERR_INVALID, NULL, NULL,
        "a registered root, a handle or a pin, which an image cannot carry");
    return GRHEAP_ERR_INVALID;
  }
  for (size_t i = 0; i < heap->nspans; i++) {
    if (heap->spans[i]->npinned != 0) {
      image_fail(heap, GRHEAP_ERR_INVALID, NULL, NULL,
          "a registered root, a handle or a pin, which an image cannot carry");
      return GRHEAP_ERR_INVALID;
    }
  }
  GRHEAP_Take t;
  memset(&t, 0, sizeof t);
  t.heap = heap;
  t.a = allocator != NULL ? allocator : grheap_allocator_default();

  GRCORE_RootVisitor visitor = {&t, take_root_slot, take_root_range};
  GRHEAP_Result r = GRHEAP_OK;
  if (grheap_roots_enumerate(heap, &visitor) != GRCORE_OK) {
    r = GRHEAP_ERR_INVALID;
  }
  if (r == GRHEAP_OK && t.range_seen) {
    take_fail(&t, GRHEAP_ERR_INVALID);
  }
  return take_finish(&t, r, out_image);
}

GRHEAP_Result grheap_image_take_subgraph(GRHEAP_Heap * heap,
    void * const * roots, size_t nroots, const GRHEAP_SubgraphEnv * env,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image) {
  if (!grheap_usable(heap) || out_image == NULL || heap->busy != 0 ||
      roots == NULL || nroots == 0) {
    return GRHEAP_ERR_INVALID;
  }
  image_fail(heap, GRHEAP_OK, NULL, NULL, NULL);
  /* See grheap_type_valid: judged by `size` alone. */
  if (env != NULL && (env->size < offsetof(GRHEAP_SubgraphEnv, user) + sizeof env->user ||
                         env->size % _Alignof(GRHEAP_SubgraphEnv) != 0)) {
    image_fail(heap, GRHEAP_ERR_INVALID, NULL, NULL, "an environment whose size is not valid");
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_Take t;
  memset(&t, 0, sizeof t);
  t.heap = heap;
  t.a = allocator != NULL ? allocator : grheap_allocator_default();
  t.subgraph = true;
  t.env = env;
  for (size_t i = 0; i < nroots && t.failure == GRHEAP_OK; i++) {
    GRHEAP_Span * span;
    size_t index;
    if (roots[i] == NULL ||
        !grheap_locate(heap, (uintptr_t)roots[i], true, &span, &index) ||
        grheap_payload(span, index) != roots[i]) {
      take_fail_type(&t, GRHEAP_ERR_INVALID, NULL, "a stated root that is not a live object");
      break;
    }
    uint32_t ext_index;
    if (take_external(&t, roots[i], &ext_index)) {
      take_fail_type(&t, GRHEAP_ERR_INVALID, NULL,
          "a stated root the environment calls external");
      break;
    }
    if (t.failure != GRHEAP_OK) {
      break;
    }
    uint32_t target = take_intern(&t, roots[i]);
    if (target == UINT32_MAX) {
      break;
    }
    void * grown = array_reserve(t.a, t.roots, &t.roots_cap, t.nroots, sizeof *t.roots);
    if (grown == NULL) {
      take_fail(&t, GRHEAP_ERR_OOM);
      break;
    }
    t.roots = grown;
    ImgRoot root = {0, (uint64_t)target + 1u, {0, 0, UINT64_MAX, 0, 0}};
    t.roots[t.nroots++] = root;
  }
  return take_finish(&t, GRHEAP_OK, out_image);
}

/* ---- reading an image --------------------------------------------------- */

/* Every read of an image goes through memcpy, so the bytes may sit at any
 * address: a context snapshot lends its blob from inside its container, at
 * whatever offset the blob's name and identity leave. */
#define CORRUPT_FORMAT "bytes that break the heap image format"

static GRHEAP_Result refuse(const char ** reason, GRHEAP_Result r, const char * why) {
  if (reason != NULL) {
    *reason = why;
  }
  return r;
}

/* The prefix and the header: CORRUPT for bytes that break the format,
 * UNSUPPORTED for a well-formed image of another kind, version, producer or
 * build, LIMIT for one past the caps. Every section is then inside the
 * image, in order, and each count fits its section's room. */
static GRHEAP_Result read_header(
    const unsigned char * b, size_t size, ImgHeader * h, const char ** reason) {
  if (size < MAGIC_SIZE || memcmp(b, MAGIC, MAGIC_SIZE) != 0) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, "bytes that are not a heap image");
  }
  /* Through a variable: where size_t has 32 bits, comparing the cast itself
   * is a constant the compiler rejects (-Wtype-limits). */
  const uint64_t bytes = size;
  if (bytes > GRHEAP_IMAGE_MAX_BYTES) {
    return refuse(reason, GRHEAP_ERR_LIMIT, "an image larger than GRHEAP_IMAGE_MAX_BYTES");
  }
  size_t at = MAGIC_SIZE;
  if (size - at < 5u) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  uint16_t kind = get_u16(b + at);
  uint16_t version = get_u16(b + at + 2);
  size_t producer = b[at + 4];
  at += 5;
  if (size - at < producer + 1u) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  const unsigned char * producer_bytes = b + at;
  at += producer;
  size_t identity = b[at];
  at += 1;
  if (size - at < identity) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  const unsigned char * identity_bytes = b + at;
  at += identity;
  if (kind != KIND_HEAP_IMAGE) {
    return refuse(reason, GRHEAP_ERR_UNSUPPORTED, "a container of another kind");
  }
  if (version != FORMAT_VERSION) {
    return refuse(reason, GRHEAP_ERR_UNSUPPORTED, "an image format version this build does not read");
  }
  if (producer != sizeof PRODUCER - 1u || memcmp(producer_bytes, PRODUCER, producer) != 0) {
    return refuse(reason, GRHEAP_ERR_UNSUPPORTED, "an image another producer wrote");
  }
  if (identity != sizeof IDENTITY - 1u || memcmp(identity_bytes, IDENTITY, identity) != 0) {
    return refuse(reason, GRHEAP_ERR_UNSUPPORTED, "an image another build of runtime-heap wrote");
  }
  if (size - at < HEADER_BYTES) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  uint64_t f[HEADER_FIELDS];
  for (size_t i = 0; i < HEADER_FIELDS; i++) {
    f[i] = get_u64(b + at + 8u * i);
  }
  h->flags = f[0];
  h->pointer_bytes = f[1];
  h->next_id = f[2];
  h->nobjects = f[3];
  h->ntypes = f[4];
  h->nroots = f[5];
  h->nslots = f[6];
  h->ncodecs = f[7];
  h->types_off = f[8];
  h->objects_off = f[9];
  h->slots_off = f[10];
  h->codecs_off = f[11];
  h->roots_off = f[12];
  h->strings_off = f[13];
  h->layouts_off = f[14];
  h->data_off = f[15];
  h->extra_off = f[16];
  h->total = f[17];
  h->nexternals = f[18];
  h->externals_off = f[19];
  if ((h->flags & ~(FLAG_BIG_ENDIAN | FLAG_SUBGRAPH)) != 0 ||
      (h->pointer_bytes != 4 && h->pointer_bytes != 8) || h->total != size) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  if (h->nobjects > GRHEAP_IMAGE_MAX_OBJECTS) {
    return refuse(reason, GRHEAP_ERR_LIMIT, "an image of more than GRHEAP_IMAGE_MAX_OBJECTS objects");
  }
  /* The sections start where the header ends and follow in order; each
   * count fits the room before the next, which also bounds every product. */
  uint64_t offsets[] = {h->types_off, h->objects_off, h->slots_off, h->codecs_off,
      h->externals_off, h->roots_off, h->strings_off, h->layouts_off, h->data_off,
      h->extra_off, h->total};
  uint64_t floor = at + HEADER_BYTES;
  if (h->types_off != floor) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
    if (offsets[i] < floor || offsets[i] > h->total) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
    floor = offsets[i];
  }
  if (h->ntypes != (h->objects_off - h->types_off) / REC_TYPE ||
      (h->objects_off - h->types_off) % REC_TYPE != 0 ||
      h->nobjects != (h->slots_off - h->objects_off) / REC_OBJECT ||
      (h->slots_off - h->objects_off) % REC_OBJECT != 0 ||
      h->nslots != (h->codecs_off - h->slots_off) / REC_SLOT ||
      (h->codecs_off - h->slots_off) % REC_SLOT != 0 ||
      h->ncodecs != (h->externals_off - h->codecs_off) / REC_CODEC ||
      (h->externals_off - h->codecs_off) % REC_CODEC != 0 ||
      h->nexternals != (h->roots_off - h->externals_off) / REC_EXTERNAL ||
      (h->roots_off - h->externals_off) % REC_EXTERNAL != 0 ||
      h->nroots != (h->strings_off - h->roots_off) / REC_ROOT ||
      (h->strings_off - h->roots_off) % REC_ROOT != 0) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  return GRHEAP_OK;
}

typedef struct View {
  const unsigned char * bytes;
  size_t size;
  ImgHeader h;
} View;

static GRHEAP_Result view_open(
    View * v, const void * bytes, size_t size, const char ** reason) {
  v->bytes = bytes;
  v->size = size;
  return read_header(v->bytes, v->size, &v->h, reason);
}

static ImgObject view_object(const View * v, size_t i) {
  return get_object(v->bytes + v->h.objects_off + i * REC_OBJECT);
}

static ImgSlot view_slot(const View * v, size_t i) {
  return get_slot(v->bytes + v->h.slots_off + i * REC_SLOT);
}

static ImgType view_type(const View * v, size_t i) {
  return get_type(v->bytes + v->h.types_off + i * REC_TYPE);
}

/* A codec table entry the slot names, which must exist and be well formed:
 * the image is hostile input until it is checked. */
static bool view_codec_ok(const View * v, uint32_t index) {
  if (index >= v->h.ncodecs) {
    return false;
  }
  ImgCodec c = get_codec(v->bytes + v->h.codecs_off + (size_t)index * REC_CODEC);
  return c.shift < 64u && (c.tag_value & ~c.tag_mask) == 0;
}

static GRHEAP_ValueCodec view_codec(const View * v, uint32_t index) {
  ImgCodec c = get_codec(v->bytes + v->h.codecs_off + (size_t)index * REC_CODEC);
  GRHEAP_ValueCodec r = {c.tag_mask, c.tag_value, c.mask, (unsigned)c.shift, c.base};
  return r;
}

static ImgRoot view_root(const View * v, size_t i) {
  return get_root(v->bytes + v->h.roots_off + i * REC_ROOT);
}

/* External `i`'s name: its offset from the image's start, and its length. */
static void view_external(const View * v, size_t i, uint64_t * out_off, uint64_t * out_len) {
  const unsigned char * e = v->bytes + v->h.externals_off + i * REC_EXTERNAL;
  *out_off = get_u64(e);
  *out_len = get_u64(e + 8);
}

static int compare_u64(const void * a, const void * b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}

/* Everything about the image that needs no heap: each type's name and
 * recorded layout, each object's bounds and size against its recorded
 * layout, each slot and root, and the stable IDs. CORRUPT for any failure,
 * or OOM. */
static GRHEAP_Result check_structure(
    const View * v, const GRHEAP_Allocator * a, const char ** reason) {
  const ImgHeader * h = &v->h;
  for (size_t i = 0; i < h->ntypes; i++) {
    ImgType rec = view_type(v, i);
    if (rec.name_off < h->strings_off || rec.name_off >= h->layouts_off ||
        rec.name_len >= h->layouts_off - rec.name_off ||
        v->bytes[rec.name_off + rec.name_len] != 0 ||
        memchr(v->bytes + rec.name_off, 0, (size_t)rec.name_len) != NULL ||
        (rec.flags & ~TYPE_LAID_OUT) != 0) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
    if ((rec.flags & TYPE_LAID_OUT) == 0
            ? rec.layout_off != 0 || rec.layout_len != 0
            : rec.layout_off < h->layouts_off || rec.layout_off > h->data_off ||
                rec.layout_len > h->data_off - rec.layout_off ||
                !recorded_layout_ok(v->bytes + rec.layout_off, rec.layout_len)) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
  }
  uint64_t data_size = h->extra_off - h->data_off;
  uint64_t extra_size = h->total - h->extra_off;
  size_t raw_width = (size_t)h->pointer_bytes;
  for (size_t i = 0; i < h->nobjects; i++) {
    ImgObject o = view_object(v, i);
    if (o.type >= h->ntypes || o.size > data_size ||
        o.payload_off > data_size - o.size || o.slots_first > h->nslots ||
        o.nslots > h->nslots - o.slots_first || o.extra_off > extra_size ||
        o.extra_len > extra_size - o.extra_off || o.id > h->next_id ||
        (o.id == 0) != (o.hash_id == 0)) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
    ImgType rec = view_type(v, o.type);
    if ((rec.flags & TYPE_LAID_OUT) != 0) {
      const unsigned char * l = v->bytes + rec.layout_off;
      uint64_t head = get_u64(l), element = get_u64(l + 8);
      if (o.size < head || (element == 0 ? o.size != head : (o.size - head) % element != 0)) {
        return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
      }
    }
    for (uint64_t k = 0; k < o.nslots; k++) {
      ImgSlot sl = view_slot(v, (size_t)(o.slots_first + k));
      uint32_t encoding = SLOT_ENCODING(sl.kind);
      size_t width = encoding == SLOT_RAW ? raw_width : 8u;
      uint64_t targets = (sl.kind & SLOT_EXTERNAL) != 0 ? h->nexternals : h->nobjects;
      if (sl.target >= targets || sl.offset > o.size ||
          (sl.kind & ~(uint32_t)(SLOT_EXTERNAL | 3u)) != 0 || encoding > SLOT_WORD_CODEC ||
          o.size - sl.offset < width ||
          (encoding == SLOT_WORD_CODEC && !view_codec_ok(v, sl.codec))) {
        return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
      }
    }
  }
  bool subgraph = (h->flags & FLAG_SUBGRAPH) != 0;
  for (size_t i = 0; i < h->nroots; i++) {
    ImgRoot root = view_root(v, i);
    /* A subgraph's roots are its stated objects, and nothing else. */
    if (root.target_plus1 > h->nobjects ||
        (subgraph && (root.target_plus1 == 0 || root.word != 0))) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
  }
  /* Externals belong to a subgraph; each name is inside the strings section,
   * not empty, not past the longest, and not another's. */
  if ((!subgraph && h->nexternals != 0) || (subgraph && h->nroots == 0)) {
    return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
  }
  for (size_t i = 0; i < h->nexternals; i++) {
    uint64_t off, len;
    view_external(v, i, &off, &len);
    if (off < h->strings_off || off > h->layouts_off || len == 0 ||
        len > GRHEAP_IMAGE_MAX_EXTERNAL_NAME || len > h->layouts_off - off) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, CORRUPT_FORMAT);
    }
  }
  if (h->nexternals > 1) {
    /* Pairs (offset, length), read once: the names are compared in place. */
    uint64_t * pairs = a->malloc_fn(a->ctx, (size_t)h->nexternals * 2u * sizeof *pairs);
    if (pairs == NULL) {
      return refuse(reason, GRHEAP_ERR_OOM, NULL);
    }
    for (size_t i = 0; i < h->nexternals; i++) {
      view_external(v, i, &pairs[2u * i], &pairs[2u * i + 1u]);
    }
    GRHEAP_Result names =
        names_distinct(a, v->bytes, pairs, 2, pairs + 1, (size_t)h->nexternals);
    a->free_fn(a->ctx, pairs);
    if (names == GRHEAP_ERR_OOM) {
      return refuse(reason, GRHEAP_ERR_OOM, NULL);
    }
    if (names != GRHEAP_OK) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, "two external references with one name");
    }
  }
  /* A stable ID names one object: two objects with the same one would make
   * grheap_object_of_id answer with either. */
  if (h->nobjects > 1) {
    uint64_t * ids = a->malloc_fn(a->ctx, (size_t)h->nobjects * sizeof *ids);
    if (ids == NULL) {
      return refuse(reason, GRHEAP_ERR_OOM, NULL);
    }
    size_t n = 0;
    for (size_t i = 0; i < h->nobjects; i++) {
      uint64_t id = view_object(v, i).id;
      if (id != 0) {
        ids[n++] = id;
      }
    }
    qsort(ids, n, sizeof *ids, compare_u64);
    bool repeated = false;
    for (size_t i = 1; i < n && !repeated; i++) {
      repeated = ids[i] == ids[i - 1];
    }
    a->free_fn(a->ctx, ids);
    if (repeated) {
      return refuse(reason, GRHEAP_ERR_CORRUPT, "two objects with one stable ID");
    }
  }
  return GRHEAP_OK;
}

GRHEAP_Result grheap_image_from_bytes(const void * bytes, size_t size,
    const GRHEAP_Allocator * allocator, GRHEAP_Image ** out_image,
    const char ** out_reason) {
  if (out_reason != NULL) {
    *out_reason = NULL;
  }
  if ((bytes == NULL && size != 0) || out_image == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  const GRHEAP_Allocator * a = allocator != NULL ? allocator : grheap_allocator_default();
  /* The prefix and header first, on the caller's bytes: a refusal costs no
   * copy, and the size is known to be within the caps before one is made. */
  View probe;
  GRHEAP_Result r = view_open(&probe, bytes, size, out_reason);
  if (r != GRHEAP_OK) {
    return r;
  }
  if (size > SIZE_MAX - sizeof(GRHEAP_Image)) {
    return refuse(out_reason, GRHEAP_ERR_LIMIT, "an image larger than this host can hold");
  }
  GRHEAP_Image * image = a->malloc_fn(a->ctx, sizeof *image + size);
  if (image == NULL) {
    return GRHEAP_ERR_OOM;
  }
  image->allocator = *a;
  image->refs = 1;
  image->size = size;
  memcpy(image->bytes, bytes, size);
  View v;
  r = view_open(&v, image->bytes, size, out_reason);
  if (r == GRHEAP_OK) {
    r = check_structure(&v, a, out_reason);
  }
  if (r != GRHEAP_OK) {
    a->free_fn(a->ctx, image);
    return r;
  }
  *out_image = image;
  return GRHEAP_OK;
}

/* ---- instantiate: the pieces ---------------------------------------------- */

typedef struct GRHEAP_Pending GRHEAP_Pending;

struct GRHEAP_Pending {
  void ** addrs;        /* the objects made, in the image's order */
  size_t count;         /* how many are made so far */
  size_t nobjects;
  const unsigned char * roots; /* in the image, which outlives the restore */
  size_t nroots;
  bool ids;             /* IDs were adopted */
  bool prepared;
  bool merge;           /* a subgraph merged into a heap that may hold objects */
  size_t ids_before;    /* what a merge's undo puts back */
  uint64_t next_id_before;
};

size_t grheap_pending_count(const GRHEAP_Heap * heap) {
  return heap->pending == NULL ? 0 : heap->pending->count;
}

void * grheap_pending_object(const GRHEAP_Heap * heap, size_t index) {
  return heap->pending->addrs[index];
}

static void pending_destroy(GRHEAP_Heap * heap, GRHEAP_Pending * p) {
  if (p == NULL) {
    return;
  }
  heap->allocator->free_fn(heap->allocator->ctx, p->addrs);
  heap->allocator->free_fn(heap->allocator->ctx, p);
}

void grheap_pending_free(GRHEAP_Heap * heap) {
  grheap_tables_keep(heap);
  pending_destroy(heap, heap->pending);
  heap->pending = NULL;
}

/* Frees exactly the objects a restore made. In a collected heap every other
 * object is marked and a sweep frees the rest, with its `destroy` hooks and its
 * shadow bookkeeping. An arena cannot free one object; what a failed restore
 * made stays until the arena is reset, unreachable. */
static void remove_objects(GRHEAP_Heap * heap, void ** addrs, size_t count) {
  if (heap->mode != GRHEAP_MODE_COLLECTED || count == 0) {
    return;
  }
  for (size_t i = 0; i < heap->nspans; i++) {
    GRHEAP_Span * s = heap->spans[i];
    if (s->kind != GRHEAP_SPAN_BLOCK) {
      continue;
    }
    size_t words = grheap_bit_words(s->bump);
    for (size_t w = 0; w < words; w++) {
      s->mark[w] = s->alloc[w];
    }
  }
  for (size_t i = 0; i < count; i++) {
    GRHEAP_Span * s;
    size_t index;
    if (grheap_locate(heap, (uintptr_t)addrs[i], true, &s, &index)) {
      grheap_bit_clear(s->mark, index);
    }
  }
  grheap_weak_drop_unmarked(heap);
  grheap_sweep(heap);
}

bool grheap_restore_env_valid(const GRHEAP_RestoreEnv * env) {
  /* See grheap_type_valid: judged by `size` alone. */
  return env != NULL && env->size >= GRHEAP_RESTORE_ENV_MIN_SIZE &&
      env->size % _Alignof(GRHEAP_RestoreEnv) == 0;
}

/* Which restore: the public whole-heap one (an empty heap), the heap key's in
 * a context restore (no IDs yet; objects another key made may exist), or a
 * subgraph merged into a heap that may hold anything (RH-16). */
typedef enum { RESTORE_WHOLE, RESTORE_KEY, RESTORE_MERGE } RestoreMode;

/* What a restore's refusal names, for the heap's failure record. */
typedef struct BindFail {
  const GRHEAP_Type * type;
  const char * name; /* a name nothing resolved, in the image's bytes */
  const char * reason;
  const unsigned char * external; /* an external name nothing resolved */
  size_t external_length;
} BindFail;

/* Checks the image against the heap, without changing anything but the
 * transient arrays it returns: the structure (check_structure), then each type
 * resolved by name with its codec and its layout or byte order, and what each
 * object needs of its type. `*out_types` is `ntypes` resolved types on
 * success. */
static GRHEAP_Result validate(GRHEAP_Heap * heap, const View * v,
    const GRHEAP_RestoreEnv * env, GRHEAP_ExternalResolver resolve_external,
    RestoreMode mode, const GRHEAP_Type *** out_types, void *** out_externals,
    BindFail * fail) {
  bool whole_heap = mode != RESTORE_MERGE;
  if (!grheap_usable(heap) || heap->busy != 0 ||
      !grheap_restore_env_valid(env) || env->resolve == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  if (heap->pending != NULL) {
    fail->reason = "a heap with a restore between its two phases";
    return GRHEAP_ERR_INVALID;
  }
  if (whole_heap && (heap->nids != 0 || heap->next_id != 0 ||
                        (mode == RESTORE_WHOLE && heap->state.stats.live_objects != 0))) {
    fail->reason = "a heap that is not empty";
    return GRHEAP_ERR_INVALID;
  }
  /* Each kind of image has its own call: a subgraph has no root slots to
   * write, and a whole heap's IDs and roots cannot merge. */
  if (((v->h.flags & FLAG_SUBGRAPH) != 0) == whole_heap) {
    fail->reason = whole_heap ? "an image of a subgraph, which only merges"
                              : "an image of a whole heap, which does not merge";
    return GRHEAP_ERR_INVALID;
  }
  uint64_t refusals = grcore_context_memory_refusals(heap->context);
  GRHEAP_Result r = check_structure(v, heap->allocator, &fail->reason);
  if (r == GRHEAP_ERR_OOM) {
    return grheap_failure(heap, refusals);
  }
  if (r != GRHEAP_OK) {
    return r;
  }
  const GRHEAP_Type ** types = NULL;
  if (v->h.ntypes != 0) {
    types = heap->allocator->calloc_fn(
        heap->allocator->ctx, (size_t)v->h.ntypes, sizeof *types);
    if (types == NULL) {
      return grheap_failure(heap, refusals);
    }
  }
  bool same_host = ((v->h.flags & FLAG_BIG_ENDIAN) != 0) == host_big_endian() &&
      v->h.pointer_bytes == sizeof(void *);
  for (size_t i = 0; r == GRHEAP_OK && i < v->h.ntypes; i++) {
    ImgType rec = view_type(v, i);
    const GRHEAP_Type * type =
        env->resolve(env->user, (const char *)v->bytes + rec.name_off);
    if (!grheap_type_valid(type)) {
      fail->name = (const char *)v->bytes + rec.name_off;
      fail->reason = "a type name the destination does not resolve to a valid type";
      r = GRHEAP_ERR_INVALID;
      break;
    }
    if (!img_codec_equal(&rec.codec, grheap_type_codec(heap, type))) {
      fail->type = type;
      fail->reason = "a type whose value encoding differs from the image's";
      r = GRHEAP_ERR_INVALID;
      break;
    }
    if ((rec.flags & TYPE_LAID_OUT) != 0
            ? !recorded_layout_is(v->bytes + rec.layout_off, rec.layout_len,
                  grheap_type_layout(type))
            : grheap_type_layout(type) != NULL) {
      fail->type = type;
      fail->reason = "a type laid out differently in the image than in the destination";
      r = GRHEAP_ERR_UNSUPPORTED;
      break;
    }
    if ((rec.flags & TYPE_LAID_OUT) == 0 && !same_host) {
      fail->type = type;
      fail->reason = "a type without a layout, from a host of another byte order or pointer width";
      r = GRHEAP_ERR_UNSUPPORTED;
      break;
    }
    types[i] = type;
  }
  for (size_t i = 0; r == GRHEAP_OK && i < v->h.nobjects; i++) {
    ImgObject o = view_object(v, i);
    const GRHEAP_Type * type = types[o.type];
    if (o.size > SIZE_MAX / 4u) {
      fail->reason = "an object larger than this host can hold";
      r = GRHEAP_ERR_LIMIT;
      break;
    }
    if (grheap_type_weak(type) != NULL && !grheap_weak_spec_fits(type, (size_t)o.size)) {
      fail->type = type;
      fail->reason = "a weak slot outside the payload";
      r = GRHEAP_ERR_INVALID;
      break;
    }
    if (o.extra_len != 0 && grheap_type_restore(type) == NULL) {
      fail->type = type;
      fail->reason = "extra bytes for a type with no restore hook";
      r = GRHEAP_ERR_INVALID;
      break;
    }
    const GRHEAP_Layout * layout = grheap_type_layout(type);
    for (uint64_t k = 0; layout != NULL && k < o.nslots; k++) {
      ImgSlot sl = view_slot(v, (size_t)(o.slots_first + k));
      if (!layout_slot_ok(layout, o.size, sl.offset,
              grheap_slot_bytes(SLOT_ENCODING(sl.kind) != SLOT_RAW))) {
        /* The layouts are equal, and the take put every slot on a field of
         * its width: only a raw pointer from a host of another pointer width
         * can miss, and anything else is a broken record. */
        bool other_width =
            SLOT_ENCODING(sl.kind) == SLOT_RAW && v->h.pointer_bytes != sizeof(void *);
        fail->type = type;
        fail->reason = other_width
            ? "a raw pointer slot from a host of another pointer width"
            : CORRUPT_FORMAT;
        r = other_width ? GRHEAP_ERR_UNSUPPORTED : GRHEAP_ERR_CORRUPT;
        break;
      }
    }
  }
  /* The externals, each resolved once, to a live object of this heap. */
  void ** externals = NULL;
  if (r == GRHEAP_OK && v->h.nexternals != 0) {
    if (resolve_external == NULL) {
      fail->reason = "an image with external references and no resolver for them";
      r = GRHEAP_ERR_INVALID;
    } else {
      externals = heap->allocator->calloc_fn(
          heap->allocator->ctx, (size_t)v->h.nexternals, sizeof *externals);
      if (externals == NULL) {
        r = grheap_failure(heap, refusals);
      }
    }
    for (size_t i = 0; r == GRHEAP_OK && i < v->h.nexternals; i++) {
      uint64_t off, len;
      view_external(v, i, &off, &len);
      void * object = resolve_external(env->user, v->bytes + off, (size_t)len);
      GRHEAP_Span * span;
      size_t index;
      if (object == NULL ||
          !grheap_locate(heap, (uintptr_t)object, true, &span, &index)) {
        fail->external = v->bytes + off;
        fail->external_length = (size_t)len;
        fail->reason = "an external name the destination does not resolve to a live object";
        r = GRHEAP_ERR_INVALID;
        break;
      }
      externals[i] = object;
    }
  }
  if (r != GRHEAP_OK) {
    heap->allocator->free_fn(heap->allocator->ctx, (void *)types);
    heap->allocator->free_fn(heap->allocator->ctx, externals);
    return r;
  }
  *out_types = types;
  *out_externals = externals;
  return GRHEAP_OK;
}

/* Walks one restored payload in SHADOW mode so that barrier-verify finds every
 * traced slot stored, as the verify instrument requires of a heap object. */
static void shadow_weak_slot(void * user, const void * slot, size_t slot_bytes) {
  grheap_shadow_set(
      (GRHEAP_Heap *)user, (uintptr_t)slot, grheap_slot_load(slot, slot_bytes));
}

static void shadow_object(GRHEAP_Heap * heap, void * payload) {
  const GRHEAP_Type * type = grheap_header(payload)->type;
  if (type->trace != NULL) {
    GRHEAP_Tracer tracer = {.heap = heap, .mode = GRHEAP_TRACE_SHADOW};
    type->trace(&tracer, payload);
  }
  if (grheap_type_weak(type) != NULL) {
    grheap_weak_each_slot(
        type, payload, grheap_header(payload)->size, shadow_weak_slot, heap);
  }
}

/* APPLY: makes the objects. On success the heap holds them, `*out_pending`
 * knows them, and the root slots are not yet written. */
static GRHEAP_Result apply(GRHEAP_Heap * heap, const View * v,
    const GRHEAP_RestoreEnv * env, GRHEAP_ExternalResolver resolve_external,
    RestoreMode mode, GRHEAP_Pending ** out_pending, BindFail * fail) {
  bool whole_heap = mode != RESTORE_MERGE;
  const GRHEAP_Type ** types = NULL;
  void ** externals = NULL;
  GRHEAP_Result r =
      validate(heap, v, env, resolve_external, mode, &types, &externals, fail);
  if (r != GRHEAP_OK) {
    return r;
  }
  uint64_t refusals = grcore_context_memory_refusals(heap->context);
  const GRHEAP_Allocator * a = heap->allocator;
  GRHEAP_Pending * pending = a->calloc_fn(a->ctx, 1, sizeof *pending);
  if (pending == NULL) {
    a->free_fn(a->ctx, (void *)types);
    a->free_fn(a->ctx, externals);
    return grheap_failure(heap, refusals);
  }
  pending->merge = !whole_heap;
  pending->ids_before = heap->nids;
  pending->next_id_before = heap->next_id;
  pending->nobjects = (size_t)v->h.nobjects;
  pending->roots = v->bytes + v->h.roots_off;
  pending->nroots = (size_t)v->h.nroots;
  if (pending->nobjects != 0) {
    pending->addrs = a->calloc_fn(a->ctx, pending->nobjects, sizeof(void *));
    if (pending->addrs == NULL) {
      pending_destroy(heap, pending);
      a->free_fn(a->ctx, (void *)types);
      a->free_fn(a->ctx, externals);
      return grheap_failure(heap, refusals);
    }
  }
  size_t id_count = 0;
  for (size_t i = 0; i < pending->nobjects; i++) {
    id_count += view_object(v, i).id != 0;
  }
  grheap_tables_hold(heap);
  if (id_count != 0 &&
      (id_count > SIZE_MAX - heap->nids ||
          !grheap_ids_reserve_total(heap, heap->nids + id_count))) {
    r = grheap_failure(heap, refusals);
  }
  if (r == GRHEAP_OK && !whole_heap && id_count > UINT64_MAX - heap->next_id) {
    fail->reason = "a heap whose stable IDs would run out";
    r = GRHEAP_ERR_LIMIT;
  }

  /* The cells. Nothing can collect between here and the end: the heap's own
   * allocation path, where a collection could run, is not used. */
  for (size_t i = 0; r == GRHEAP_OK && i < pending->nobjects; i++) {
    ImgObject o = view_object(v, i);
    size_t cell;
    if (!grheap_cell_size((size_t)o.size, &cell)) {
      r = GRHEAP_ERR_OOM;
      break;
    }
    void * cellp = heap->mode == GRHEAP_MODE_ARENA
        ? grheap_arena_take(heap, cell)
        : grheap_take_cell(heap, cell);
    if (cellp == NULL) {
      r = grheap_failure(heap, refusals);
      break;
    }
    GRHEAP_Header * header = cellp;
    header->type = types[o.type];
    header->size = o.size;
    void * payload = (unsigned char *)cellp + GRHEAP_HEADER_BYTES;
    memcpy(payload, v->bytes + v->h.data_off + o.payload_off, (size_t)o.size);
    if (grheap_type_layout(types[o.type]) != NULL) {
      layout_fix(grheap_type_layout(types[o.type]), payload, o.size);
    }
    pending->addrs[i] = payload;
    pending->count = i + 1;
    heap->state.stats.allocations++;
    heap->state.stats.live_objects++;
    size_t charged = cell;
    if (cell <= GRHEAP_SMALL_CELL_MAX) {
      (void)grheap_class_of(cell, &charged);
    }
    heap->state.stats.live_bytes += charged;
    heap->since_collect += charged;
    heap->since_decide += charged;
  }

  /* The references, from indices to the new addresses. */
  for (size_t i = 0; r == GRHEAP_OK && i < pending->nobjects; i++) {
    ImgObject o = view_object(v, i);
    unsigned char * payload = pending->addrs[i];
    for (uint64_t k = 0; k < o.nslots; k++) {
      ImgSlot s = view_slot(v, (size_t)(o.slots_first + k));
      uint64_t address = (s.kind & SLOT_EXTERNAL) != 0
          ? (uint64_t)(uintptr_t)externals[s.target]
          : (uint64_t)(uintptr_t)pending->addrs[s.target];
      uint32_t encoding = SLOT_ENCODING(s.kind);
      size_t width = grheap_slot_bytes(encoding != SLOT_RAW);
      uint64_t word = grheap_slot_load(payload + s.offset, width);
      if (encoding == SLOT_RAW) {
        word = address;
      } else if (encoding == SLOT_WORD_CODEC) {
        GRHEAP_ValueCodec own = view_codec(v, s.codec);
        word = encode_word(&own, word, address);
      } else {
        word = encode_word(grheap_type_codec(heap, types[o.type]), word, address);
      }
      grheap_slot_write(payload + s.offset, width, word);
    }
  }

  /* The weak objects join the heap's registry, so the next collection judges
   * their slots. They are registered before anything that can fail without
   * undoing it: a failure removes the objects, and the registry entries. */
  for (size_t i = 0; r == GRHEAP_OK && i < pending->nobjects; i++) {
    if (grheap_type_weak(types[view_object(v, i).type]) == NULL) {
      continue;
    }
    GRHEAP_WeakRoom room;
    if (!grheap_weak_reserve(
            heap, types[view_object(v, i).type], (size_t)view_object(v, i).size, &room)) {
      r = grheap_failure(heap, refusals);
      break;
    }
    grheap_weak_register(heap, pending->addrs[i], &room);
    if (heap->state.weak_mask != 0) {
      /* The same flip as unflip_slot: the destination's arm masks them. */
      grheap_weak_each_slot(types[view_object(v, i).type], pending->addrs[i],
          (size_t)view_object(v, i).size, unflip_slot, heap);
    }
  }

  /* The types' own host pointers, by name. */
  heap->busy++;
  for (size_t i = 0; r == GRHEAP_OK && i < pending->nobjects; i++) {
    ImgObject o = view_object(v, i);
    if (grheap_type_restore(types[o.type]) == NULL) {
      continue;
    }
    GRHEAP_ImageReader reader = {v->bytes + v->h.extra_off + o.extra_off,
        (size_t)o.extra_len, 0, false};
    r = grheap_type_restore(types[o.type])(
        heap->context, pending->addrs[i], &reader, env->user);
    if (r != GRHEAP_OK) {
      fail->type = types[o.type];
      fail->reason = "a type's restore hook refused its object";
    }
  }
  heap->busy--;

  if (r == GRHEAP_OK && heap->state.verify != GRHEAP_VERIFY_OFF) {
    heap->busy++;
    for (size_t i = 0; i < pending->nobjects; i++) {
      shadow_object(heap, pending->addrs[i]);
    }
    heap->busy--;
  }
  a->free_fn(a->ctx, (void *)types);
  a->free_fn(a->ctx, externals);

  if (r == GRHEAP_OK && !whole_heap) {
    /* A merge: fresh IDs after the heap's own, each keeping the hash it had.
     * Room was reserved and the numbering checked, so none fails. */
    for (size_t i = 0; i < pending->nobjects; i++) {
      ImgObject o = view_object(v, i);
      if (o.id != 0) {
        (void)grheap_ids_append(heap, pending->addrs[i], o.hash_id);
      }
    }
    pending->ids = id_count != 0;
  } else if (r == GRHEAP_OK && id_count != 0) {
    size_t n = 0;
    for (size_t i = 0; i < pending->nobjects; i++) {
      ImgObject o = view_object(v, i);
      if (o.id != 0) {
        heap->ids[n].id = o.id;
        heap->ids[n].object = pending->addrs[i];
        heap->ids[n].hash = o.hash_id;
        n++;
      }
    }
    grheap_ids_adopt(heap, n, v->h.next_id);
    pending->ids = true;
  } else if (r == GRHEAP_OK && v->h.next_id != 0) {
    /* Numbers were issued and nothing alive holds one: the next must still be
     * above them. */
    grheap_ids_adopt(heap, 0, v->h.next_id);
    pending->ids = true;
  }
  if (r != GRHEAP_OK) {
    remove_objects(heap, pending->addrs, pending->count);
    grheap_tables_return(heap);
    pending_destroy(heap, pending);
    return r;
  }
  *out_pending = pending;
  return GRHEAP_OK;
}

/* Counts the slots the context's sources report, and whether any range. */
typedef struct RootCount {
  size_t slots;
  bool range;
  bool mismatch; /* a slot's codec is not the one the image recorded */
  const GRHEAP_Heap * heap;
  const GRHEAP_Pending * p;
} RootCount;

static void count_slot(void * user, uint64_t * slot) {
  (void)slot;
  RootCount * c = user;
  /* The slot must be decoded by what it was taken under: COMMIT writes words
   * encoded by the codec of the source it finds there. */
  if (c->slots < c->p->nroots) {
    ImgRoot root = get_root(c->p->roots + c->slots * REC_ROOT);
    if (!img_codec_equal(&root.codec, grheap_root_codec(c->heap))) {
      c->mismatch = true;
    }
  }
  c->slots++;
}

static void count_range(void * user, const GRCORE_ConservativeRange * range) {
  if (range->hi > range->lo) {
    ((RootCount *)user)->range = true;
  }
}

/* PREPARE: COMMIT cannot fail if the destination reports the layout the image
 * recorded. */
static GRHEAP_Result prepare(GRHEAP_Heap * heap, GRHEAP_Pending * p) {
  RootCount count = {0, false, false, heap, p};
  GRCORE_RootVisitor visitor = {&count, count_slot, count_range};
  if (grheap_roots_enumerate(heap, &visitor) != GRCORE_OK ||
      count.range || count.mismatch || count.slots != p->nroots) {
    return GRHEAP_ERR_INVALID;
  }
  p->prepared = true;
  return GRHEAP_OK;
}

typedef struct RootWrite {
  const GRHEAP_Heap * heap;
  const GRHEAP_Pending * p;
  size_t next;
} RootWrite;

static void write_slot(void * user, uint64_t * slot) {
  RootWrite * w = user;
  if (w->next >= w->p->nroots) {
    /* More slots than PREPARE counted: a key that committed or prepared before
     * this one changed what the root sources report. The image has no record
     * for this one, and the roots section ends here: leave the slot alone. */
    w->next++;
    return;
  }
  ImgRoot root = get_root(w->p->roots + w->next * REC_ROOT);
  w->next++;
  if (root.target_plus1 == 0) {
    *slot = root.word;
  } else {
    *slot = encode_word(grheap_root_codec(w->heap), root.word,
        (uint64_t)(uintptr_t)w->p->addrs[root.target_plus1 - 1u]);
  }
}

static void commit(GRHEAP_Heap * heap, GRHEAP_Pending * p) {
  RootWrite w = {heap, p, 0};
  GRCORE_RootVisitor visitor = {&w, write_slot, NULL};
  (void)grheap_roots_enumerate(heap, &visitor);
}

static void abandon(GRHEAP_Heap * heap, GRHEAP_Pending * p) {
  remove_objects(heap, p->addrs, p->count);
  if (p->ids && p->merge) {
    grheap_ids_truncate(heap, p->ids_before, p->next_id_before);
  } else if (p->ids) {
    grheap_ids_unadopt(heap);
  }
  grheap_tables_return(heap);
}

GRHEAP_Result grheap_image_instantiate(GRHEAP_Heap * heap,
    const GRHEAP_Image * image, const GRHEAP_RestoreEnv * env) {
  View v;
  if (image == NULL || heap == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  if (!grheap_usable(heap) || heap->busy != 0) {
    return GRHEAP_ERR_INVALID; /* not this caller's heap to record on */
  }
  BindFail fail = {NULL, NULL, NULL, NULL, 0};
  image_fail(heap, GRHEAP_OK, NULL, NULL, NULL);
  GRHEAP_Result r = view_open(&v, image->bytes, image->size, &fail.reason);
  if (r != GRHEAP_OK) {
    image_fail(heap, r, NULL, NULL, fail.reason);
    return r;
  }
  GRHEAP_Pending * pending = NULL;
  r = apply(heap, &v, env, NULL, RESTORE_WHOLE, &pending, &fail);
  if (r != GRHEAP_OK) {
    image_fail(heap, r, fail.type, fail.name, fail.reason);
    return r;
  }
  r = prepare(heap, pending);
  if (r != GRHEAP_OK) {
    abandon(heap, pending);
    pending_destroy(heap, pending);
    image_fail(heap, r, NULL, NULL, "root sources that report other slots than at the take");
    return r;
  }
  commit(heap, pending);
  grheap_tables_keep(heap);
  pending_destroy(heap, pending);
  return GRHEAP_OK;
}

GRHEAP_Result grheap_image_instantiate_subgraph(GRHEAP_Heap * heap,
    const GRHEAP_Image * image, const GRHEAP_RestoreEnv * env,
    GRHEAP_ExternalResolver resolve_external, void ** out_roots, size_t nroots) {
  View v;
  if (image == NULL || heap == NULL || out_roots == NULL) {
    return GRHEAP_ERR_INVALID;
  }
  if (!grheap_usable(heap) || heap->busy != 0) {
    return GRHEAP_ERR_INVALID;
  }
  BindFail fail = {NULL, NULL, NULL, NULL, 0};
  image_fail(heap, GRHEAP_OK, NULL, NULL, NULL);
  GRHEAP_Result r = view_open(&v, image->bytes, image->size, &fail.reason);
  if (r != GRHEAP_OK) {
    image_fail(heap, r, NULL, NULL, fail.reason);
    return r;
  }
  if ((v.h.flags & FLAG_SUBGRAPH) != 0 && nroots != v.h.nroots) {
    image_fail(heap, GRHEAP_ERR_INVALID, NULL, NULL,
        "a root count other than the image's");
    return GRHEAP_ERR_INVALID;
  }
  GRHEAP_Pending * pending = NULL;
  r = apply(heap, &v, env, resolve_external, RESTORE_MERGE, &pending, &fail);
  if (r != GRHEAP_OK) {
    image_fail(heap, r, fail.type, fail.name, fail.reason);
    if (fail.external != NULL) {
      image_fail_external(heap, fail.external, fail.external_length);
    }
    return r;
  }
  for (size_t i = 0; i < nroots; i++) {
    out_roots[i] = pending->addrs[view_root(&v, i).target_plus1 - 1u];
  }
  grheap_tables_keep(heap);
  pending_destroy(heap, pending);
  return GRHEAP_OK;
}

/* ---- the heap key's hooks ---------------------------------------------------- */

GRCORE_Result grheap_key_snapshot(
    GRCORE_Context * context, void * value, GRCORE_SnapshotWriter * writer) {
  (void)context;
  GRHEAP_Image * image;
  GRHEAP_Heap * heap = value;
  GRHEAP_Result r = grheap_image_take(
      heap, grcore_snapshot_writer_allocator(writer), &image);
  if (r != GRHEAP_OK) {
    if (heap->image_failure.reason != NULL) {
      grcore_snapshot_writer_refuse(writer, heap->image_failure.reason);
    }
    return (GRCORE_Result)r;
  }
  GRCORE_Result w = grcore_snapshot_writer_write(writer, image->bytes, image->size);
  grheap_image_release(image);
  return w;
}

static GRCORE_Result open_blob(
    GRCORE_SnapshotReader * reader, View * v, const char ** reason) {
  const void * bytes;
  size_t n = grcore_snapshot_reader_remaining(reader);
  GRCORE_Result r = grcore_snapshot_reader_view(reader, n, &bytes);
  if (r != GRCORE_OK) {
    return r;
  }
  return (GRCORE_Result)view_open(v, bytes, n, reason);
}

GRCORE_Result grheap_key_restore(GRCORE_Context * context, void * value,
    GRCORE_SnapshotReader * reader, void * env, GRCORE_RestoreMode mode) {
  (void)context;
  GRHEAP_Heap * heap = value;
  View v;
  BindFail fail = {NULL, NULL, NULL, NULL, 0};
  image_fail(heap, GRHEAP_OK, NULL, NULL, NULL);
  GRHEAP_Result r = (GRHEAP_Result)open_blob(reader, &v, &fail.reason);
  if (r == GRHEAP_OK && mode == GRCORE_RESTORE_CHECK) {
    const GRHEAP_Type ** types = NULL;
    void ** externals = NULL;
    r = validate(heap, &v, env, NULL, RESTORE_KEY, &types, &externals, &fail);
    if (r == GRHEAP_OK) {
      heap->allocator->free_fn(heap->allocator->ctx, (void *)types);
      heap->allocator->free_fn(heap->allocator->ctx, externals);
    }
  } else if (r == GRHEAP_OK) {
    GRHEAP_Pending * pending = NULL;
    r = apply(heap, &v, env, NULL, RESTORE_KEY, &pending, &fail);
    if (r == GRHEAP_OK) {
      heap->pending = pending;
    }
  }
  if (r != GRHEAP_OK) {
    image_fail(heap, r, fail.type, fail.name, fail.reason);
    if (fail.reason != NULL) {
      grcore_snapshot_reader_fail(reader, fail.reason);
    }
  }
  return (GRCORE_Result)r;
}

GRCORE_Result grheap_key_settle(GRCORE_Context * context, void * value,
    void * env, GRCORE_SettleMode mode) {
  (void)context;
  (void)env;
  GRHEAP_Heap * heap = value;
  GRHEAP_Pending * p = heap->pending;
  if (p == NULL) {
    return mode == GRCORE_SETTLE_PREPARE ? GRCORE_ERR_INTERNAL : GRCORE_OK;
  }
  switch (mode) {
    case GRCORE_SETTLE_PREPARE:
      return (GRCORE_Result)prepare(heap, p);
    case GRCORE_SETTLE_COMMIT:
      commit(heap, p);
      break;
    case GRCORE_SETTLE_ABANDON:
      abandon(heap, p);
      break;
  }
  grheap_pending_free(heap);
  return GRCORE_OK;
}
