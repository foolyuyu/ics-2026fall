/*
 * Malloc Lab
 *
 * Ordinary aligned payloads follow a four-byte size/status header. Allocated
 * blocks have no footer. Free blocks repeat their size at the end so a free
 * predecessor can be found in constant time. Two header bits describe this
 * block and its predecessor. A third bit identifies a free run or a live slab.
 * The allocated end sentinel has zero size.
 *
 * Interior free blocks hold two 32-bit links, stored as offsets from the
 * full-width heap base. Size-segregated list heads live at the start of the
 * heap. A bit mask identifies nonempty lists. The trailing free block is
 * kept separately: it can satisfy a request by advancing its start, or grow
 * through mem_sbrk. Each exact size class may reserve an interior span for
 * a batch of small requests. Grouping like-sized objects reduces the number of
 * small live blocks that can pin much larger holes. Freeing still coalesces
 * both physical neighbors, including reserved spans.
 *
 * When many 8- or 16-byte slots are needed, a slab shares one descriptor
 * and a bitmap across its slots. Partial slabs are linked by slot size. A
 * heap-resident address index identifies their backing blocks on free and
 * realloc. Releasing the last slot returns the whole slab to the free lists.
 */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mm.h"
#include "memlib.h"

#ifdef DRIVER
#define malloc mm_malloc
#define free mm_free
#define realloc mm_realloc
#define calloc mm_calloc
#endif

typedef uint32_t word;
typedef unsigned char byte;
enum { SLAB_BYTES = 1024, SLAB_CLASSES = 2, HASH_BINS = 64 };
enum { USED = 1, PREV_USED = 2, RESERVED = 4, ALIGN = 8, MIN_BLOCK = 16,
       BINS = 60, POOLS = 31,
       PREFIX = ((BINS + POOLS + SLAB_CLASSES + 1) / 2 * 2) * sizeof(word) + 8,
       MIN_GROW = 512, MAX_GROW = 16384 };

static byte *base;
static byte *tail;
static uint64_t occupied;
typedef struct {
    word hash_next, prev, next;
    uint8_t stride, used;
    uint16_t checked;
    uint64_t available[2];
} slab;
typedef struct {
    word bucket[HASH_BINS], partial[SLAB_CLASSES];
} slab_index;
static slab_index *slabs;
static word slab_count;

/* Counts of ordinary blocks gauge the current live demand in each class. */
static word *regular_count(void)
{
    return (word *)base + BINS + POOLS;
}

/* Return the word immediately before the payload. */
static inline word *header(byte *p) { return (word *)p - 1; }

/* Extract the block size without any status flags. */
static inline word block_size(byte *p) { return *header(p) & ~(word)7; }

/* Access the bin-head table at the start of the simulated heap. */
static inline word *heads(void) { return (word *)base; }

/* The second heap table records one partially consumed run per exact class. */
static inline word *pools(void) { return heads() + BINS; }

/* Access the successor offset in a free payload. */
static inline word *forward(byte *p) { return (word *)p; }

/* Access the predecessor offset in a free payload. */
static inline word *backward(byte *p) { return (word *)p + 1; }

/* Store a relative offset; zero is reserved for a missing link. */
static inline word offset(byte *p) { return (word)(p - base); }

/* Exact bins cover small blocks; larger bins split each power-of-two range. */
static inline unsigned bin_for(word n)
{
    if (n <= 256)
        return n / ALIGN - 2;
    unsigned power = 31u - (unsigned)__builtin_clz(n);
    unsigned index = 31 + 2 * (power - 8) + ((n >> (power - 1)) & 1);
    return index < BINS ? index : BINS - 1;
}

/* Insert an interior free block at the head of its size class. */
static void insert(byte *p, word n)
{
    unsigned bin = bin_for(n);
    word first = heads()[bin];
    *forward(p) = first;
    *backward(p) = 0;
    if (first)
        *backward(base + first) = offset(p);
    heads()[bin] = offset(p);
    occupied |= UINT64_C(1) << bin;
}

/* Detach a free neighbor before its size or address changes. */
static void detach(byte *p)
{
    if (*header(p) & RESERVED) {
        pools()[*forward(p)] = 0;
        return;
    }
    if (p == tail) {
        tail = NULL;
        return;
    }
    word prev = *backward(p), next = *forward(p);
    if (next)
        *backward(base + next) = prev;
    if (prev) {
        *forward(base + prev) = next;
    } else {
        unsigned bin = bin_for(block_size(p));
        heads()[bin] = next;
        if (!next)
            occupied &= ~(UINT64_C(1) << bin);
    }
}

/* Publish one fully coalesced free block and update its successor. */
static void publish(byte *p, word n)
{
    byte *after = p + n;
    *header(p) = n | PREV_USED;
    header(after)[-1] = n;
    *header(after) &= ~PREV_USED;
    if (block_size(after))
        insert(p, n);
    else
        tail = p;
}

/* Fold both free neighbors into a newly available span. */
static void release(byte *p, word n)
{
    byte *after = p + n;
    if (!(*header(after) & USED)) {
        n += block_size(after);
        detach(after);
    }
    if (!(*header(p) & PREV_USED)) {
        word before = header(p)[-1];
        p -= before;
        detach(p);
        n += before;
    }
    publish(p, n);
}

/* Convert a payload request to a representable aligned block size. */
static inline word required(size_t size)
{
    if (!size || size > UINT32_MAX - sizeof(word) - (ALIGN - 1))
        return 0;
    word n = ((word)size + sizeof(word) + ALIGN - 1) & ~(word)(ALIGN - 1);
    return n < MIN_BLOCK ? MIN_BLOCK : n;
}

/* Allocate the front of a detached span whose neighbors are in use. */
static void place(byte *p, word span, word need, word prev_flag)
{
    if (span - need >= MIN_BLOCK) {
        *header(p) = need | USED | prev_flag;
        publish(p + need, span - need);
    } else {
        *header(p) = span | USED | prev_flag;
        *header(p + span) |= PREV_USED;
    }
}

/* Reserve more space at the end, retrying with the exact deficit if needed. */
static byte *grow(word deficit)
{
    size_t heap_size = mem_heapsize();
    if (deficit > INT_MAX || deficit > UINT32_MAX - heap_size)
        return NULL;
    size_t reserve = (heap_size / 64) & ~(size_t)(ALIGN - 1);
    if (reserve < MIN_GROW)
        reserve = MIN_GROW;
    if (reserve > MAX_GROW)
        reserve = MAX_GROW;
    word extra = deficit < reserve ? (word)reserve : deficit;
    if (extra > UINT32_MAX - heap_size)
        extra = deficit;
    byte *p = mem_sbrk((int)extra);
    if (p == (void *)-1 && extra != deficit) {
        extra = deficit;
        p = mem_sbrk((int)extra);
    }
    if (p == (void *)-1)
        return NULL;
    *header(p + extra) = USED;
    return p + extra;
}

/* Start with empty bins, an allocated prologue word, and an end sentinel. */
int mm_init(void)
{
    base = NULL;
    tail = NULL;
    occupied = 0;
    slabs = NULL;
    slab_count = 0;
    byte *p = mem_sbrk(PREFIX);
    if (p == (void *)-1)
        return -1;
    base = p;
    memset(base, 0, PREFIX - 2 * sizeof(word));
    header(base + PREFIX)[-1] = USED;
    *header(base + PREFIX) = USED | PREV_USED;
    return 0;
}

/* Find a fit in the request's class, then try the next nonempty class. */
static byte *find_fit(word need)
{
    unsigned bin = bin_for(need);
    uint64_t candidates = occupied & (~UINT64_C(0) << bin);
    while (candidates) {
        unsigned i = (unsigned)__builtin_ctzll(candidates);
        word link = heads()[i];
        if (i <= bin_for(256))
            return base + link;
        byte *best = NULL;
        word smallest = UINT32_MAX;
        unsigned fits = 0;
        while (link) {
            byte *p = base + link;
            word n = block_size(p);
            if (n >= need) {
                if (n == need)
                    return p;
                if (n < smallest) {
                    best = p;
                    smallest = n;
                }
                if (++fits == 8)
                    break;
            }
            link = *forward(p);
        }
        if (best)
            return best;
        candidates &= candidates - 1;
    }
    return NULL;
}

/* Carve from the high end of the small-object pool to keep its start fixed. */
static byte *from_pool(byte *p, word need)
{
    word n = block_size(p);
    if (n - need < MIN_BLOCK) {
        pools()[*forward(p)] = 0;
        place(p, n, need, PREV_USED);
        return p;
    }
    word rest = n - need;
    byte *result = p + rest;
    *header(p) = rest | PREV_USED | RESERVED;
    header(result)[-1] = rest;
    *header(result) = need | USED;
    *header(p + n) |= PREV_USED;
    if (rest < need) {
        pools()[*forward(p)] = 0;
        *header(p) &= ~RESERVED;
        insert(p, rest);
    }
    return result;
}

/* Limit each run to one page and a small fraction of the current heap. */
static word batch_size(unsigned bin, word need)
{
    size_t heap_size = mem_heapsize();
    if (bin >= POOLS || heap_size < 8192)
        return need;
    word budget = (word)(heap_size / 256);
    if (budget > 4096)
        budget = 4096;
    return budget / need >= 2 ? budget / need * need : need;
}

/* If growth fails, allow any sufficiently large reserved run to be reused. */
static byte *reclaim_pool(word need)
{
    for (unsigned i = 0; i < POOLS; ++i) {
        if (!pools()[i])
            continue;
        byte *p = base + pools()[i];
        word capacity = block_size(p);
        if (capacity >= need) {
            detach(p);
            place(p, capacity, need, PREV_USED);
            return p;
        }
    }
    return NULL;
}

/* Reuse interior blocks first, then split or grow the trailing free space. */
static void *allocate_block(size_t size)
{
    word need = required(size);
    if (!need)
        return NULL;
    unsigned bin = bin_for(need);
    if (bin < POOLS) {
        word first = heads()[bin];
        if (first) {
            byte *p = base + first;
            detach(p);
            place(p, need, need, PREV_USED);
            return p;
        }
        if (pools()[bin])
            return from_pool(base + pools()[bin], need);
    }
    byte *p = find_fit(need);
    word span;
    if (p) {
        span = block_size(p);
        detach(p);
    } else {
        p = tail;
        span = p ? block_size(p) : 0;
        word batch = batch_size(bin, need);
        if (span < need) {
            if (!p)
                p = base + mem_heapsize();
            byte *end = grow(batch - span);
            if (!end && batch != need)
                end = grow(need - span);
            if (end)
                span = (word)(end - p);
            else
                return reclaim_pool(need);
        }
        tail = NULL;
        if (batch > span)
            batch = span / need * need;
        if (batch >= 2 * (size_t)need) {
            if (span - batch < MIN_BLOCK)
                batch = span;
            *header(p) = batch | PREV_USED | RESERVED;
            *forward(p) = bin;
            if (span > batch)
                publish(p + batch, span - batch);
            pools()[bin] = offset(p);
            return from_pool(p, need);
        }
    }
    place(p, span, need, PREV_USED);
    return p;
}

/* Hash the page containing the start of a slab. An unaligned slab can
 * occupy at most two pages of SLAB_BYTES, so lookup examines two buckets. */
static inline unsigned slab_hash(word page)
{
    return page % HASH_BINS;
}

/* Locate the slab that owns an address, using only known backing blocks. */
static slab *owner(byte *ptr)
{
    if (!slab_count)
        return NULL;
    word off = offset(ptr);
    word page = off / SLAB_BYTES;
    for (unsigned i = 0; i < 2; ++i) {
        word link = slabs->bucket[slab_hash(page - i)];
        while (link) {
            slab *s = (slab *)(base + link);
            if (off >= link && off - link < SLAB_BYTES - sizeof(word))
                return s;
            link = s->hash_next;
        }
    }
    return NULL;
}

/* Round the slab descriptor up to the public payload alignment. */
static inline word slots_start(void)
{
    return (sizeof(slab) + ALIGN - 1) & ~(word)(ALIGN - 1);
}

/* Find how many complete slots fit without crossing the next block header. */
static inline unsigned capacity(slab *s)
{
    return (SLAB_BYTES - sizeof(word) - slots_start()) / s->stride;
}

/* Link a nonfull slab at the front of its stride's partial list. */
static void add_partial(slab *s)
{
    unsigned i = s->stride / ALIGN - 1;
    s->prev = 0;
    s->next = slabs->partial[i];
    if (s->next)
        ((slab *)(base + s->next))->prev = offset((byte *)s);
    slabs->partial[i] = offset((byte *)s);
}

/* Unlink a slab that has become either full or empty. */
static void drop_partial(slab *s)
{
    if (s->prev)
        ((slab *)(base + s->prev))->next = s->next;
    else
        slabs->partial[s->stride / ALIGN - 1] = s->next;
    if (s->next)
        ((slab *)(base + s->next))->prev = s->prev;
    s->next = s->prev = 0;
}

/* Form a mask for up to 64 slots without shifting by the word width. */
static uint64_t low_bits(unsigned count)
{
    return count >= 64 ? UINT64_MAX : (UINT64_C(1) << count) - 1;
}

/* Clear one available bit and return the corresponding aligned slot. */
static byte *take_slot(slab *s)
{
    unsigned half = s->available[0] ? 0 : 1;
    uint64_t bits = s->available[half];
    unsigned index = 64 * half + (unsigned)__builtin_ctzll(bits);
    s->available[half] = bits & (bits - 1);
    byte *p = (byte *)s + slots_start() + index * s->stride;
    if (++s->used == capacity(s))
        drop_partial(s);
    return p;
}

/* Update the population estimate when an ordinary block changes size. */
static inline void count_regular(word n, int change)
{
    if (n <= ALIGN * (SLAB_CLASSES + 1))
        regular_count()[bin_for(n)] += change;
}

/* Track ordinary small blocks by their physical size on allocation. */
static void *regular(size_t size)
{
    byte *p = allocate_block(size);
    if (p)
        count_regular(block_size(p), 1);
    return p;
}

/* Use a shared descriptor only after repeated demand for a small size. */
static void *allocate(size_t size)
{
    if (!size || size > ALIGN * SLAB_CLASSES)
        return regular(size);
    unsigned i = (unsigned)(size - 1) / ALIGN;
    if (slabs && slabs->partial[i])
        return take_slot((slab *)(base + slabs->partial[i]));
    unsigned bin = bin_for(required(size));
    if (heads()[bin] || regular_count()[bin] < 2 * SLAB_BYTES / ((i + 1) * ALIGN))
        return regular(size);
    if (!slabs) {
        slabs = allocate_block(sizeof(*slabs));
        if (!slabs)
            return regular(size);
        memset(slabs, 0, sizeof(*slabs));
    }
    slab *s = allocate_block(SLAB_BYTES - sizeof(word));
    if (!s)
        return regular(size);
    s->stride = (i + 1) * ALIGN;
    s->used = 0;
    s->checked = 0;
    *header((byte *)s) |= RESERVED;
    unsigned count = capacity(s);
    s->available[0] = low_bits(count);
    s->available[1] = low_bits(count > 64 ? count - 64 : 0);
    unsigned h = slab_hash(offset((byte *)s) / SLAB_BYTES);
    s->hash_next = slabs->bucket[h];
    slabs->bucket[h] = offset((byte *)s);
    ++slab_count;
    add_partial(s);
    return take_slot(s);
}

/* Recycle a slot, returning the backing block when its last object dies. */
static void return_slot(slab *s, byte *p)
{
    if (s->used == capacity(s))
        add_partial(s);
    if (--s->used) {
        unsigned index = (unsigned)(p - (byte *)s - slots_start()) / s->stride;
        s->available[index / 64] |= UINT64_C(1) << (index % 64);
        return;
    }
    drop_partial(s);
    word off = offset((byte *)s);
    word *entry = &slabs->bucket[slab_hash(off / SLAB_BYTES)];
    while (*entry != off)
        entry = &((slab *)(base + *entry))->hash_next;
    *entry = s->hash_next;
    --slab_count;
    release((byte *)s, block_size((byte *)s));
}

/* Allocate an eight-byte-aligned payload. */
void *malloc(size_t size)
{
    return allocate(size);
}

/* Return a live block to the heap and coalesce it immediately. */
void free(void *ptr)
{
    if (!ptr)
        return;
    slab *s = owner(ptr);
    if (s)
        return_slot(s, ptr);
    else {
        word n = block_size(ptr);
        count_regular(n, -1);
        release(ptr, n);
    }
}

/* Resize in place if possible; otherwise copy before releasing the old block. */
void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (!size) {
        free(ptr);
        return NULL;
    }
    word need = required(size);
    if (!need)
        return NULL;
    byte *p = ptr;
    slab *s = owner(p);
    if (s) {
        if (size <= s->stride)
            return p;
        byte *newp = allocate(size);
        if (newp) {
            memcpy(newp, p, s->stride);
            return_slot(s, p);
        }
        return newp;
    }
    word old = block_size(p), prev_flag = *header(p) & PREV_USED;
    if (need <= old) {
        if (old - need >= MIN_BLOCK) {
            count_regular(old, -1);
            count_regular(need, 1);
            *header(p) = need | prev_flag | USED;
            *header(p + need) = PREV_USED;
            release(p + need, old - need);
        }
        return p;
    }
    byte *after = p + old;
    word available = old;
    if (!(*header(after) & USED))
        available += block_size(after);
    if (available < need && (after == tail || !block_size(after))) {
        byte *end = grow(need - available);
        if (end)
            available = (word)(end - p);
    }
    if (available >= need) {
        if (!(*header(after) & USED) && block_size(after))
            detach(after);
        place(p, available, need, prev_flag);
        count_regular(old, -1);
        count_regular(block_size(p), 1);
        return p;
    }
    /* Reuse a free predecessor before requesting a separate allocation.
     * Moving toward a lower address can overlap the original payload. */
    if (!prev_flag) {
        word before = header(p)[-1];
        if (before + available >= need) {
            byte *start = p - before;
            detach(start);
            if (available > old)
                detach(after);
            memmove(start, p, old - sizeof(word));
            place(start, before + available, need, PREV_USED);
            count_regular(old, -1);
            count_regular(block_size(start), 1);
            return start;
        }
    }
    byte *replacement = malloc(size);
    if (replacement) {
        memcpy(replacement, p, old - sizeof(word));
        free(p);
    }
    return replacement;
}

/* Check the multiplication before allocating and clearing the full array. */
void *calloc(size_t count, size_t size)
{
    if (!size || count > SIZE_MAX / size)
        return NULL;
    size_t total = count * size;
    void *p = allocate(total);
    if (p)
        memset(p, 0, total);
    return p;
}

/* Report the first failed invariant with its caller and heap offset. */
static void invalid(int line, size_t at, const char *why)
{
    fprintf(stderr, "mm_checkheap(%d), offset %zu: %s\n", line, at, why);
    exit(EXIT_FAILURE);
}

/* Bounds-check an index entry before reading its descriptor. */
static slab *checked_slab(word off, size_t end, int line)
{
    if (off < PREFIX || off % ALIGN || off > end || sizeof(slab) > end - off)
        invalid(line, off, "slab link outside heap");
    slab *s = (slab *)(base + off);
    if ((*header((byte *)s) & (USED | RESERVED)) != (USED | RESERVED))
        invalid(line, off, "index entry is not a slab");
    return s;
}

/* Consume the physical marks once in the address index and once for each
 * nonfull slab in its size-class list. Repeated links fail before cycling. */
static void check_slab_lists(size_t end, int line)
{
    if (!slabs)
        return;
    word count = 0;
    for (unsigned i = 0; i < HASH_BINS; ++i) {
        for (word off = slabs->bucket[i]; off; ) {
            slab *s = checked_slab(off, end, line);
            if (s->checked != 1 || slab_hash(off / SLAB_BYTES) != i ||
                ++count > slab_count)
                invalid(line, off, "invalid or duplicate slab in address index");
            s->checked = 2;
            off = s->hash_next;
        }
    }
    if (count != slab_count)
        invalid(line, 0, "missing slab in address index");
    for (unsigned i = 0; i < SLAB_CLASSES; ++i) {
        word prev = 0;
        for (word off = slabs->partial[i]; off; ) {
            slab *s = checked_slab(off, end, line);
            if (s->checked != 2 || !(s->available[0] | s->available[1]) || s->prev != prev ||
                s->stride != (i + 1) * ALIGN)
                invalid(line, off, "broken or duplicate partial slab link");
            s->checked = 3;
            prev = off;
            off = s->next;
        }
    }
}

/* Validate physical blocks before trusting any list links. Temporarily mark
 * each ordinary free header using the reserved bit, then consume its mark. A final
 * physical pass catches missing blocks even if an interior address is forged. */
void mm_checkheap(int line)
{
    size_t end = mem_heapsize(), free_count = 0;
    if (base != mem_heap_lo() || !base || end < PREFIX || end % ALIGN ||
        (uintptr_t)(base + PREFIX) % ALIGN ||
        base + end - 1 != (byte *)mem_heap_hi())
        invalid(line, 0, "heap bounds or base alignment");
    if (header(base + PREFIX)[-1] != USED)
        invalid(line, PREFIX, "bad prologue");
    word prev_flag = PREV_USED;
    byte *expected_tail = NULL;
    uint64_t pool_mask = 0;
    word counts[SLAB_CLASSES] = {0};
    word physical_slabs = 0;
    int found_index = 0;
    for (size_t off = PREFIX; ; ) {
        byte *p = base + off;
        word h = *header(p), n = block_size(p);
        if ((h & PREV_USED) != prev_flag)
            invalid(line, off, "header flags disagree with predecessor");
        if (off == end) {
            if (h != (USED | prev_flag))
                invalid(line, off, "bad epilogue");
            break;
        }
        if (n < MIN_BLOCK || n > end - off || (uintptr_t)p % ALIGN)
            invalid(line, off, "invalid size, extent or alignment");
        if ((void *)p == (void *)slabs) {
            if (!(h & USED) || (h & RESERVED) || n < sizeof(*slabs) + sizeof(word))
                invalid(line, off, "invalid slab index block");
            found_index = 1;
        }
        if ((h & (RESERVED | USED)) == (RESERVED | USED)) {
            if (n < sizeof(slab) + sizeof(word))
                invalid(line, off, "truncated slab descriptor");
            slab *s = (slab *)p;
            if (s->stride != ALIGN && s->stride != 2 * ALIGN)
                invalid(line, off, "unsupported slab stride");
            if (n < SLAB_BYTES || n - SLAB_BYTES >= MIN_BLOCK ||
                !s->used || s->checked || s->used + (unsigned)(__builtin_popcountll(s->available[0]) + __builtin_popcountll(s->available[1])) != capacity(s))
                invalid(line, off, "invalid slab extent, bitmap or live count");
            unsigned cap = capacity(s);
            if ((s->available[0] & ~low_bits(cap)) ||
                (s->available[1] & ~low_bits(cap > 64 ? cap - 64 : 0)))
                invalid(line, off, "slot bits outside backing block");
            if (!(s->available[0] | s->available[1]) && (s->prev || s->next))
                invalid(line, off, "full slab has partial-list links");
            s->checked = 1;
            ++physical_slabs;
        } else if (h & USED) {
            if (n <= ALIGN * (SLAB_CLASSES + 1))
                ++counts[bin_for(n)];
        } else {
            if (!prev_flag || header(p + n)[-1] != n)
                invalid(line, off, "uncoalesced neighbors or bad footer");
            if (off + n == end) {
                if (h & RESERVED)
                    invalid(line, off, "tail marked as a pool");
                expected_tail = p;
            } else if (h & RESERVED) {
                word i = *forward(p);
                if (i >= POOLS || pools()[i] != off || n < (i + 2) * ALIGN ||
                    n > 4096 + MIN_BLOCK)
                    invalid(line, off, "invalid reserved run");
                pool_mask |= UINT64_C(1) << i;
            } else {
                *header(p) |= RESERVED;
                ++free_count;
            }
        }
        prev_flag = h & USED ? PREV_USED : 0;
        off += n;
    }
    for (unsigned i = 0; i < POOLS; ++i)
        if (!!pools()[i] != (int)((pool_mask >> i) & 1))
            invalid(line, 0, "stale pool table entry");
    if (!!slabs != found_index || physical_slabs != slab_count)
        invalid(line, 0, "unaccounted slab or index");
    for (unsigned i = 0; i < SLAB_CLASSES; ++i)
        if (counts[i] != regular_count()[i])
            invalid(line, 0, "incorrect small-block population");
    check_slab_lists(end, line);
    if (tail != expected_tail)
        invalid(line, end, "incorrect trailing block");
    uint64_t mask = 0;
    for (unsigned bin = 0; bin < BINS; ++bin) {
        word prev = 0, link = heads()[bin];
        if (link)
            mask |= UINT64_C(1) << bin;
        while (link) {
            if (link < PREFIX || link > end - MIN_BLOCK || link % ALIGN)
                invalid(line, link, "invalid free-list offset");
            byte *p = base + link;
            if (!free_count || (*header(p) & (USED | RESERVED)) != RESERVED ||
                bin_for(block_size(p)) != bin || *backward(p) != prev)
                invalid(line, link, "duplicate, wrong bin or broken link");
            *header(p) &= ~RESERVED;
            --free_count;
            prev = link;
            link = *forward(p);
        }
    }
    if (free_count || occupied != mask)
        invalid(line, 0, "list count or nonempty bin mask mismatch");
    for (size_t off = PREFIX; off < end; off += block_size(base + off))
        if ((*header(base + off) & (USED | RESERVED)) == (USED | RESERVED)) {
            slab *s = (slab *)(base + off);
            if (s->checked != ((s->available[0] | s->available[1]) ? 3 : 2))
                invalid(line, off, "slab missing from an index");
            s->checked = 0;
        } else if (*header(base + off) & RESERVED) {
            word i = *forward(base + off);
            if (i >= POOLS || pools()[i] != off)
                invalid(line, off, "free block missing from lists");
        }
}
