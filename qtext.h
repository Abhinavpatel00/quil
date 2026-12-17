/* qtext.h -- QText: locality-aware chunked gap buffer for Quill.
 *
 * Why this exists
 * ---------------
 * A flat gap buffer is optimal for sequential typing but O(n) for a distant
 * cursor jump and terrible for multi-cursor edits (each cursor moves the one
 * gap across the file). A contiguous-chunk rope/piece table is O(log n) for
 * jumps but memmoves a whole chunk on every keystroke. QText keeps a gap in
 * EVERY fixed-size chunk, so:
 *
 *   - sequential typing/backspace at the cursor moves ZERO bytes;
 *   - a jump inside a chunk moves at most one 16 KiB chunk;
 *   - a jump across chunks is a Fenwick descent, no text moved;
 *   - a multi-cursor transaction rewrites each affected chunk once and
 *     updates the index once.
 *
 * The second half of the design is the line index. The original mu_quill
 * invalidated a chunk's line-start array on every edit, so the next cursor
 * lookup re-scanned up to 16 KiB per keystroke. QText maintains each chunk's
 * line-start array INCREMENTALLY on insert/erase/split/merge (shifting only
 * the tail of the small u16 array), and only falls back to a SIMD scan when a
 * chunk has never been indexed. That removes the dominant cost of local and
 * multi-cursor edits.
 *
 * Prefixes are a Fenwick tree over chunks (bytes and line starts), giving
 * O(log nch) point updates and O(log nch) byte/line lookup with a tiny,
 * cache-friendly index. The hot sequential-edit cursor cache bypasses even
 * that.
 *
 * API names stay mu_quill_* so existing callers/tests keep working; the
 * implementation is a new data structure, not the old header.
 */
#ifndef QTEXT_H
#define QTEXT_H

#include "third_party/mu_lib/mu/mu_common.h"
#include "third_party/mu_lib/mu/mu_vm.h"
#include "third_party/mu_lib/mu/mu_vm_arena.h"

#if defined(__AVX512F__) || defined(__AVX512BW__) || defined(__AVX2__)
#  include <immintrin.h>
#endif

#ifndef QTEXT_CHUNK
#define QTEXT_CHUNK 16384u
#endif
#define MU_QUILL_CHUNK QTEXT_CHUNK

typedef struct mu_quill_line
{
    uint32_t offset;
    uint32_t len;
} mu_quill_line;

typedef struct mu_quill_cursor
{
    uint32_t offset;
    uint32_t line;
    uint32_t col;
} mu_quill_cursor;

typedef struct mu_quill_chunk
{
    uint32_t  slot;
    uint32_t  nbytes;
    uint32_t  gap;
    uint32_t  nl;
    uint16_t* starts;
    uint32_t  nstarts;
    uint32_t  scap;
    uint8_t   starts_valid;
} mu_quill_chunk;

typedef struct mu_quill
{
    mu_vm_arena     arena;
    uint8_t*        fb_base;
    size_t          fb_size;
    uint32_t        slot_next;
    uint32_t        free_slot;

    mu_quill_chunk* ch;
    uint32_t        nch;
    uint32_t        ch_cap;

    /* Fenwick trees over chunks: bytes and owned line starts. */
    uint32_t*       bit_b;
    uint32_t*       bit_l;
    uint32_t        bit_cap;

    uint32_t        text_len;
    uint32_t        nlines;

    /* Hot sequential-edit cursor cache. */
    uint32_t        cur_ch;
    uint32_t        cur_base;
    uint32_t        cur_abs;
} mu_quill;

typedef struct mu_quill_edit
{
    uint32_t    off;
    uint32_t    del_len;
    const char* ins;
    uint32_t    ins_len;
} mu_quill_edit;

typedef struct mu_quill_scan
{
    uint32_t chunk;
    uint32_t pos;
    uint32_t base;
} mu_quill_scan;

/* ==========================================================================
 * Storage and small SIMD helpers
 * ========================================================================== */

MU_INLINE uint8_t* qt_base(const mu_quill* q)
{
    return q->arena.region.base ? q->arena.region.base : q->fb_base;
}

MU_INLINE uint8_t* qt_buf(const mu_quill* q, const mu_quill_chunk* c)
{
    return qt_base(q) + (size_t)c->slot * QTEXT_CHUNK;
}

MU_INLINE uint32_t qt_alloc_slot(mu_quill* q)
{
    if (q->free_slot != UINT32_MAX)
    {
        const uint32_t s = q->free_slot;
        q->free_slot = *(uint32_t*)(qt_base(q) + (size_t)s * QTEXT_CHUNK);
        return s;
    }
    {
        const size_t byte = (size_t)q->slot_next * QTEXT_CHUNK;
        if (q->arena.region.base)
        {
            if (byte + QTEXT_CHUNK > q->arena.region.reserved)
                return UINT32_MAX;
            if (byte + QTEXT_CHUNK > q->arena.region.committed)
            {
                size_t want = MU_ALIGN_UP(byte + QTEXT_CHUNK, q->arena.chunk);
                if (want > q->arena.region.reserved)
                    want = q->arena.region.reserved;
                if (!mu_vm_commit(&q->arena.region, want))
                    return UINT32_MAX;
            }
        }
        else if (byte + QTEXT_CHUNK > q->fb_size)
            return UINT32_MAX;
        q->slot_next++;
        return q->slot_next - 1u;
    }
}

MU_INLINE void qt_free_slot(mu_quill* q, uint32_t slot)
{
    *(uint32_t*)(qt_base(q) + (size_t)slot * QTEXT_CHUNK) = q->free_slot;
    q->free_slot = slot;
}

MU_INLINE uint32_t qt_count_nl(const uint8_t* d, uint32_t n)
{
    uint32_t i = 0u, k = 0u;
#if defined(__AVX512BW__)
    {
        const __m512i nl = _mm512_set1_epi8('\n');
        for (; i + 64u <= n; i += 64u)
        {
            const __m512i v = _mm512_loadu_si512((const void*)(d + i));
            k += (uint32_t)mu_popcount_u64((uint64_t)_mm512_cmpeq_epi8_mask(v, nl));
        }
    }
#elif defined(__AVX2__)
    {
        const __m256i nl = _mm256_set1_epi8('\n');
        for (; i + 32u <= n; i += 32u)
        {
            const __m256i v = _mm256_loadu_si256((const __m256i*)(d + i));
            k += (uint32_t)mu_popcount_u64((uint64_t)(uint32_t)_mm256_movemask_epi8(
                _mm256_cmpeq_epi8(v, nl)));
        }
    }
#endif
    for (; i < n; ++i)
        k += (d[i] == '\n');
    return k;
}

MU_INLINE uint32_t qt_find_nl(const uint8_t* p, uint32_t n)
{
    uint32_t i = 0u;
#if defined(__AVX512BW__)
    {
        const __m512i nl = _mm512_set1_epi8('\n');
        for (; i + 64u <= n; i += 64u)
        {
            const __m512i v = _mm512_loadu_si512((const void*)(p + i));
            const uint64_t m = (uint64_t)_mm512_cmpeq_epi8_mask(v, nl);
            if (m)
                return i + (uint32_t)mu_trailing_zeroes_u64(m);
        }
    }
#elif defined(__AVX2__)
    {
        const __m256i nl = _mm256_set1_epi8('\n');
        for (; i + 32u <= n; i += 32u)
        {
            const __m256i v = _mm256_loadu_si256((const __m256i*)(p + i));
            const uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, nl));
            if (m)
                return i + (uint32_t)mu_trailing_zeroes_u64(m);
        }
    }
#endif
    for (; i < n; ++i)
        if (p[i] == '\n')
            return i;
    return n;
}

MU_INLINE uint32_t qt_emit_nl(uint16_t* MU_RESTRICT out, uint32_t k,
                                     const uint8_t* b, uint32_t n, uint32_t logical_base)
{
    uint32_t i = 0u;
#if defined(__AVX512BW__)
    {
        const __m512i nl = _mm512_set1_epi8('\n');
        for (; i + 64u <= n; i += 64u)
        {
            const __m512i x = _mm512_loadu_si512((const void*)(b + i));
            uint64_t m = (uint64_t)_mm512_cmpeq_epi8_mask(x, nl);
            while (m)
            {
                out[k++] = (uint16_t)(logical_base + i + (uint32_t)__builtin_ctzll(m) + 1u);
                m &= m - 1u;
            }
        }
    }
#elif defined(__AVX2__)
    {
        const __m256i nl = _mm256_set1_epi8('\n');
        for (; i + 32u <= n; i += 32u)
        {
            const __m256i x = _mm256_loadu_si256((const __m256i*)(b + i));
            uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, nl));
            while (m)
            {
                out[k++] = (uint16_t)(logical_base + i + (uint32_t)__builtin_ctz(m) + 1u);
                m &= m - 1u;
            }
        }
    }
#endif
    for (; i < n; ++i)
        if (b[i] == '\n')
            out[k++] = (uint16_t)(logical_base + i + 1u);
    return k;
}

MU_INLINE void qt_copy(uint8_t* MU_RESTRICT dst, const uint8_t* MU_RESTRICT src,
                              uint32_t n)
{
#if defined(__AVX512BW__)
    if (n <= 64u)
    {
        const __mmask64 k = (n == 64u) ? (__mmask64)~(uint64_t)0
                                       : (((uint64_t)1u << n) - 1u);
        const __m512i v = _mm512_mask_loadu_epi8(_mm512_setzero_si512(), k, (const void*)src);
        _mm512_mask_storeu_epi8((void*)dst, k, v);
        return;
    }
    if (n <= 128u)
    {
        const uint32_t r = n - 64u;
        const __mmask64 k = (r == 64u) ? (__mmask64)~(uint64_t)0
                                       : (((uint64_t)1u << r) - 1u);
        _mm512_storeu_si512((void*)dst, _mm512_loadu_si512((const void*)src));
        _mm512_mask_storeu_epi8((void*)(dst + 64),
                                k, _mm512_mask_loadu_epi8(_mm512_setzero_si512(), k,
                                                          (const void*)(src + 64)));
        return;
    }
#endif
    MU_MEMCPY(dst, src, n);
}

MU_INLINE void qt_read(const mu_quill* q, const mu_quill_chunk* c,
                              uint32_t a, uint32_t n, uint8_t* MU_RESTRICT dst)
{
    const uint8_t* b = qt_buf(q, c);
    const uint32_t gl = QTEXT_CHUNK - c->nbytes;
    if (a + n <= c->gap)
    {
        qt_copy(dst, b + a, n);
        return;
    }
    if (a >= c->gap)
    {
        qt_copy(dst, b + a + gl, n);
        return;
    }
    {
        const uint32_t head = c->gap - a;
        qt_copy(dst, b + a, head);
        qt_copy(dst + head, b + c->gap + gl, n - head);
    }
}

MU_INLINE void qt_seek(mu_quill* q, mu_quill_chunk* c, uint32_t p)
{
    uint8_t* b = qt_buf(q, c);
    const uint32_t gl = QTEXT_CHUNK - c->nbytes;
    if (p < c->gap)
        MU_MEMMOVE(b + p + gl, b + p, (size_t)(c->gap - p));
    else if (p > c->gap)
        MU_MEMMOVE(b + c->gap, b + c->gap + gl, (size_t)(p - c->gap));
    c->gap = p;
}

MU_INLINE uint32_t qt_count_range_nl(const mu_quill* q, const mu_quill_chunk* c,
                                            uint32_t p, uint32_t n)
{
    const uint8_t* b = qt_buf(q, c);
    const uint32_t gl = QTEXT_CHUNK - c->nbytes;
    if (n == 0u) return 0u;
    if (p + n <= c->gap) return qt_count_nl(b + p, n);
    if (p >= c->gap) return qt_count_nl(b + p + gl, n);
    {
        const uint32_t head = c->gap - p;
        return qt_count_nl(b + p, head) + qt_count_nl(b + c->gap + gl, n - head);
    }
}

/* ==========================================================================
 * Fenwick prefix index over chunks
 * ========================================================================== */

MU_INLINE void qt_bit_add(uint32_t* bit, uint32_t n, uint32_t idx, uint32_t delta)
{
    for (idx++; idx <= n; idx += idx & (0u - idx))
        bit[idx] += delta;
}

MU_INLINE uint32_t qt_bit_sum(const uint32_t* bit, uint32_t idx)
{
    uint32_t s = 0u;
    for (; idx > 0u; idx -= idx & (0u - idx))
        s += bit[idx];
    return s;
}

/* Largest count of leading chunks whose prefix sum is <= target. */
MU_INLINE uint32_t qt_bit_find(const uint32_t* bit, uint32_t n, uint32_t target)
{
    uint32_t idx = 0u, sum = 0u, step = 1u;
    while ((step << 1) <= n) step <<= 1;
    for (; step; step >>= 1)
    {
        const uint32_t next = idx + step;
        if (next <= n && sum + bit[next] <= target)
        {
            idx = next;
            sum += bit[next];
        }
    }
    return idx;
}

static bool qt_rebuild_index(mu_quill* q)
{
    const uint32_t n = q->nch;
    uint32_t i, tb = 0u, tl = 0u;
    if (q->bit_cap < n + 1u)
    {
        uint32_t cap = q->bit_cap ? q->bit_cap : 64u;
        uint32_t* nb;
        uint32_t* nl;
        while (cap < n + 1u) cap *= 2u;
        nb = (uint32_t*)MU_REALLOC(q->bit_b, (size_t)cap * sizeof *nb);
        if (!nb) return false;
        q->bit_b = nb;
        nl = (uint32_t*)MU_REALLOC(q->bit_l, (size_t)cap * sizeof *nl);
        if (!nl) return false;
        q->bit_l = nl;
        q->bit_cap = cap;
    }
    MU_MEMSET(q->bit_b, 0, (size_t)(n + 1u) * sizeof *q->bit_b);
    MU_MEMSET(q->bit_l, 0, (size_t)(n + 1u) * sizeof *q->bit_l);
    for (i = 0u; i < n; ++i)
    {
        const uint32_t nb = q->ch[i].nbytes;
        const uint32_t nl = q->ch[i].nl + (i == 0u ? 1u : 0u);
        q->bit_b[i + 1u] = nb;
        q->bit_l[i + 1u] = nl;
        tb += nb;
        tl += nl;
    }
    for (i = 1u; i <= n; ++i)
    {
        const uint32_t j = i + (i & (0u - i));
        if (j <= n)
        {
            q->bit_b[j] += q->bit_b[i];
            q->bit_l[j] += q->bit_l[i];
        }
    }
    q->text_len = tb;
    q->nlines = tl;
    return true;
}

MU_INLINE uint32_t qt_chunk_base(const mu_quill* q, uint32_t i)
{
    return qt_bit_sum(q->bit_b, i);
}

MU_INLINE uint32_t qt_line_base(const mu_quill* q, uint32_t i)
{
    return qt_bit_sum(q->bit_l, i);
}

MU_INLINE uint32_t qt_by_byte(const mu_quill* q, uint32_t off)
{
    uint32_t i;
    if (q->nch == 0u) return UINT32_MAX;
    if (off >= q->text_len) return q->nch - 1u;
    i = qt_bit_find(q->bit_b, q->nch, off);
    if (i >= q->nch) i = q->nch - 1u;
    while (i > 0u && qt_chunk_base(q, i) > off) --i;
    while (i + 1u < q->nch &&
           qt_chunk_base(q, i) + q->ch[i].nbytes <= off) ++i;
    return i;
}

MU_INLINE uint32_t qt_by_line(const mu_quill* q, uint32_t line)
{
    uint32_t i;
    if (q->nch == 0u || line >= q->nlines) return UINT32_MAX;
    i = qt_bit_find(q->bit_l, q->nch, line);
    if (i >= q->nch) i = q->nch - 1u;
    while (i > 0u && qt_line_base(q, i) > line) --i;
    while (i + 1u < q->nch &&
           qt_line_base(q, i) + q->ch[i].nl + (i == 0u ? 1u : 0u) <= line) ++i;
    return i;
}

/* ==========================================================================
 * Incremental line-start maintenance
 * ========================================================================== */

static bool qt_starts_reserve(mu_quill_chunk* c, uint32_t need)
{
    uint32_t cap;
    uint16_t* ns;
    if (c->scap >= need) return true;
    cap = c->scap ? c->scap : 16u;
    while (cap < need) cap *= 2u;
    ns = (uint16_t*)MU_REALLOC(c->starts, (size_t)cap * sizeof *ns);
    if (!ns) return false;
    c->starts = ns;
    c->scap = cap;
    return true;
}

static bool qt_starts_build(mu_quill* q, uint32_t i)
{
    mu_quill_chunk* c = &q->ch[i];
    uint32_t need, k = 0u;
    const uint8_t* b;
    uint32_t gl, n2;
    const uint8_t* r2;
    if (c->starts_valid) return true;
    need = c->nl + (i == 0u ? 1u : 0u);
    if (!qt_starts_reserve(c, need)) return false;
    b = qt_buf(q, c);
    gl = QTEXT_CHUNK - c->nbytes;
    r2 = b + c->gap + gl;
    n2 = c->nbytes - c->gap;
    if (i == 0u) c->starts[k++] = 0u;
    k = qt_emit_nl(c->starts, k, b, c->gap, 0u);
    k = qt_emit_nl(c->starts, k, r2, n2, c->gap);
    c->nstarts = k;
    c->starts_valid = 1u;
    return true;
}

MU_INLINE uint32_t qt_upper_bound(const uint16_t* a, uint32_t n, uint32_t v)
{
    uint32_t lo = 0u, hi = n;
    while (lo < hi)
    {
        const uint32_t mid = (lo + hi) >> 1;
        if ((uint32_t)a[mid] <= v) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

/* Update starts for inserting len bytes at logical p with nl newlines. */
static void qt_starts_insert(mu_quill* q, uint32_t i, uint32_t p,
                             const uint8_t* data, uint32_t len, uint32_t nl)
{
    mu_quill_chunk* c = &q->ch[i];
    uint32_t k, j;
    if (!c->starts_valid) return;
    if (!qt_starts_reserve(c, c->nstarts + nl))
    {
        c->starts_valid = 0u;
        return;
    }
    k = qt_upper_bound(c->starts, c->nstarts, p);
    if (c->nstarts > k)
        MU_MEMMOVE(c->starts + k + nl, c->starts + k,
                   (size_t)(c->nstarts - k) * sizeof(uint16_t));
    for (j = k + nl; j < c->nstarts + nl; ++j)
        c->starts[j] = (uint16_t)(c->starts[j] + len);
    if (nl)
    {
        uint32_t out = k;
        for (j = 0u; j < len; ++j)
            if (data[j] == '\n')
                c->starts[out++] = (uint16_t)(p + j + 1u);
    }
    c->nstarts += nl;
}

/* Update starts for erasing len bytes at logical p. Returns newlines removed. */
static uint32_t qt_starts_erase(mu_quill* q, uint32_t i, uint32_t p, uint32_t len)
{
    mu_quill_chunk* c = &q->ch[i];
    uint32_t lo, hi, removed, j;
    if (!c->starts_valid) return 0u;
    lo = qt_upper_bound(c->starts, c->nstarts, p);
    hi = qt_upper_bound(c->starts, c->nstarts, p + len);
    removed = hi - lo;
    if (hi < c->nstarts)
    {
        MU_MEMMOVE(c->starts + lo, c->starts + hi,
                   (size_t)(c->nstarts - hi) * sizeof(uint16_t));
        for (j = lo; j < c->nstarts - removed; ++j)
            c->starts[j] = (uint16_t)(c->starts[j] - len);
    }
    c->nstarts -= removed;
    return removed;
}

/* ==========================================================================
 * Chunk lifecycle
 * ========================================================================== */

static bool qt_grow_ch(mu_quill* q, uint32_t need)
{
    uint32_t cap;
    mu_quill_chunk* nc;
    if (q->ch_cap >= need) return true;
    cap = q->ch_cap ? q->ch_cap : 64u;
    while (cap < need) cap *= 2u;
    nc = (mu_quill_chunk*)MU_REALLOC(q->ch, (size_t)cap * sizeof *nc);
    if (!nc) return false;
    q->ch = nc;
    q->ch_cap = cap;
    return true;
}

static bool qt_chunk_init(mu_quill* q, mu_quill_chunk* c)
{
    const uint32_t slot = qt_alloc_slot(q);
    if (slot == UINT32_MAX) return false;
    MU_MEMSET(c, 0, sizeof *c);
    c->slot = slot;
    return true;
}

static void qt_chunk_free(mu_quill* q, mu_quill_chunk* c)
{
    MU_FREE(c->starts);
    c->starts = NULL;
    qt_free_slot(q, c->slot);
}

static void qt_remove_chunk(mu_quill* q, uint32_t idx)
{
    qt_chunk_free(q, &q->ch[idx]);
    if (idx + 1u < q->nch)
        MU_MEMMOVE(&q->ch[idx], &q->ch[idx + 1u],
                   (size_t)(q->nch - idx - 1u) * sizeof(mu_quill_chunk));
    q->nch--;
    if (idx == 0u && q->nch > 0u)
        q->ch[0].starts_valid = 0u; /* new chunk 0 now owns start 0 */
    q->cur_ch = UINT32_MAX;
}

static uint32_t qt_split(mu_quill* q, uint32_t i)
{
    mu_quill_chunk* c;
    mu_quill_chunk nc;
    uint8_t tmp[QTEXT_CHUNK];
    uint32_t cut, right_n, slot;
    uint32_t old_nl, left_nl, right_nl;
    if (!qt_grow_ch(q, q->nch + 1u)) return UINT32_MAX;
    c = &q->ch[i];
    if (c->nbytes < 8u) return UINT32_MAX;
    qt_read(q, c, 0u, c->nbytes, tmp);
    cut = c->nbytes / 2u;
    {
        const uint32_t k = qt_find_nl(tmp + cut, c->nbytes - cut);
        if (k < c->nbytes - cut) cut += k + 1u;
    }
    if (cut == 0u || cut >= c->nbytes) cut = c->nbytes / 2u;
    right_n = c->nbytes - cut;
    MU_MEMSET(&nc, 0, sizeof nc);
    slot = qt_alloc_slot(q);
    if (slot == UINT32_MAX) return UINT32_MAX;
    nc.slot = slot;
    nc.nbytes = right_n;
    nc.gap = 0u;
    right_nl = qt_count_nl(tmp + cut, right_n);
    left_nl = qt_count_nl(tmp, cut);
    nc.nl = right_nl;
    {
        uint8_t* nb = qt_base(q) + (size_t)slot * QTEXT_CHUNK;
        MU_MEMCPY(nb + QTEXT_CHUNK - right_n, tmp + cut, right_n);
    }
    old_nl = c->nl;
    (void)old_nl;
    {
        uint8_t* b = qt_buf(q, c);
        MU_MEMCPY(b, tmp, cut);
        c->nbytes = cut;
        c->gap = cut;
        c->nl = left_nl;
    }
    if (c->starts_valid)
    {
        const uint32_t nst = c->nstarts;
        const uint32_t lo = qt_upper_bound(c->starts, nst, cut);
        const uint32_t right_ns = nst - lo;
        if (right_ns && qt_starts_reserve(&nc, right_ns))
        {
            uint32_t j;
            for (j = 0u; j < right_ns; ++j)
                nc.starts[j] = (uint16_t)(c->starts[lo + j] - cut);
            nc.nstarts = right_ns;
            nc.starts_valid = 1u;
            c->nstarts = lo;
        }
        else
        {
            nc.starts_valid = 0u;
            c->starts_valid = 0u;
        }
    }
    MU_MEMMOVE(&q->ch[i + 2u], &q->ch[i + 1u],
               (size_t)(q->nch - i - 1u) * sizeof(mu_quill_chunk));
    q->ch[i + 1u] = nc;
    q->nch++;
    qt_rebuild_index(q);
    q->cur_ch = UINT32_MAX;
    return i + 1u;
}

static void qt_starts_merge(mu_quill* q, uint32_t i)
{
    mu_quill_chunk* c = &q->ch[i];
    mu_quill_chunk* n = &q->ch[i + 1u];
    const uint32_t old_nbytes = c->nbytes;
    if (c->starts_valid && n->starts_valid)
    {
        if (qt_starts_reserve(c, c->nstarts + n->nstarts))
        {
            uint32_t j;
            for (j = 0u; j < n->nstarts; ++j)
                c->starts[c->nstarts + j] = (uint16_t)(n->starts[j] + old_nbytes);
            c->nstarts += n->nstarts;
        }
        else
            c->starts_valid = 0u;
    }
    else
        c->starts_valid = 0u;
}

/* ==========================================================================
 * Lifecycle
 * ========================================================================== */

MU_INLINE bool mu_quill_init(mu_quill* q, size_t reserve_bytes)
{
    size_t want;
    MU_ASSERT(q);
    if (!q) return false;
    MU_MEMSET(q, 0, sizeof *q);
    q->free_slot = UINT32_MAX;
    q->cur_ch = UINT32_MAX;
    q->nlines = 1u;
    want = reserve_bytes ? reserve_bytes : ((size_t)1u << 30);
    if (want < ((size_t)1u << 20)) want = (size_t)1u << 20;
    if (!(mu_vm_available() && mu_vm_arena_init(&q->arena, want, (size_t)4u << 20)))
    {
        MU_MEMSET(&q->arena, 0, sizeof q->arena);
        while (want >= ((size_t)1u << 20))
        {
            uint8_t* p = (uint8_t*)MU_MALLOC(want);
            if (p)
            {
                q->fb_base = p;
                q->fb_size = want;
                break;
            }
            want /= 2u;
        }
        if (!q->fb_base) return false;
    }
    if (!qt_grow_ch(q, 64u)) return false;
    if (!qt_chunk_init(q, &q->ch[0])) return false;
    q->nch = 1u;
    if (!qt_rebuild_index(q)) return false;
    q->cur_ch = 0u;
    q->cur_base = 0u;
    q->cur_abs = 0u;
    return true;
}

MU_INLINE void mu_quill_destroy(mu_quill* q)
{
    uint32_t i;
    if (!q) return;
    for (i = 0u; i < q->nch; ++i)
    {
        MU_FREE(q->ch[i].starts);
        if (q->ch[i].slot != UINT32_MAX && (q->arena.region.base || q->fb_base))
            qt_free_slot(q, q->ch[i].slot);
    }
    MU_FREE(q->ch);
    MU_FREE(q->bit_b);
    MU_FREE(q->bit_l);
    if (q->arena.region.base)
        mu_vm_arena_destroy(&q->arena);
    MU_FREE(q->fb_base);
    MU_MEMSET(q, 0, sizeof *q);
}

MU_INLINE uint32_t mu_quill_text_len(const mu_quill* q) { return q->text_len; }
MU_INLINE uint32_t mu_quill_line_count(const mu_quill* q) { return q->nlines; }
MU_INLINE size_t mu_quill_reserved(const mu_quill* q)
{
    return q->arena.region.base ? q->arena.region.reserved : q->fb_size;
}
MU_INLINE bool mu_quill_live(const mu_quill* q)
{
    return q->ch != NULL || q->arena.region.base != NULL || q->fb_base != NULL;
}

/* ==========================================================================
 * Insert / erase
 * ========================================================================== */

MU_INLINE bool mu_quill_insert(mu_quill* q, uint32_t offset,
                                      const char* data, size_t len)
{
    const uint8_t* d = (const uint8_t*)data;
    uint32_t rem, i, base, p, room, take, nl;
    MU_ASSERT(q);
    if (len == 0u) return true;
    if (offset > q->text_len) return false;
    if (len > (size_t)UINT32_MAX - (size_t)q->text_len) return false;
    rem = (uint32_t)len;
    while (rem)
    {
        if (q->cur_ch < q->nch && offset == q->cur_abs)
        {
            i = q->cur_ch;
            base = q->cur_base;
            if (!(offset >= base && offset - base <= q->ch[i].nbytes))
            {
                i = qt_by_byte(q, offset);
                if (i == UINT32_MAX) return false;
                base = qt_chunk_base(q, i);
            }
        }
        else
        {
            i = qt_by_byte(q, offset);
            if (i == UINT32_MAX) return false;
            base = qt_chunk_base(q, i);
        }
        while (i + 1u < q->nch && offset == base + q->ch[i].nbytes &&
               q->ch[i].nbytes == QTEXT_CHUNK)
        {
            base += q->ch[i].nbytes;
            ++i;
        }
        p = offset - base;
        room = QTEXT_CHUNK - q->ch[i].nbytes;
        if (room == 0u)
        {
            const uint32_t ni = qt_split(q, i);
            if (ni == UINT32_MAX) return false;
            if (p >= q->ch[i].nbytes)
            {
                p -= q->ch[i].nbytes;
                base += q->ch[i].nbytes;
                i = ni;
            }
            room = QTEXT_CHUNK - q->ch[i].nbytes;
        }
        take = MU_MIN(rem, room);
        nl = qt_count_nl(d, take);
        qt_starts_insert(q, i, p, d, take, nl);
        if (q->ch[i].gap != p)
            qt_seek(q, &q->ch[i], p);
        {
            mu_quill_chunk* c = &q->ch[i];
            uint8_t* b = qt_buf(q, c);
            MU_MEMCPY(b + c->gap, d, take);
            c->gap += take;
            c->nbytes += take;
            c->nl += nl;
        }
        qt_bit_add(q->bit_b, q->nch, i, take);
        qt_bit_add(q->bit_l, q->nch, i, nl);
        q->text_len += take;
        q->nlines += nl;
        d += take;
        rem -= take;
        offset += take;
        q->cur_ch = i;
        q->cur_base = base;
        q->cur_abs = offset;
    }
    return true;
}

MU_INLINE bool mu_quill_insert_str(mu_quill* q, uint32_t offset, const char* s)
{
    return mu_quill_insert(q, offset, s, strlen(s));
}

MU_INLINE bool mu_quill_erase(mu_quill* q, uint32_t offset, size_t len)
{
    uint32_t rem;
    MU_ASSERT(q);
    if (len == 0u) return true;
    if (offset > q->text_len || len > (size_t)(q->text_len - offset)) return false;
    rem = (uint32_t)len;
    while (rem)
    {
        uint32_t i, base, p, take, nl;
        mu_quill_chunk* c;
        if (q->cur_ch < q->nch && offset == q->cur_abs)
        {
            i = q->cur_ch;
            base = q->cur_base;
            if (!(offset >= base && offset - base <= q->ch[i].nbytes))
            {
                i = qt_by_byte(q, offset);
                if (i == UINT32_MAX) return false;
                base = qt_chunk_base(q, i);
            }
        }
        else
        {
            i = qt_by_byte(q, offset);
            if (i == UINT32_MAX) return false;
            base = qt_chunk_base(q, i);
        }
        while (i + 1u < q->nch && offset == base + q->ch[i].nbytes)
        {
            base += q->ch[i].nbytes;
            ++i;
        }
        if (i >= q->nch) return false;
        c = &q->ch[i];
        if (c->nbytes == 0u)
        {
            qt_remove_chunk(q, i);
            if (!qt_rebuild_index(q)) return false;
            if (q->nch == 0u) return false;
            continue;
        }
        p = offset - base;
        take = MU_MIN(rem, c->nbytes - p);
        if (take == 0u) return false;
        if (c->starts_valid)
            nl = qt_starts_erase(q, i, p, take);
        else
            nl = qt_count_range_nl(q, c, p, take);
        if (p + take == c->gap)
            c->gap -= take;
        else if (p == c->gap)
            ;
        else
            qt_seek(q, c, p);
        c->nbytes -= take;
        c->nl -= nl;
        qt_bit_add(q->bit_b, q->nch, i, 0u - take);
        qt_bit_add(q->bit_l, q->nch, i, 0u - nl);
        q->text_len -= take;
        q->nlines -= nl;
        rem -= take;
        q->cur_ch = i;
        q->cur_base = base;
        q->cur_abs = offset;
        if (i + 1u < q->nch &&
            c->nbytes + q->ch[i + 1u].nbytes <= (QTEXT_CHUNK * 3u) / 4u)
        {
            mu_quill_chunk* n = &q->ch[i + 1u];
            uint8_t tmp[QTEXT_CHUNK];
            qt_read(q, n, 0u, n->nbytes, tmp);
            qt_starts_merge(q, i);
            qt_seek(q, c, c->nbytes);
            {
                uint8_t* b = qt_buf(q, c);
                MU_MEMCPY(b + c->gap, tmp, n->nbytes);
                c->gap += n->nbytes;
                c->nbytes += n->nbytes;
                c->nl += n->nl;
            }
            qt_chunk_free(q, n);
            if (i + 2u < q->nch)
                MU_MEMMOVE(&q->ch[i + 1u], &q->ch[i + 2u],
                           (size_t)(q->nch - i - 2u) * sizeof(mu_quill_chunk));
            q->nch--;
            if (!qt_rebuild_index(q)) return false;
            q->cur_ch = UINT32_MAX;
            q->cur_abs = offset;
        }
    }
    return true;
}

/* ==========================================================================
 * Batch edit transaction
 * ========================================================================== */

static void qt_chunk_replace_single(mu_quill* q, uint32_t i, uint32_t base,
                                    uint32_t off, uint32_t del,
                                    const char* ins, uint32_t ins_len)
{
    mu_quill_chunk* c = &q->ch[i];
    const uint32_t p = off - base;
    const uint32_t nl_ins = qt_count_nl((const uint8_t*)ins, ins_len);
    uint32_t nl_del;
    uint32_t db;
    int32_t dl;
    if (c->starts_valid)
        nl_del = qt_starts_erase(q, i, p, del);
    else
        nl_del = qt_count_range_nl(q, c, p, del);
    if (del)
    {
        if (p + del == c->gap)
            c->gap -= del;
        else if (p == c->gap)
            ;
        else
            qt_seek(q, c, p);
        c->nbytes -= del;
    }
    if (ins_len)
    {
        uint8_t* b;
        if (c->gap != p) qt_seek(q, c, p);
        b = qt_buf(q, c);
        MU_MEMCPY(b + c->gap, ins, ins_len);
        c->gap += ins_len;
        c->nbytes += ins_len;
    }
    if (c->starts_valid)
        qt_starts_insert(q, i, p, (const uint8_t*)ins, ins_len, nl_ins);
    c->nl = c->nl - nl_del + nl_ins;
    db = ins_len - del;
    dl = (int32_t)nl_ins - (int32_t)nl_del;
    qt_bit_add(q->bit_b, q->nch, i, db);
    qt_bit_add(q->bit_l, q->nch, i, (uint32_t)dl);
    q->text_len += db;
    q->nlines = (uint32_t)((int32_t)q->nlines + dl);
    q->cur_ch = i;
    q->cur_base = base;
    q->cur_abs = off + ins_len;
}

static bool qt_apply_edits_slow(mu_quill* q, const mu_quill_edit* edits, uint32_t n)
{
    uint32_t k = n;
    while (k > 0u)
    {
        const mu_quill_edit* e = &edits[--k];
        if (e->del_len && !mu_quill_erase(q, e->off, e->del_len)) return false;
        if (e->ins_len && !mu_quill_insert(q, e->off, e->ins, e->ins_len)) return false;
    }
    return true;
}

__attribute__((unused)) static bool mu_quill_apply_edits(mu_quill* q, const mu_quill_edit* edits, uint32_t n)
{
    uint32_t k, prev_end = 0u, pre_n = 0u, pre_used = 0u;
    uint32_t* pre = NULL;
    bool need_reindex = false;
    if (n == 0u) return true;
    if (!q || !edits) return false;
    for (k = 0u; k < n; ++k)
    {
        if (edits[k].off < prev_end || edits[k].off > q->text_len ||
            edits[k].del_len > q->text_len - edits[k].off)
            return false;
        prev_end = edits[k].off + edits[k].del_len;
    }
    /* Validate the fast path: every edit stays inside its starting chunk and
     * no chunk's rewritten text exceeds the stack scratch bound. Also count
     * the chunks that will need splitting so slots are reserved before any
     * mutation (a failed slot allocation must not leave a half-applied batch). */
    k = 0u;
    while (k < n)
    {
        const uint32_t ci = qt_by_byte(q, edits[k].off);
        uint32_t base, old_n, new_len, j;
        if (ci == UINT32_MAX) return qt_apply_edits_slow(q, edits, n);
        base = qt_chunk_base(q, ci);
        old_n = q->ch[ci].nbytes;
        new_len = old_n;
        j = k;
        while (j < n)
        {
            const uint32_t eoff = edits[j].off;
            if (j > k)
            {
                if (eoff > base + old_n) break;
                if (eoff == base + old_n &&
                    !(ci + 1u == q->nch && edits[j].del_len == 0u))
                    break;
            }
            if (eoff + edits[j].del_len > base + old_n)
                return qt_apply_edits_slow(q, edits, n);
            new_len = new_len - edits[j].del_len + edits[j].ins_len;
            if (new_len > 2u * QTEXT_CHUNK)
                return qt_apply_edits_slow(q, edits, n);
            ++j;
        }
        if (new_len > QTEXT_CHUNK) pre_n++;
        k = j;
    }
    if (pre_n)
    {
        uint32_t z;
        if (!qt_grow_ch(q, q->nch + pre_n)) return false;
        pre = (uint32_t*)MU_MALLOC((size_t)pre_n * sizeof *pre);
        if (!pre) return false;
        for (z = 0u; z < pre_n; ++z)
        {
            pre[z] = qt_alloc_slot(q);
            if (pre[z] == UINT32_MAX)
            {
                while (z > 0u) qt_free_slot(q, pre[--z]);
                MU_FREE(pre);
                return false;
            }
        }
    }
    k = n;
    while (k > 0u)
    {
        const uint32_t last = k - 1u;
        uint32_t ci = qt_by_byte(q, edits[last].off);
        uint32_t base, old_n, first, j;
        if (ci == UINT32_MAX) { MU_FREE(pre); return false; }
        base = qt_chunk_base(q, ci);
        old_n = q->ch[ci].nbytes;
        first = last;
        while (first > 0u)
        {
            const uint32_t poff = edits[first - 1u].off;
            if (poff >= base &&
                (poff < base + old_n ||
                 (ci + 1u == q->nch && poff == base + old_n)))
                --first;
            else
                break;
        }
        if (first == last &&
            old_n - edits[first].del_len + edits[first].ins_len <= QTEXT_CHUNK)
        {
            qt_chunk_replace_single(q, ci, base, edits[first].off,
                                    edits[first].del_len, edits[first].ins,
                                    edits[first].ins_len);
        }
        else
        {
            uint8_t old[QTEXT_CHUNK];
            uint8_t out[2u * QTEXT_CHUNK];
            uint32_t out_len = 0u, old_pos = 0u, delta = 0u;
            int32_t nl_delta = 0;
            const uint32_t old_nl = q->ch[ci].nl;
            bool starts_ok = q->ch[ci].starts_valid != 0u;
            qt_read(q, &q->ch[ci], 0u, old_n, old);
            for (j = first; j <= last; ++j)
            {
                const uint32_t p = edits[j].off - base;
                const uint32_t p_cur = p + delta;
                const uint32_t del = edits[j].del_len;
                const uint32_t ins_len = edits[j].ins_len;
                const uint8_t* ins = (const uint8_t*)edits[j].ins;
                const uint32_t nl_ins = qt_count_nl(ins, ins_len);
                uint32_t nl_del;
                if (starts_ok)
                {
                    nl_del = qt_starts_erase(q, ci, p_cur, del);
                    qt_starts_insert(q, ci, p_cur, ins, ins_len, nl_ins);
                    if (!q->ch[ci].starts_valid) starts_ok = false;
                }
                else
                    nl_del = qt_count_range_nl(q, &q->ch[ci], p, del);
                nl_delta += (int32_t)nl_ins - (int32_t)nl_del;
                if (p > old_pos)
                {
                    MU_MEMCPY(out + out_len, old + old_pos, p - old_pos);
                    out_len += p - old_pos;
                }
                if (ins_len)
                {
                    MU_MEMCPY(out + out_len, ins, ins_len);
                    out_len += ins_len;
                }
                old_pos = p + del;
                delta += ins_len - del;
            }
            if (old_n > old_pos)
            {
                MU_MEMCPY(out + out_len, old + old_pos, old_n - old_pos);
                out_len += old_n - old_pos;
            }
            if (out_len <= QTEXT_CHUNK)
            {
                uint8_t* b = qt_buf(q, &q->ch[ci]);
                const uint32_t new_nl = (uint32_t)((int32_t)old_nl + nl_delta);
                MU_MEMCPY(b, out, out_len);
                q->ch[ci].nbytes = out_len;
                q->ch[ci].gap = out_len;
                q->ch[ci].nl = new_nl;
                if (!need_reindex)
                {
                    qt_bit_add(q->bit_b, q->nch, ci, out_len - old_n);
                    qt_bit_add(q->bit_l, q->nch, ci,
                               (uint32_t)((int32_t)new_nl - (int32_t)old_nl));
                    q->text_len += out_len - old_n;
                    q->nlines = (uint32_t)((int32_t)q->nlines +
                                           ((int32_t)new_nl - (int32_t)old_nl));
                }
            }
            else
            {
                /* Split balanced near the midpoint (preferring a newline) so
                 * repeated small edits in a full chunk do not leave a full
                 * chunk plus a tiny remainder that splits again next time. */
                uint32_t cut = out_len / 2u;
                uint32_t right_n, slot;
                uint32_t nl_cut = qt_find_nl(out + cut, out_len - cut);
                if (nl_cut < out_len - cut && cut + nl_cut + 1u <= QTEXT_CHUNK)
                    cut += nl_cut + 1u;
                right_n = out_len - cut;
                if (pre_used >= pre_n) { MU_FREE(pre); return false; }
                slot = pre[pre_used++];
                {
                    uint8_t* b = qt_buf(q, &q->ch[ci]);
                    MU_MEMCPY(b, out, cut);
                    q->ch[ci].nbytes = cut;
                    q->ch[ci].gap = cut;
                    q->ch[ci].nl = qt_count_nl(out, cut);
                    q->ch[ci].starts_valid = 0u;
                }
                MU_MEMMOVE(&q->ch[ci + 2u], &q->ch[ci + 1u],
                           (size_t)(q->nch - ci - 1u) * sizeof(mu_quill_chunk));
                {
                    mu_quill_chunk* nc = &q->ch[ci + 1u];
                    uint8_t* nb = qt_base(q) + (size_t)slot * QTEXT_CHUNK;
                    MU_MEMSET(nc, 0, sizeof *nc);
                    nc->slot = slot;
                    nc->nbytes = right_n;
                    nc->gap = right_n;
                    nc->nl = qt_count_nl(out + cut, right_n);
                    MU_MEMCPY(nb, out + cut, right_n);
                }
                q->nch++;
                if (!qt_rebuild_index(q)) { MU_FREE(pre); return false; }
                need_reindex = false;
            }
        }
        k = first;
    }
    while (pre_used < pre_n) qt_free_slot(q, pre[pre_used++]);
    MU_FREE(pre);
    if (need_reindex && !qt_rebuild_index(q)) return false;
    {
        bool any_empty = false;
        uint32_t i;
        for (i = 0u; i < q->nch; ++i)
            if (q->ch[i].nbytes == 0u && q->nch > 1u) { any_empty = true; break; }
        if (any_empty)
        {
            uint32_t w = 0u;
            for (i = 0u; i < q->nch; ++i)
            {
                if (q->ch[i].nbytes == 0u && q->nch > 1u)
                {
                    qt_chunk_free(q, &q->ch[i]);
                    continue;
                }
                if (w != i) q->ch[w] = q->ch[i];
                ++w;
            }
            q->nch = w;
            if (q->nch > 0u) q->ch[0].starts_valid = 0u;
            if (!qt_rebuild_index(q)) return false;
        }
    }
    q->cur_ch = UINT32_MAX;
    return true;
}

/* ==========================================================================
 * Reads, lines, cursor mapping, views, spans
 * ========================================================================== */

MU_INLINE uint32_t mu_quill_text(const mu_quill* q, uint32_t off,
                                        uint32_t len, char* MU_RESTRICT dst)
{
    uint32_t done = 0u, i;
    if (off > q->text_len) return 0u;
    len = MU_MIN(len, q->text_len - off);
    if (len == 0u) return 0u;
    i = qt_by_byte(q, off);
    while (done < len && i < q->nch)
    {
        const mu_quill_chunk* c = &q->ch[i];
        const uint32_t base = qt_chunk_base(q, i);
        const uint32_t p = off + done - base;
        const uint32_t n = MU_MIN(len - done, c->nbytes - p);
        if (n) qt_read(q, c, p, n, (uint8_t*)dst + done);
        done += n;
        ++i;
    }
    return done;
}

MU_INLINE uint32_t mu_quill_line_offset(mu_quill* q, uint32_t line)
{
    uint32_t i, k;
    if (line >= q->nlines) return q->text_len;
    i = qt_by_line(q, line);
    if (i == UINT32_MAX) return q->text_len;
    if (!qt_starts_build(q, i)) return q->text_len;
    k = line - qt_line_base(q, i);
    if (k >= q->ch[i].nstarts) return q->text_len;
    return qt_chunk_base(q, i) + q->ch[i].starts[k];
}

MU_INLINE mu_quill_line mu_quill_line_at(mu_quill* q, uint32_t line)
{
    mu_quill_line r;
    uint32_t i, k, base;
    mu_quill_chunk* c;
    r.offset = q->text_len;
    r.len = 0u;
    if (line >= q->nlines) return r;
    i = qt_by_line(q, line);
    if (i == UINT32_MAX) return r;
    if (!qt_starts_build(q, i)) return r;
    c = &q->ch[i];
    k = line - qt_line_base(q, i);
    base = qt_chunk_base(q, i);
    if (k >= c->nstarts) return r;
    r.offset = base + c->starts[k];
    if (k + 1u < c->nstarts)
        r.len = (uint32_t)c->starts[k + 1u] - (uint32_t)c->starts[k] - 1u;
    else if (line + 1u >= q->nlines)
        r.len = q->text_len - r.offset;
    else
        r.len = mu_quill_line_offset(q, line + 1u) - r.offset - 1u;
    return r;
}

MU_INLINE uint32_t mu_quill_line_text(mu_quill* q, uint32_t line,
                                             char* MU_RESTRICT dst, uint32_t cap)
{
    uint32_t i, k, base, off, len, n;
    mu_quill_chunk* c;
    if (line >= q->nlines) return 0u;
    i = qt_by_line(q, line);
    if (i == UINT32_MAX) return 0u;
    if (!qt_starts_build(q, i)) return 0u;
    c = &q->ch[i];
    k = line - qt_line_base(q, i);
    base = qt_chunk_base(q, i);
    if (k >= c->nstarts) return 0u;
    off = base + c->starts[k];
    if (k + 1u < c->nstarts)
        len = (uint32_t)c->starts[k + 1u] - (uint32_t)c->starts[k] - 1u;
    else if (line + 1u >= q->nlines)
        len = q->text_len - off;
    else
        len = mu_quill_line_offset(q, line + 1u) - off - 1u;
    n = MU_MIN(len, cap);
    if (n == 0u) return 0u;
    {
        const uint32_t p = off - base;
        if (p <= c->nbytes && n <= c->nbytes - p)
        {
            qt_read(q, c, p, n, (uint8_t*)dst);
            return n;
        }
    }
    return mu_quill_text(q, off, n, dst);
}

MU_INLINE uint32_t mu_quill_lines(mu_quill* q, uint32_t line, uint32_t k,
                                         mu_quill_line* MU_RESTRICT out)
{
    uint32_t n = 0u, i, local, base;
    if (line >= q->nlines) return 0u;
    k = MU_MIN(k, q->nlines - line);
    if (k == 0u) return 0u;
    i = qt_by_line(q, line);
    if (i == UINT32_MAX) return 0u;
    if (!qt_starts_build(q, i)) return 0u;
    local = line - qt_line_base(q, i);
    base = qt_chunk_base(q, i);
    while (n < k)
    {
        const mu_quill_chunk* c = &q->ch[i];
        const uint32_t ns = c->nl + (i == 0u ? 1u : 0u);
        while (local < ns && n < k)
        {
            out[n].offset = base + c->starts[local];
            out[n].len = (local + 1u < ns)
                ? (uint32_t)c->starts[local + 1u] - (uint32_t)c->starts[local] - 1u
                : 0u;
            ++n;
            ++local;
        }
        if (n == k) break;
        ++i;
        if (i >= q->nch) break;
        if (!qt_starts_build(q, i)) break;
        local = 0u;
        base = qt_chunk_base(q, i);
    }
    {
        uint32_t j;
        for (j = 0u; j + 1u < n; ++j)
            if (out[j].len == 0u && out[j + 1u].offset != out[j].offset + 1u)
                out[j].len = out[j + 1u].offset - out[j].offset - 1u;
        if (n)
        {
            const uint32_t last = n - 1u;
            if (line + n < q->nlines)
            {
                if (out[last].len == 0u)
                    out[last].len = mu_quill_line_offset(q, line + n) - out[last].offset - 1u;
            }
            else
                out[last].len = q->text_len - out[last].offset;
        }
    }
    return n;
}

MU_INLINE bool mu_quill_load(mu_quill* q, const char* text, size_t len)
{
    size_t off = 0u;
    uint32_t need;
    MU_ASSERT(q);
    if (len == 0u) return true;
    if (q->text_len != 0u) return mu_quill_insert(q, q->text_len, text, len);
    if (len > (size_t)UINT32_MAX) return false;
    need = (uint32_t)((len + QTEXT_CHUNK - 1u) / QTEXT_CHUNK);
    if (!qt_grow_ch(q, need)) return false;
    while (off < len)
    {
        const uint32_t n = (uint32_t)MU_MIN((size_t)QTEXT_CHUNK, len - off);
        mu_quill_chunk* c;
        if (off == 0u)
            c = &q->ch[0];
        else
        {
            c = &q->ch[q->nch];
            if (!qt_chunk_init(q, c)) return false;
            q->nch++;
        }
        {
            uint8_t* b = qt_buf(q, c);
            MU_MEMCPY(b, text + off, n);
            c->nbytes = n;
            c->gap = n;
            c->nl = qt_count_nl((const uint8_t*)text + off, n);
            c->starts_valid = 0u;
        }
        off += n;
    }
    if (!qt_rebuild_index(q)) return false;
    q->cur_ch = q->nch - 1u;
    q->cur_base = qt_chunk_base(q, q->cur_ch);
    q->cur_abs = q->text_len;
    return true;
}

MU_INLINE const uint8_t* mu_quill_span(const mu_quill* q, uint32_t offset,
                                              uint32_t* MU_RESTRICT len)
{
    const mu_quill_chunk* c;
    const uint8_t* b;
    uint32_t i, p, gl;
    *len = 0u;
    if (offset >= q->text_len) return NULL;
    i = qt_by_byte(q, offset);
    if (i == UINT32_MAX) return NULL;
    c = &q->ch[i];
    p = offset - qt_chunk_base(q, i);
    gl = QTEXT_CHUNK - c->nbytes;
    b = qt_buf(q, c);
    if (p < c->gap)
    {
        *len = c->gap - p;
        return b + p;
    }
    *len = c->nbytes - p;
    return b + p + gl;
}

MU_INLINE uint32_t mu_quill_cursor_to_offset(mu_quill* q, uint32_t line, uint32_t col)
{
    uint32_t off, next;
    if (q->nlines == 0u) return 0u;
    if (line >= q->nlines) line = q->nlines - 1u;
    off = mu_quill_line_offset(q, line);
    next = (line + 1u < q->nlines)
        ? mu_quill_line_offset(q, line + 1u) - 1u
        : q->text_len;
    return off + MU_MIN(col, next - off);
}

MU_INLINE mu_quill_cursor mu_quill_offset_to_cursor(mu_quill* q, uint32_t offset)
{
    mu_quill_cursor r;
    mu_quill_chunk* c;
    uint32_t i, p, lo, hi, k, base, ls;
    r.offset = MU_MIN(offset, q->text_len);
    r.line = 0u;
    r.col = 0u;
    if (q->text_len == 0u) return r;
    if (r.offset == q->text_len)
    {
        r.line = q->nlines - 1u;
        r.col = r.offset - mu_quill_line_offset(q, r.line);
        return r;
    }
    i = qt_by_byte(q, r.offset);
    if (i == UINT32_MAX) return r;
    base = qt_chunk_base(q, i);
    if (i > 0u && base == r.offset)
    {
        --i;
        base = qt_chunk_base(q, i);
    }
    if (!qt_starts_build(q, i)) return r;
    c = &q->ch[i];
    p = r.offset - base;
    ls = qt_line_base(q, i);
    if (c->nstarts == 0u || (uint32_t)c->starts[0] > p)
    {
        r.line = ls ? ls - 1u : 0u;
        r.col = r.offset - mu_quill_line_offset(q, r.line);
        return r;
    }
    lo = 0u;
    hi = c->nstarts;
    while (lo + 1u < hi)
    {
        const uint32_t mid = (lo + hi) >> 1;
        if ((uint32_t)c->starts[mid] <= p) lo = mid;
        else hi = mid;
    }
    k = lo;
    r.line = ls + k;
    r.col = p - (uint32_t)c->starts[k];
    return r;
}

typedef struct mu_quill_view
{
    uint32_t i;
    uint32_t local;
    uint32_t base;
    uint32_t line;
} mu_quill_view;

MU_INLINE bool mu_quill_view_start(mu_quill* q, uint32_t line,
                                          mu_quill_view* MU_RESTRICT v)
{
    uint32_t i;
    if (line >= q->nlines)
    {
        v->i = q->nch; v->local = 0u; v->base = 0u; v->line = q->nlines;
        return false;
    }
    i = qt_by_line(q, line);
    if (i == UINT32_MAX || !qt_starts_build(q, i))
    {
        v->i = q->nch; v->local = 0u; v->base = 0u; v->line = q->nlines;
        return false;
    }
    v->i = i;
    v->local = line - qt_line_base(q, i);
    v->base = qt_chunk_base(q, i);
    v->line = line;
    return true;
}

MU_INLINE bool qt_view_next_chunk(mu_quill* q, mu_quill_view* v)
{
    uint32_t j = v->i + 1u;
    while (j < q->nch)
    {
        const uint32_t ns = q->ch[j].nl + (j == 0u ? 1u : 0u);
        if (ns != 0u)
        {
            if (!qt_starts_build(q, j)) break;
            v->i = j;
            v->local = 0u;
            v->base = qt_chunk_base(q, j);
            return true;
        }
        ++j;
    }
    v->i = q->nch;
    return false;
}

MU_INLINE uint32_t qt_view_len(mu_quill* q, const mu_quill_view* v,
                                      uint32_t ns, uint32_t off)
{
    const mu_quill_chunk* c = &q->ch[v->i];
    if (v->local + 1u < ns)
        return (uint32_t)c->starts[v->local + 1u] - (uint32_t)c->starts[v->local] - 1u;
    if (v->line + 1u >= q->nlines)
        return q->text_len - off;
    {
        mu_quill_view peek = *v;
        if (!qt_view_next_chunk(q, &peek))
            return q->text_len - off;
        return peek.base + (uint32_t)q->ch[peek.i].starts[0] - off - 1u;
    }
}

MU_INLINE bool mu_quill_view_next(mu_quill* q, mu_quill_view* MU_RESTRICT v,
                                         mu_quill_line* MU_RESTRICT out)
{
    mu_quill_chunk* c;
    uint32_t ns, off;
    if (v->line >= q->nlines || v->i >= q->nch) return false;
    c = &q->ch[v->i];
    ns = c->nl + (v->i == 0u ? 1u : 0u);
    if (v->local >= ns)
    {
        if (!qt_view_next_chunk(q, v)) return false;
        c = &q->ch[v->i];
        ns = c->nl + (v->i == 0u ? 1u : 0u);
    }
    off = v->base + (uint32_t)c->starts[v->local];
    out->offset = off;
    out->len = qt_view_len(q, v, ns, off);
    ++v->line;
    ++v->local;
    if (v->local >= ns) (void)qt_view_next_chunk(q, v);
    return true;
}

MU_INLINE bool mu_quill_view_next_text(mu_quill* q, mu_quill_view* MU_RESTRICT v,
                                              char* MU_RESTRICT dst, uint32_t cap,
                                              mu_quill_line* MU_RESTRICT out)
{
    mu_quill_chunk* c;
    uint32_t ns, off, len, n, p;
    if (v->line >= q->nlines || v->i >= q->nch) return false;
    c = &q->ch[v->i];
    ns = c->nl + (v->i == 0u ? 1u : 0u);
    if (v->local >= ns)
    {
        if (!qt_view_next_chunk(q, v)) return false;
        c = &q->ch[v->i];
        ns = c->nl + (v->i == 0u ? 1u : 0u);
    }
    off = v->base + (uint32_t)c->starts[v->local];
    len = qt_view_len(q, v, ns, off);
    out->offset = off;
    out->len = len;
    n = MU_MIN(len, cap);
    if (n != 0u)
    {
        p = off - v->base;
        if (p <= c->nbytes && n <= c->nbytes - p)
            qt_read(q, c, p, n, (uint8_t*)dst);
        else
            (void)mu_quill_text(q, off, n, dst);
    }
    ++v->line;
    ++v->local;
    if (v->local >= ns) (void)qt_view_next_chunk(q, v);
    return true;
}

/* ==========================================================================
 * Zero-copy forward scan for search/replace
 * ========================================================================== */

MU_INLINE void mu_quill_scan_init(mu_quill* q, mu_quill_scan* s, uint32_t from)
{
    s->chunk = q->nch;
    s->pos = 0u;
    s->base = 0u;
    if (from >= q->text_len) return;
    {
        const uint32_t i = qt_by_byte(q, from);
        if (i == UINT32_MAX) return;
        s->chunk = i;
        s->base = qt_chunk_base(q, i);
        s->pos = from - s->base;
    }
}

MU_INLINE bool mu_quill_scan_next(mu_quill* q, mu_quill_scan* s,
                                         uint32_t* off, const uint8_t** ptr, uint32_t* len)
{
    while (s->chunk < q->nch)
    {
        mu_quill_chunk* c = &q->ch[s->chunk];
        if (s->pos >= c->nbytes)
        {
            s->base += c->nbytes;
            s->chunk++;
            s->pos = 0u;
            continue;
        }
        {
            const uint32_t gl = QTEXT_CHUNK - c->nbytes;
            const uint8_t* b = qt_buf(q, c);
            if (s->pos < c->gap)
            {
                *off = s->base + s->pos;
                *ptr = b + s->pos;
                *len = c->gap - s->pos;
                s->pos = c->gap;
                return true;
            }
            *off = s->base + s->pos;
            *ptr = b + s->pos + gl;
            *len = c->nbytes - s->pos;
            s->pos = c->nbytes;
            return true;
        }
    }
    return false;
}

#endif /* QTEXT_H */
